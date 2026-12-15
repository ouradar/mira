#include "transceiver.hpp"
#include "common.hpp"
#include "messenger.hpp"
#include <uhd/utils/thread.hpp>
#include <boost/algorithm/string.hpp>
#include <boost/format.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <iostream>
#include <string>

using namespace std::chrono_literals;

#pragma region SETUP

// Opens the device. The clock and time source are set once, here: changing the clock
// source makes the N310 resynchronize its clocks, best done before anything is tuned.
transceiver::transceiver(const config& conf) : cfg(conf) {
    usrp = uhd::usrp::multi_usrp::make(cfg.device_args());

    if (conf.verbose > 1) {
        std::cout << boost::format("Using Device: %s") % usrp->get_pp_string() << std::endl;
    }

    // For an external 10 MHz / PPS reference, use set_clock_source("external"),
    // set_time_source("external") and set_time_next_pps().
    usrp->set_clock_source("internal");
    usrp->set_time_source("internal");
    if (conf.verbose) {
        std::cout << boost::format("[%s] Setting device timestamp to 0...") % NOW() << std::endl;
    }
    usrp->set_time_now(uhd::time_spec_t(0.0));
}

transceiver::~transceiver() { stop(); }

// Applies cfg to the device: sample rates, antennas, tuning and gains.
void transceiver::setup() {
    if (!threads.empty()) {
        throw std::logic_error("transceiver: stop() before setup()");
    }

    const double clock_rate = usrp->get_master_clock_rate();
    std::cout << boost::format("[%s] Master clock rate: %.3f MHz") % NOW() % (clock_rate / 1e6) << std::endl;

    usrp->set_rx_rate(clock_rate / double(cfg.rx_decimation));
    usrp->set_tx_rate(clock_rate / double(cfg.tx_decimation));

    // UHD coerces the rates; the derived values (prt_samps(), ...) use the ones it set
    tx_rate_ = usrp->get_tx_rate();
    rx_rate_ = usrp->get_rx_rate();

    const double rate      = tx_rate();
    const double best_freq = tune_freq();
    std::cout << boost::format("[%s] Center frequency %.6f MHz -> %.6f MHz (%d x %.6f Msps)") % NOW() %
                     (cfg.freq / 1e6) % (best_freq / 1e6) % int(std::lround(best_freq / rate)) % (rate / 1e6)
              << std::endl;

    // UHD splits a tune between the analog LOs and a digital NCO (the "DSP" shift in the
    // DUC/DDC), putting into the NCO whatever the LOs cannot hit. The NCO is pinned to 0:
    // the LOs run continuously, locked to the sample clock, while the NCO's phase across
    // the idle gaps between bursts is not documented.
    uhd::tune_request_t tune_req(best_freq);
    tune_req.dsp_freq_policy = uhd::tune_request_t::POLICY_MANUAL;
    tune_req.dsp_freq        = 0.0;

    const size_t period = prt_samps();

    // TX/RX is the N310's only transmit port; RX2 keeps the receiver off the TX/RX switch.
    // Each AD9371 shares one LO between channels 0 and 1.
    static_assert(std::tuple_size<decltype(cfg.tx_gain)>::value == num_channels &&
                      std::tuple_size<decltype(cfg.rx_gain)>::value == num_channels,
                  "config::tx_gain and rx_gain need one value per channel");
    for (size_t ch : {0, 1}) {
        usrp->set_tx_antenna("TX/RX", ch);
        usrp->set_rx_antenna("RX2", ch);

        // Needed even below 300 MHz: it selects the band (mixing path, RF switches, filter
        // banks). snap_lowband_lo() then only moves the LO frequencies.
        usrp->set_tx_freq(tune_req, ch);
        usrp->set_rx_freq(tune_req, ch);

        // Below 300 MHz, set_*_freq() leaves TX and RX up to ~1 Hz off, by different amounts
        const double tx_actual = snap_lowband_lo(best_freq, ch, true);
        const double rx_actual = snap_lowband_lo(best_freq, ch, false);
        if (cfg.verbose > 1) {
            std::cout << boost::format(
                             "[%s] ch %u LOs: TX rfic %.6f - lowband %.6f Hz, RX rfic %.6f - lowband %.6f Hz") %
                             NOW() % ch % usrp->get_tx_lo_freq("rfic", ch) % usrp->get_tx_lo_freq("lowband", ch) %
                             usrp->get_rx_lo_freq("rfic", ch) % usrp->get_rx_lo_freq("lowband", ch)
                      << std::endl;
        }

        // A frequency error accumulates: pulse k is off by k * error * period / rate cycles
        const double cycles   = tx_actual * double(period) / rate;
        const double step_deg = 360.0 * (cycles - std::round(cycles));
        std::cout << boost::format("[%s] TX ch %u actual %.6f Hz, phase step %.3g deg/pulse (%.3g deg/s)") % NOW() %
                         ch % tx_actual % step_deg % (step_deg * cfg.prf)
                  << std::endl;

        // For echoes, what matters is RX == TX: the TX phase then cancels on receive.
        // Tolerance: each value is the difference of two ~2 GHz doubles.
        if (std::abs(rx_actual - tx_actual) > 1e-3) {
            std::cerr << boost::format(
                             "[%s] WARNING: ch %u RX %.6f Hz != TX %.6f Hz, echo phase drifts %.3g deg/pulse") %
                             NOW() % ch % rx_actual % tx_actual %
                             (360.0 * (rx_actual - tx_actual) * double(period) / rate)
                      << std::endl;
        }

        // TX amplifier. The N310 (magnesium) has no "amp on" call: the amp is a gain stage
        // next to the AD9371 attenuator ("rfic") and the DSA ("dsa"), always powered. An RF
        // switch routes the signal through the amp and the TX filter bank, or around both,
        // and the gain profile decides how:
        //   "default"                             gain table: amp bypassed below 40 dB of
        //                                         TX gain, in the path from 40 dB up
        //   "default_rf_filter_bypass_always_off" same gain table, but the amp (and the
        //                                         filter bank) are always in the path
        //   "default_rf_filter_bypass_always_on"  amp always bypassed
        //   "manual"                              set "rfic", "dsa" and "amp" (0 or 10 dB)
        //                                         one by one with set_tx_gain(g, name, ch)
        // The driver uses channel 0's profile for the whole radio, and only at the next gain
        // or frequency change, so set it on both channels before set_tx_gain().
        usrp->set_tx_gain_profile("default_rf_filter_bypass_always_off", ch);
        usrp->set_tx_gain(cfg.tx_gain[ch], ch);

        // Fixed RX gain: the N310 driver never enables the AD9371's AGC (set_rx_agc() throws)
        usrp->set_rx_gain(cfg.rx_gain[ch], ch);

        // get_*_gain() returns the gain after UHD rounded it to the stages' steps
        if (cfg.verbose) {
            std::cout << boost::format("[%s] RX ch %u: %.6f MHz, %.1f dB (range %.1f to %.1f dB)") % NOW() % ch %
                             (usrp->get_rx_freq(ch) / 1e6) % usrp->get_rx_gain(ch) %
                             usrp->get_rx_gain_range(ch).start() % usrp->get_rx_gain_range(ch).stop()
                      << std::endl;
            std::cout << boost::format("[%s] TX ch %u: %.6f MHz, %.1f dB, gain profile %s") % NOW() % ch %
                             (usrp->get_tx_freq(ch) / 1e6) % usrp->get_tx_gain(ch) % usrp->get_tx_gain_profile(ch)
                      << std::endl;
        }
    }
}

// Picks t0 and starts the workers.
void transceiver::start() {
    if (!threads.empty()) {
        throw std::logic_error("transceiver: already started");
    }
    // throws if setup() was not called
    tx_rate();

    // Margin for the streamers and the GPIO setup in the threads
    t0 = usrp->get_time_now() + uhd::time_spec_t(0.25);
    std::cout << boost::format("[%s] TX/RX start at device time %.6f s") % NOW() % t0.get_real_secs() << std::endl;

    // No worker runs yet, so the ring can be resized: setup() may have changed prt_samps()
    rx_pulses.assign(capacity * num_channels * prt_samps(), {0.0F, 0.0F});
    rx_pulse_count   = 0;
    rx_tick          = 0;
    rx_stream_issued = false;

    want_active = true;

    if (cfg.verbose > 1) {
        std::cout << boost::format("[%s] Spawning worker threads...") % NOW() << std::endl;
    }

    threads.emplace_back([this]() { receiver(); });
    uhd::set_thread_name(&threads.back(), "receiver");

    threads.emplace_back([this]() { transmitter(); });
    uhd::set_thread_name(&threads.back(), "transmitter");

    threads.emplace_back([this]() { trigger(); });
    uhd::set_thread_name(&threads.back(), "trigger");

    threads.emplace_back([this]() { monitor(); });
    uhd::set_thread_name(&threads.back(), "monitor");
}

// Safe to call when nothing is running.
void transceiver::stop() {
    want_active = false;
    for (auto& t : threads) {
        t.join();
    }
    threads.clear();
}

// The device stays open and its clock keeps running, so only t0 is new.
void transceiver::reconfigure(const config& conf) {
    stop();
    cfg = conf;
    setup();
    start();
}

#pragma endregion

#pragma region PACE

// Waits until the RX stream reaches tick (RX samples since t_rx), that is until the device
// clock has passed t_rx + tick / rate. Returns false if the workers are stopping.
//
// This is how transmitter() and trigger() keep pace with the device without any host-device
// clock mapping. recv() only returns samples the device has produced, so rx_tick advances
// exactly with the device clock. The host clock only times each short sleep, sized from the
// samples still missing, and every wake-up checks rx_tick again, so host errors (drift, a
// late wake-up) never add up. A tick at or below rx_tick returns at once: before t0 rx_tick
// is 0, so every tick up to 0 passes, which lets the threads queue their first pulses.
bool transceiver::wait_for_tick(int64_t tick) const {
    const double rate = rx_rate();
    while (want_active) {
        const int64_t now = rx_tick.load(std::memory_order_relaxed);
        if (now >= tick) {
            return true;
        }
        // At least 100 us, so a wait that is nearly done does not spin
        const double secs = std::max(double(tick - now) / rate, 100e-6);
        std::this_thread::sleep_for(std::chrono::duration<double>(secs));
    }
    return false;
}

#pragma endregion

#pragma region TX

// Sends one timed burst per pulse. Between bursts the radio outputs zeros on its own,
// so the gaps are not underflows.
void transceiver::transmitter() const {
    // One PRT, in TX samples (not to scale):
    //
    //   k * period                                                (k + 1) * period
    //   v                                                         v
    //   +---------------+                                         +---------------+
    //   |    waveform   |   zeros   |  idle: radio outputs 0      |    waveform   |
    //   +               +-----------+-----------------------------+               +--
    //   |<--- width --->|<- tail -->|
    //   |<--------- burst --------->|
    //   |<----------------------- period ------------------------>|

    const size_t period = prt_samps();
    const size_t width  = pulse_samps();

    if (cfg.verbose > 1) {
        std::cout << boost::format("[%s] Creating the TX streamer...") % NOW() << std::endl;
    }

    uhd::set_thread_priority_safe(1.0F, true);

    uhd::stream_args_t tx_stream_args("fc32", "sc16");
    tx_stream_args.channels          = {0, 1};
    tx_stream_args.args              = uhd::device_addr_t(cfg.device_args());
    uhd::tx_streamer::sptr tx_stream = usrp->get_tx_stream(tx_stream_args);
    if (tx_stream->get_num_channels() != num_channels) {
        throw std::runtime_error("TX streamer channel count does not match transceiver::num_channels");
    }
    const double rate = tx_rate();

    if (cfg.verbose > 1) {
        std::cout
            << boost::format(
                   "[%s] TX rate %f Msps, PRT %u samples (%.4f kHz), pulsewidth %u samples (%.4f us) on %u channels") %
                   NOW() % (rate * 1e-6) % period % (rate / period * 1e-3) % width % (width / rate * 1e6) % num_channels
            << std::endl;
    }

    // Zero tail to flush the DUC's half-band and CIC filters, which interpolate up to the
    // master clock rate. Without it, the last ~21 samples are lost at end of burst.
    const size_t tail  = 32;
    const size_t burst = width + tail;
    std::vector<std::complex<float>> pulse(burst, {0.0F, 0.0F});

    if (burst > period) {
        throw std::runtime_error(str(boost::format("TX burst (%u + %u samples) is longer than the PRT (%u samples)") %
                                     width % tail % period));
    }

    if (cfg.waveform == "rect") {
        std::fill(pulse.begin(), pulse.begin() + width, std::complex<float>(1.0F, 0.0F));
    } else if (cfg.waveform == "lfm") {
        // Linear chirp from -0.1 to +0.1 rad/sample
        for (size_t i = 0; i < width; i++) {
            const double phase = (-0.1 + 0.1 * double(i) / width) * double(i);
            pulse[i]           = std::complex<float>(std::cos(phase), std::sin(phase));
        }
    } else {
        throw std::runtime_error(str(boost::format("Unknown waveform: %s") % cfg.waveform));
    }

    std::vector<const void*> buffs(num_channels, pulse.data());

    std::atomic<bool> async_active(true);
    std::thread async_thread([&]() { messenger(tx_stream, async_active); });
    uhd::set_thread_name(&async_thread, "messenger");

    uhd::tx_metadata_t md;
    md.start_of_burst = true;
    md.end_of_burst   = true;
    md.has_time_spec  = true;

    // send() returns once the samples are buffered, not sent. Stay about max_lead ahead of
    // the device, or a stop would wait for every pulse queued far into the future. The lead
    // is counted in pulses: pulse k is queued once the RX stream has reached pulse k - lead
    // (see wait_for_tick()). The first lead pulses are queued right away, before t0.
    const auto max_lead      = std::chrono::milliseconds(50);
    const int64_t lead       = std::max<int64_t>(1, std::llround(0.050 * rate / double(period)));
    const int64_t period_i64 = int64_t(period);
    if (cfg.verbose > 1) {
        std::cout << boost::format("[%s] TX queues %d pulses ahead of the RX stream") % NOW() % lead << std::endl;
    }

    // Pulses that could not be sent within 1 s; only the first max_timeout_logs are logged
    const uint64_t max_timeout_logs = 20;
    uint64_t send_timeouts          = 0;

    uint64_t k = 0;
    while (want_active) {
        if (!wait_for_tick((int64_t(k) - lead) * period_i64)) {
            break;  // stopping
        }
        md.time_spec = t0 + uhd::time_spec_t::from_ticks(int64_t(k) * period_i64, rate);

        if (!cfg.tx_enable) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        // The device buffers ~256 KiB of TX samples per channel (~64k sc16 samples, a bit less
        // with small bursts because of the packet headers). Only the burst samples take space,
        // not the idle gaps, so it holds e.g. 331 bursts at decimation 64 but only 50 at
        // decimation 8 (1282 samples each, 31 ms at 1600 Hz), fewer than lead. When it is
        // full, send() blocks until the radio plays a burst and frees space, which can be
        // no sooner than t0 (0.2 s after start()) while the first pulses are queued. So the
        // device paces this thread, as the command FIFO paces trigger(), and a timeout here
        // is not a reason to give up on the pulse.
        //
        // send() splits a burst into packets of up to get_max_num_samps() (2000) samples and
        // may return after some of them. The rest goes out as a continuation of the same
        // burst (no time spec, no start of burst), or the burst would have no end.
        size_t sent  = 0;
        int attempts = 0;
        while (sent < burst && attempts++ < 10) {
            uhd::tx_metadata_t md_part = md;
            md_part.start_of_burst     = (sent == 0);
            md_part.has_time_spec      = (sent == 0);
            const std::vector<const void*> rest(num_channels, pulse.data() + sent);
            sent += tx_stream->send(rest, burst - sent, md_part, 0.1);
        }
        if (sent != burst) {
            // A burst started but not ended would hold the stream: end it with an empty packet
            if (sent > 0) {
                uhd::tx_metadata_t md_end;
                md_end.end_of_burst = true;
                tx_stream->send(buffs, 0, md_end, 0.1);
            }
            if (send_timeouts++ < max_timeout_logs) {
                std::cerr << boost::format("[%s] TX send timed out on pulse %u (%u of %u samples)") % NOW() % k % sent %
                                 burst
                          << std::endl;
            }
        }
        k++;
    }

    // Pulses already queued still go out. Wait past the last one so its ACKs are counted.
    std::this_thread::sleep_for(max_lead + std::chrono::milliseconds(100));
    async_active = false;
    async_thread.join();

    if (cfg.verbose) {
        std::cout << boost::format("[%s] TX sent %u pulses, %u send timeouts") % NOW() % k % send_timeouts << std::endl;
    }
}

#pragma endregion

#pragma region RX

void transceiver::receiver() const {
    const size_t period = prt_samps();

    if (cfg.verbose > 1) {
        std::cout << boost::format("[%s] Creating the RX streamer...") % NOW() << std::endl;
    }

    uhd::set_thread_priority_safe(1.0F, true);

    uhd::stream_args_t rx_stream_args("fc32", "sc16");
    rx_stream_args.channels          = {0, 1};
    rx_stream_args.args              = uhd::device_addr_t(cfg.device_args());
    uhd::rx_streamer::sptr rx_stream = usrp->get_rx_stream(rx_stream_args);
    if (rx_stream->get_num_channels() != num_channels) {
        throw std::runtime_error("RX streamer channel count does not match transceiver::num_channels");
    }
    const size_t spb  = rx_stream->get_max_num_samps();
    const double rate = rx_rate();

    if (cfg.verbose) {
        std::cout << boost::format("[%s] RX rate %f Msps, PRT %u samples, %u channels, %u spb") % NOW() %
                         (1.0e-6 * rate) % period % num_channels % spb
                  << std::endl;
    }

    // A pulse's leakage shows up in the RX stream rx_delay after its burst starts (DUC
    // delay, analog path, DDC delay). Counting gates from t_rx = t0 + rx_delay, in whole
    // samples, makes gate 0 range zero.
    const size_t delay_samps    = rx_delay_samps();
    const uhd::time_spec_t t_rx = t0 + uhd::time_spec_t::from_ticks(int64_t(delay_samps), rate);

    // recv() takes one pointer per channel: the channel rows of the current ring slot
    std::vector<void*> buffs(num_channels);

    if (cfg.verbose) {
        std::cout << boost::format("[%s] RX range zero is %u samples (%.3f us) after each burst start") % NOW() %
                         delay_samps % (delay_samps / rate * 1e6)
                  << std::endl;
    }
    // Starting at t_rx, the sample count since t_rx gives the pulse and the range gate
    uhd::stream_cmd_t cmd(uhd::stream_cmd_t::STREAM_MODE_START_CONTINUOUS);
    cmd.time_spec  = t_rx;
    cmd.stream_now = false;
    rx_stream->issue_stream_cmd(cmd);
    rx_stream_issued.store(true, std::memory_order_release);

    uhd::rx_metadata_t md;
    size_t offset         = 0;
    size_t dropped_count  = 0;
    size_t timeout_count  = 0;
    size_t overflow_count = 0;
    bool complete         = true;  // false if the current pulse is missing samples

    // Printing can block a real-time thread: only the first max_event_logs of each kind
    const size_t max_event_logs = 20;
    int64_t next_tick           = 0;  // tick since t_rx expected for the next sample
    size_t gap_count            = 0;
    int64_t gap_samps           = 0;  // samples lost in all the gaps

    // The first samples arrive at t_rx, so the first recv() must wait at least that long
    double timeout = (t_rx - usrp->get_time_now()).get_real_secs() + 0.1;

    uint64_t k = 0;
    while (want_active) {
        std::complex<float>* const pulse = rx_slot(k);
        for (size_t c = 0; c < num_channels; c++) {
            buffs[c] = &pulse[c * period + offset];
        }
        const size_t num_samps = std::min<size_t>(spb, period - offset);

        size_t n = 0;
        try {
            n = rx_stream->recv(buffs, num_samps, md, timeout);
        } catch (const uhd::io_error& e) {
            std::cerr << "[" << NOW() << "] Caught an IO exception. " << std::endl;
            std::cerr << e.what() << std::endl;
            break;
        }
        timeout = 0.1;

        switch (md.error_code) {
            case uhd::rx_metadata_t::ERROR_CODE_NONE:
                break;
            case uhd::rx_metadata_t::ERROR_CODE_TIMEOUT:
                timeout_count++;
                continue;
            case uhd::rx_metadata_t::ERROR_CODE_OVERFLOW:
                // Samples were lost. The next packet's time stamp is used to realign, and
                // the gap check below reports how many were lost.
                overflow_count++;
                complete = false;
                if (overflow_count <= max_event_logs) {
                    std::cerr << boost::format("[%s] RX overflow #%u after %u complete pulses") % NOW() %
                                     overflow_count % k
                              << std::endl;
                }
                continue;
            default:
                std::cerr << "[" << NOW() << "] Receiver error: " << md.strerror() << std::endl;
                std::cerr << "[" << NOW() << "] Unexpected error on recv, continuing..." << std::endl;
                complete = false;
                continue;
        }
        if (n == 0) {
            continue;
        }

        // The time stamp tells where these samples belong: tick % period is the range gate
        if (md.has_time_spec) {
            const int64_t tick = (md.time_spec - t_rx).to_ticks(rate);
            const size_t pos   = size_t(tick % period);

            if (tick != next_tick) {
                gap_count++;
                gap_samps += tick - next_tick;
                if (gap_count <= max_event_logs) {
                    std::cerr << boost::format(
                                     "[%s] RX gap #%u: %d samples (%.3f ms) lost, resumed at device time %.6f s") %
                                     NOW() % gap_count % (tick - next_tick) % ((tick - next_tick) / rate * 1e3) %
                                     md.time_spec.get_real_secs()
                              << std::endl;
                }
            }
            next_tick = tick + int64_t(n);
            // The device clock for transmitter() and trigger(). relaxed: a counter, it does not
            // publish other data.
            rx_tick.store(next_tick, std::memory_order_relaxed);
            if (pos != offset) {
                // Out of step (after an overflow): drop this pulse and resume at the
                // right position, so the next pulse starts cleanly at range zero.
                complete = false;
                offset   = (pos + n) % period;
                if (pos + n > size_t(period)) {
                    dropped_count++;
                }
                if (offset == 0) {
                    dropped_count++;
                    complete = true;
                }
                continue;
            }
        } else {
            next_tick += int64_t(n);
            rx_tick.store(next_tick, std::memory_order_relaxed);
        }

        offset += n;
        if (offset < size_t(period)) {
            continue;
        }

        offset = 0;
        if (!complete) {
            dropped_count++;
            complete = true;
            continue;
        }
        k++;
        // Publish pulse k - 1. release: a reader that sees the count also sees its samples.
        rx_pulse_count.store(k, std::memory_order_release);
    }
    rx_stream->issue_stream_cmd(uhd::stream_cmd_t::STREAM_MODE_STOP_CONTINUOUS);

    std::cout << boost::format("[%s] RX received %u pulses") % NOW() % k << std::endl;
    std::cout << boost::format("[%s] RX dropped_count = %u") % NOW() % dropped_count << std::endl;
    std::cout << boost::format("[%s] RX timeout_count = %u") % NOW() % timeout_count << std::endl;
    std::cout << boost::format("[%s] RX overflow_count = %u") % NOW() % overflow_count << std::endl;
    std::cout << boost::format("[%s] RX gaps = %u, %d samples (%.3f ms) lost") % NOW() % gap_count % gap_samps %
                     (gap_samps / rate * 1e3)
              << std::endl;
}

#pragma endregion

#pragma region TRIG

// GPIO pins cannot be streamed, so there are two ways to drive a trigger from the radio:
//   ATR (automatic transmit/receive): the FPGA sets the pin from the radio's TX/RX state.
//     It goes high the moment a TX burst starts at the radio, but the RF only appears
//     after the DUC filter delay (~10.7 us at decimation 64), so an ATR trigger always
//     leads by that delay and cannot be adjusted.
//   Timed commands: the pin is in manual mode (CTRL = 0) and the host writes its OUT
//     register with set_command_time(). The radio holds each write until its clock
//     reaches that time, so the edge lands on an exact device-clock tick (8 ns at
//     125 MHz) no matter when the host sent it. This is the one used here.
//
void transceiver::trigger() const {
    const size_t period = prt_samps();

    uhd::set_thread_priority_safe(1.0F, true);

    // The trigger is on bank FP0A. Only data[0] is routed to radio 0 (below), so only
    // that pin follows the timed commands. The other pins stay with the PS.
    const std::string gpio_bank = "FP0A";
    const uint32_t gpio_pins    = 0x00F;
    const std::string src       = "RF0";

    // Untimed setup, before t0. Timed commands are executed by the radio, so the pin
    // must be sourced from a radio.
    for (const auto& src_bank : usrp->get_gpio_src_banks()) {
        auto srcs = usrp->get_gpio_src(src_bank);
        std::cout << boost::format("[%s] GPIO %s available sources: %s") % NOW() % src_bank %
                         boost::algorithm::join(usrp->get_gpio_srcs(src_bank), ", ")
                  << " -> " << src << std::endl;
        srcs[0] = src;
        usrp->set_gpio_src(src_bank, srcs);
    }

    usrp->set_gpio_attr(gpio_bank, "CTRL", 0, gpio_pins);         // 0 = manual (driven by OUT)
    usrp->set_gpio_attr(gpio_bank, "DDR", gpio_pins, gpio_pins);  // 1 = output
    usrp->set_gpio_attr(gpio_bank, "OUT", 0, gpio_pins);          // start low

    std::cout << boost::format("[%s] GPIO %s data[0] driven by timed commands (CTRL=0x%03x DDR=0x%03x)") % NOW() %
                     gpio_bank % usrp->get_gpio_attr(gpio_bank, "CTRL") %
                     (usrp->get_gpio_attr(gpio_bank, "DDR") & 0xFFF)
              << std::endl;

    const double rate = tx_rate();
    const double rise = cfg.trig_delay;                // after the burst start
    const double hold = double(pulse_samps()) / rate;  // pulse width, after the burst start

    std::cout << boost::format("[%s] GPIO trigger rise %+.3f us, fall %+.3f us from the burst") % NOW() % (rise * 1e6) %
                     ((rise + hold) * 1e6)
              << std::endl;

    // Lead, in pulses. Pulse k is queued once the RX stream has reached pulse k - lead. The
    // lead is set in time and converted at the actual PRF: 5 ms, 8 pulses at 1600 Hz. The
    // RX stream lags the device by its latency, so the lead must stay above it.
    //
    // The first startup_lead pulses (100 ms) are queued right away, without waiting for the
    // RX stream: before RX delivers its first samples, rx_tick says nothing about the device
    // clock, and the first samples come late and all at once, anywhere from 0 to ~32 ms
    // after t0 in the tests. A 5 or 25 ms startup lead still skipped pulses.
    //
    // This works because of the radio's command FIFO (512 words). It filled at ~55 pulses
    // (~110 timed writes, 2 per pulse). When it is full, set_gpio_attr() does not fail:
    // UHD tracks the FIFO space and blocks until the oldest command executes. So while
    // queueing the startup pulses, this thread is paced by the device itself and stays a
    // full FIFO (~55 pulses: 34 ms at 1600 Hz, 14 ms at 4000 Hz) ahead of it. After the
    // startup pulses, the RX stream paces it again, with the shorter lead, so the FIFO
    // stays mostly empty for other commands (the RX stop command goes through it too).
    const double pulses_per_sec = rate / double(period);
    const int64_t lead          = std::max<int64_t>(2, int64_t(std::ceil(5e-3 * pulses_per_sec)));
    const int64_t startup_lead  = std::max<int64_t>(lead, int64_t(std::ceil(100e-3 * pulses_per_sec)));
    std::cout << boost::format("[%s] GPIO queues %d pulses ahead of the RX stream, %d at the start") % NOW() % lead %
                     startup_lead
              << std::endl;
    const int64_t period_i64 = int64_t(period);

    // Pulse k's rise as an RX tick: RX ticks count from t_rx = t0 + rx_delay
    const int64_t rise_tick0 = std::llround(rise * rate) - int64_t(rx_delay_samps());

    // A timed command whose time has passed still executes, but at once, as soon as it
    // arrives: a trigger edge at the wrong moment. So a pulse whose rise the RX stream has
    // already passed is skipped. The RX stream lags the device by its latency (0.1 to 1 ms),
    // so this catches only pulses that are surely late. Printing can block this thread:
    // only the first max_late_logs are logged. The smallest margin (rise minus the RX
    // stream, when the commands were sent) shows how close the run came to being late.
    const size_t max_late_logs = 20;
    uint64_t min_margin_pulse  = 0;
    int64_t min_margin         = INT64_MAX;

    // The RX stream command goes through the same radio command queue as the timed GPIO
    // writes, and the queue runs in order: let it go first (see rx_stream_issued). On the
    // N310's own ARM, get_rx_stream() takes long enough for the trigger to win this race.
    while (want_active && !rx_stream_issued.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    uint64_t k    = 0;
    uint64_t late = 0;
    while (want_active) {
        if (int64_t(k) >= startup_lead && !wait_for_tick((int64_t(k) - lead) * period_i64)) {
            break;
        }
        const uhd::time_spec_t t_burst = t0 + uhd::time_spec_t::from_ticks(int64_t(k) * period_i64, rate);
        const uhd::time_spec_t t_rise  = t_burst + uhd::time_spec_t(rise);

        const int64_t now = rx_tick.load(std::memory_order_relaxed);
        if (now > 0) {
            // Track the minimum margin
            const int64_t margin = int64_t(k) * period_i64 + rise_tick0 - now;
            if (min_margin > margin) {
                min_margin       = margin;
                min_margin_pulse = k;
            }
            if (margin < 0) {
                late++;
                if (late <= max_late_logs) {
                    std::cerr << boost::format(
                                     "[%s] GPIO late #%u: pulse %u (device time %.6f s) skipped, the RX stream "
                                     "is %.3f ms past its rise") %
                                     NOW() % late % k % t_rise.get_real_secs() % (-margin / rate * 1e3)
                              << std::endl;
                }
                k++;
                continue;
            }
        }

        // multi_usrp's command time applies to every register write that follows, from
        // any thread, so clear it right away. The only other register write, the RX stream
        // command, was issued before this loop started.
        usrp->set_command_time(t_rise);
        usrp->set_gpio_attr(gpio_bank, "OUT", gpio_pins, gpio_pins);
        usrp->set_command_time(t_rise + uhd::time_spec_t(hold));
        usrp->set_gpio_attr(gpio_bank, "OUT", 0, gpio_pins);
        usrp->clear_command_time();
        k++;
    }

    // Commands execute in order, so this untimed write lands after the last falling edge
    usrp->set_gpio_attr(gpio_bank, "OUT", 0, gpio_pins);

    std::cout << boost::format("[%s] GPIO triggered %u pulses, %u late (skipped)") % NOW() % (k - late) % late
              << std::endl;
    if (min_margin != INT64_MAX) {
        std::cout
            << boost::format("[%s] GPIO smallest margin %.3f ms, on pulse %u (device time %.6f s)") % NOW() %
                   (min_margin / rate * 1e3) % min_margin_pulse %
                   (t0 + uhd::time_spec_t::from_ticks(int64_t(min_margin_pulse) * period_i64, rate)).get_real_secs()
            << std::endl;
    }
}

#pragma endregion

#pragma region HEALTH

// Watches the device's health sensors while the workers run.
void transceiver::monitor() const {
    const auto has = [](const std::vector<std::string>& names, const std::string& name) {
        return std::find(names.begin(), names.end(), name) != names.end();
    };

    // Look up the names once: each get_*_sensor_names() is an RPC
    const auto mb_names = usrp->get_mboard_sensor_names();
    const bool has_temp = has(mb_names, "temp");
    const bool has_fan  = has(mb_names, "fan");

    struct lock_sensor {
        std::string name;
        std::function<uhd::sensor_value_t()> read;
    };
    std::vector<lock_sensor> locks;
    if (has(mb_names, "ref_locked")) {
        locks.push_back({"mboard ref_locked", [this] { return usrp->get_mboard_sensor("ref_locked"); }});
    }
    for (size_t ch : {0, 1}) {
        if (has(usrp->get_tx_sensor_names(ch), "lo_locked")) {
            locks.push_back({str(boost::format("TX ch %u lo_locked") % ch),
                             [this, ch] { return usrp->get_tx_sensor("lo_locked", ch); }});
        }
        if (has(usrp->get_rx_sensor_names(ch), "lo_locked")) {
            locks.push_back({str(boost::format("RX ch %u lo_locked") % ch),
                             [this, ch] { return usrp->get_rx_sensor("lo_locked", ch); }});
        }
    }
    if (cfg.verbose) {
        std::cout << boost::format("[%s] Monitoring health every %.1f s") % NOW() % cfg.sensor_interval << std::endl;
    }

    // Gains for the capture header, as UHD rounded them
    std::vector<double> tx_gain(num_channels, NAN), rx_gain(num_channels, NAN);
    try {
        for (size_t ch = 0; ch < num_channels; ch++) {
            tx_gain[ch] = usrp->get_tx_gain(ch);
            rx_gain[ch] = usrp->get_rx_gain(ch);
        }
    } catch (const std::exception& e) {
        std::cerr << boost::format("[%s] WARNING: gain read failed, the capture header will have NaN: %s") % NOW() %
                         e.what()
                  << std::endl;
    }

    const auto interval = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<double>(cfg.sensor_interval));
    auto next     = std::chrono::steady_clock::now();
    size_t probes = 0, warnings = 0, captures = 0;
    bool capture_due = true;

    while (want_active) {
        if (capture_due && rx_pulse_count.load(std::memory_order_acquire) >= num_pulses) {
            capture_due = false;
            if (write_capture("data/rx_samples.bin", tx_gain, rx_gain)) {
                captures++;
            } else {
                warnings++;
            }
        }

        // Short steps, so stop() does not wait a whole interval
        if (std::chrono::steady_clock::now() < next) {
            std::this_thread::sleep_for(100ms);
            continue;
        }
        next += interval;
        probes++;
        capture_due = true;

        // A read can fail if the network to MPM hiccups
        try {
            if (has_temp) {
                const double temp = usrp->get_mboard_sensor("temp").to_real();
                const double fan  = has_fan ? usrp->get_mboard_sensor("fan").to_real() : 0.0;
                if (temp > cfg.temp_limit) {
                    warnings++;
                    std::cerr << boost::format(
                                     "[%s] WARNING: device temperature %.1f C is above %.1f C (fan %.0f rpm)") %
                                     NOW() % temp % cfg.temp_limit % fan
                              << std::endl;
                } else if (cfg.verbose) {
                    std::cout << boost::format("[%s] Device temperature %.1f C, fan %.0f rpm") % NOW() % temp % fan
                              << std::endl;
                }
            }
            for (const auto& s : locks) {
                const bool locked = s.read().to_bool();
                if (!locked) {
                    warnings++;
                    std::cerr << boost::format("[%s] WARNING: %s: NOT LOCKED") % NOW() % s.name << std::endl;
                } else if (cfg.verbose > 1) {
                    std::cout << boost::format("[%s] %s: locked") % NOW() % s.name << std::endl;
                }
            }
        } catch (const std::exception& e) {
            warnings++;
            std::cerr << boost::format("[%s] WARNING: sensor read failed: %s") % NOW() % e.what() << std::endl;
        }

        static_assert(std::tuple_size<decltype(cfg.rx_dbfs_to_dbm)>::value == num_channels,
                      "config::rx_dbfs_to_dbm needs one value per channel");
        std::vector<double> dbfs;
        uint64_t pulse = 0;
        if (cfg.verbose && tx_power_dbfs(dbfs, pulse)) {
            const double dbm[2] = {dbfs[0] + cfg.rx_dbfs_to_dbm[0], dbfs[1] + cfg.rx_dbfs_to_dbm[1]};
            std::cout << boost::format("[%s] RX power: %.1f dBm (%.1f dBFS), %.1f dBm (%.1f dBFS)%s") % NOW() %
                             dbm[0] % dbfs[0] % dbm[1] % dbfs[1] %
                             ((dbm[0] > -16 || dbm[1] > -16) ? " (WARNING: max -15 dBm!)" : "")
                      << std::endl;
        }
    }

    std::cout << boost::format("[%s] Sensors probed %u times, %u captures saved, %u warnings") % NOW() % probes %
                     captures % warnings
              << std::endl;
}

#pragma endregion

#pragma region TUNE

// Makes the N310's RF frequency land exactly on freq below 300 MHz, for one direction.
//
// Below 300 MHz the N310 (magnesium) mixes twice: RF = AD9371 LO ("rfic") - ADF4351 LO
// ("lowband"). set_tx_freq() / set_rx_freq() put the ADF4351 at a fixed IF minus freq
// (IF = 1.95 GHz for TX, 2.4418 GHz for RX), then move the AD9371 to ADF4351 + freq.
// Both are fractional-N synthesizers with fixed steps:
//   ADF4351: PFD / 4095, where the PFD is the master clock divided down to <= 25 MHz
//            (25 MHz / 4095 = 6105 Hz at 125 MHz)
//   AD9371:  truncated to whole Hz, then rounded to a grid of 2 * master clock / 33546240 / 4
//            (1.863 Hz between 1.5 and 3 GHz)
// With the ADF4351 where UHD puts it, the AD9371 usually cannot reach ADF4351 + freq
// exactly, so RF is off by up to ~1 Hz, and by a different amount on TX and RX because
// their IFs differ. But only every fifth ADF4351 step lands on the AD9371 grid
// (6105 Hz = 3276.8 AD9371 steps). Moving the ADF4351 by up to two steps (~12 kHz, far
// inside the IF filter) onto one of those makes ADF4351 + freq a grid point, as long as
// freq itself is on the grid. Every multiple of the sample rate (1.953125 MHz) is.
//
// The coerced values UHD returns decide which step works, so nothing depends on the
// constants above being exact. The LOs are shared, so this retunes both channels.
// Returns the RF frequency UHD reports afterwards.
double transceiver::snap_lowband_lo(const double freq, const size_t ch, const bool tx) const {
    const auto set_lo = [&](double f, const std::string& name) {
        return tx ? usrp->set_tx_lo_freq(f, name, ch) : usrp->set_rx_lo_freq(f, name, ch);
    };
    const auto get_lo = [&](const std::string& name) {
        return tx ? usrp->get_tx_lo_freq(name, ch) : usrp->get_rx_lo_freq(name, ch);
    };
    const auto get_rf = [&]() { return tx ? usrp->get_tx_freq(ch) : usrp->get_rx_freq(ch); };

    // At 300 MHz and up the AD9371 makes RF directly
    if (freq >= 300e6) {
        return get_rf();
    }

    const double mcr  = usrp->get_master_clock_rate();
    const double pfd  = mcr / std::ceil(mcr / 25e6);
    const double step = pfd / 4095.0;
    const double k0   = std::round(get_lo("lowband") / step);

    for (int j : {0, 1, -1, 2, -2, 3, -3}) {
        const double lowband = set_lo((k0 + j) * step, "lowband");
        // The AD9371 driver truncates the request to whole Hz before rounding it to its grid,
        // so lowband + freq = ...844.93 Hz became ...844 Hz, past half a grid step (0.93 Hz),
        // and landed one step (1.863 Hz) low. Requesting the nearest whole Hz keeps it within
        // 0.5 Hz of the grid point, so the grid rounding recovers it.
        const double rfic = set_lo(std::round(lowband + freq), "rfic");
        if (std::abs(rfic - lowband - freq) < 1e-4) {
            return get_rf();
        }
    }
    return get_rf();
}

#pragma endregion

#pragma region RX RING

// TX power of the latest pulse, in dBFS per channel. On ARRC radars, a switch driven by
// the trigger feeds RX from a coupler at the amplifier output during the pulse, so gates
// 0 to pulse_samps() - 1 hold the TX pulse. cfg.rx_dbfs_to_dbm converts to dBm.
bool transceiver::tx_power_dbfs(std::vector<double>& dbfs, uint64_t& pulse) const {
    const size_t period = prt_samps();
    const size_t width  = std::min(pulse_samps(), period);

    for (int k = 0; k < 3; k++) {
        // acquire: pairs with the release in receiver()
        const uint64_t n = rx_pulse_count.load(std::memory_order_acquire);
        if (n == 0) {
            return false;
        }
        const std::complex<float>* slot = rx_slot(n - 1);

        dbfs.assign(num_channels, 0.0);
        for (size_t c = 0; c < num_channels; c++) {
            const std::complex<float>* row = slot + c * period;
            double sum                     = 0.0;
            for (size_t i = 0; i < width; i++) {
                sum += std::norm(row[i]);  // |x|^2
            }
            dbfs[c] = 10.0 * std::log10(sum / double(width));
        }

        // Keep the sample reads above from moving below the second count read
        std::atomic_thread_fence(std::memory_order_acquire);
        if (rx_pulse_count.load(std::memory_order_relaxed) < n - 1 + capacity) {
            pulse = n - 1;
            return true;
        }
    }
    return false;
}

// Copies the latest count pulses, oldest first, into out (the ring's layout); first is
// the number of the oldest. Same seqlock check as tx_power_dbfs(): the oldest slot is
// reused when the count reaches first + capacity, which leaves capacity - count PRTs for the
// copy. Returns false if fewer than count pulses have arrived, or if every try was
// overwritten.
bool transceiver::copy_latest_pulses(size_t count, std::vector<std::complex<float>>& out, uint64_t& first) const {
    static_assert(num_pulses < capacity, "the ring must hold more than one capture");
    if (count >= capacity) {
        throw std::invalid_argument("copy_latest_pulses: count must be less than capacity");
    }
    const size_t pulse_size = num_channels * prt_samps();
    out.resize(count * pulse_size);

    for (int k = 0; k < 3; k++) {
        // acquire: pairs with the release in receiver()
        const uint64_t n = rx_pulse_count.load(std::memory_order_acquire);
        if (n < count) {
            return false;
        }
        first = n - count;
        // Slot by slot: the pulses can wrap around the end of the ring
        for (size_t i = 0; i < count; i++) {
            const std::complex<float>* slot = rx_slot(first + i);
            std::copy(slot, slot + pulse_size, out.begin() + i * pulse_size);
        }

        // Keep the sample reads above from moving below the second count read
        std::atomic_thread_fence(std::memory_order_acquire);
        if (rx_pulse_count.load(std::memory_order_relaxed) < first + capacity) {
            return true;
        }
    }
    return false;
}

// Saves the latest num_pulses pulses to path, replacing the file. util/dataview.py
// reads it. Layout, little-endian:
//   header, 24 + 16 x num_channels bytes (56 for 2 channels):
//     uint64 num_channels, uint64 prt_samps, uint64 tx_samps (pulse_samps),
//     float64 tx_gain[num_channels] (dB), float64 rx_gain[num_channels] (dB)
//   then complex64 samples: pulse, channel, range gate
// Every header field is 8 bytes, so the samples stay aligned.
bool transceiver::write_capture(const char* path, const std::vector<double>& tx_gain,
                                const std::vector<double>& rx_gain) const {
    std::vector<std::complex<float>> pulses;
    uint64_t first = 0;
    if (!copy_latest_pulses(num_pulses, pulses, first)) {
        std::cerr << boost::format("[%s] WARNING: could not copy %u pulses from the RX ring for %s") % NOW() %
                         num_pulses % path
                  << std::endl;
        return false;
    }

    FILE* fid = fopen(path, "wb");
    if (fid == nullptr) {
        std::cerr << boost::format("[%s] WARNING: failed to open %s for writing") % NOW() % path << std::endl;
        return false;
    }
    const uint64_t header[3] = {num_channels, prt_samps(), pulse_samps()};
    bool ok                  = fwrite(header, sizeof(header[0]), 3, fid) == 3;
    ok &= fwrite(tx_gain.data(), sizeof(double), num_channels, fid) == num_channels;
    ok &= fwrite(rx_gain.data(), sizeof(double), num_channels, fid) == num_channels;
    ok &= fwrite(pulses.data(), sizeof(pulses[0]), pulses.size(), fid) == pulses.size();
    ok &= fclose(fid) == 0;
    if (!ok) {
        std::cerr << boost::format("[%s] WARNING: failed to write %s") % NOW() % path << std::endl;
        return false;
    }
    if (cfg.verbose > 1) {
        std::cout << boost::format("[%s] Saved pulses %u to %u (%u x %u) to %s") % NOW() % first %
                         (first + num_pulses - 1) % num_channels % prt_samps() % path
                  << std::endl;
    }
    return true;
}

#pragma endregion
