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

// Opens the device. The clock and time source are set here, once: they do not depend on
// the radar parameters, and changing the clock source makes the N310 resynchronize its
// clocks, which is best done before anything is tuned.
transceiver::transceiver(const config& conf) : cfg(conf) {
    usrp = uhd::usrp::multi_usrp::make(cfg.args);

    // Show details of the device and its daughterboards.
    if (conf.verbose > 1) {
        std::cout << boost::format("Using Device: %s") % usrp->get_pp_string() << std::endl;
    }

    // Shared time base. TX and RX run on the same device clock, so starting both at t0
    // puts the first pulse at RX sample 0. For an external 10 MHz / PPS reference, use
    // set_clock_source("external"), set_time_source("external") and set_time_next_pps().
    usrp->set_clock_source("internal");
    usrp->set_time_source("internal");
    if (conf.verbose) {
        std::cout << boost::format("[%s] Setting device timestamp to 0...") % NOW() << std::endl;
    }
    usrp->set_time_now(uhd::time_spec_t(0.0));
}

transceiver::~transceiver() { stop(); }

// Applies cfg to the device: sample rates, antennas, tuning and gains. Call it before
// start(), and again after the configuration changes (reconfigure() does this).
void transceiver::setup() {
    if (!threads.empty()) {
        throw std::logic_error("transceiver: stop() before setup()");
    }

    // get clock frequency and print it
    const double clock_rate = usrp->get_master_clock_rate();
    std::cout << boost::format("[%s] Master clock rate: %.3f MHz") % NOW() % (clock_rate / 1e6) << std::endl;

    usrp->set_rx_rate(clock_rate / double(cfg.rx_decimation));
    usrp->set_tx_rate(clock_rate / double(cfg.tx_decimation));

    // Read back the rates actually set, after coercion. From here on, the derived values
    // (prt_samps(), tune_freq(), ...) are valid.
    tx_rate_ = usrp->get_tx_rate();
    rx_rate_ = usrp->get_rx_rate();

    const double rate      = tx_rate();
    const double best_freq = tune_freq();
    std::cout << boost::format("[%s] Center frequency %.6f MHz -> %.6f MHz (%d x %.6f Msps)") % NOW() %
                     (cfg.freq / 1e6) % (best_freq / 1e6) % int(std::lround(best_freq / rate)) % (rate / 1e6)
              << std::endl;

    // A tune request is split between the analog LOs and a digital NCO (the "DSP" shift in
    // the FPGA's DUC/DDC). By default UHD puts any part the LO synthesizer cannot hit into
    // the NCO. Here the NCO is pinned to 0 Hz so only the RF LOs move the signal. They run
    // continuously, phase locked to the reference that also clocks the sample rate. The
    // NCO's phase across the idle gaps between bursts is not documented, so it is left out.
    uhd::tune_request_t tune_req(best_freq);
    tune_req.dsp_freq_policy = uhd::tune_request_t::POLICY_MANUAL;
    tune_req.dsp_freq        = 0.0;

    const size_t period = prt_samps();

    // RF front end. On the N310, TX/RX is the only transmit port. Receiving on RX2 keeps
    // the receiver off the TX/RX switch. Each AD9371 shares its LO across its channel
    // pair, so channels 0 and 1 are tuned together.
    static_assert(std::tuple_size<decltype(cfg.tx_gain)>::value == num_channels &&
                      std::tuple_size<decltype(cfg.rx_gain)>::value == num_channels,
                  "config::tx_gain and rx_gain need one value per channel");
    for (size_t ch : {0, 1}) {
        // Setup the antenna ports.
        usrp->set_tx_antenna("TX/RX", ch);
        usrp->set_rx_antenna("RX2", ch);

        // Tune. Even below 300 MHz, where snap_lowband_lo() then moves the LOs, this is
        // needed: it selects the band (lowband or highband mixing path, RF switches and
        // filter banks) and sets the DSP shift to 0. snap_lowband_lo() only moves the two
        // LO frequencies.
        usrp->set_tx_freq(tune_req, ch);
        usrp->set_rx_freq(tune_req, ch);

        // Below 300 MHz, set_*_freq() leaves the RF up to ~1 Hz off, differently on TX and
        // RX. Move the LOs so both land exactly on best_freq (see snap_lowband_lo). The DSP
        // shift is still 0, so the RF frequencies are the actual frequencies.
        const double tx_actual = snap_lowband_lo(best_freq, ch, true);
        const double rx_actual = snap_lowband_lo(best_freq, ch, false);
        if (cfg.verbose > 1) {
            std::cout << boost::format(
                             "[%s] ch %u LOs: TX rfic %.6f - lowband %.6f Hz, RX rfic %.6f - lowband %.6f Hz") %
                             NOW() % ch % usrp->get_tx_lo_freq("rfic", ch) % usrp->get_tx_lo_freq("lowband", ch) %
                             usrp->get_rx_lo_freq("rfic", ch) % usrp->get_rx_lo_freq("lowband", ch)
                      << std::endl;
        }

        // The synthesizer may land slightly off the requested frequency. Any error
        // accumulates: pulse k is off by k * (error * period / rate) cycles.
        const double cycles   = tx_actual * double(period) / rate;
        const double step_deg = 360.0 * (cycles - std::round(cycles));
        std::cout << boost::format("[%s] TX ch %u actual %.6f Hz, phase step %.3g deg/pulse (%.3g deg/s)") % NOW() %
                         ch % tx_actual % step_deg % (step_deg * cfg.prf)
                  << std::endl;

        // For the echoes, what matters is that the RX LO matches the TX LO exactly. Then
        // the TX phase cancels on receive and a stationary target has a constant phase.
        // Compare with a tolerance: each value is a difference of two ~2 GHz doubles
        if (std::abs(rx_actual - tx_actual) > 1e-3) {
            std::cerr << boost::format(
                             "[%s] WARNING: ch %u RX %.6f Hz != TX %.6f Hz, echo phase drifts %.3g deg/pulse") %
                             NOW() % ch % rx_actual % tx_actual %
                             (360.0 * (rx_actual - tx_actual) * double(period) / rate)
                      << std::endl;
        }

        // TX amplifier. The N310 front end (Magnesium) has no separate "amp on" call. The
        // amp is one of the gain stages, next to the AD9371 attenuator ("rfic") and the
        // DSA ("dsa"). Its supply and enable bits are always on (the driver leaves them on
        // in both ATR states for faster settling). What changes is an RF switch that routes
        // the signal through the amp and the TX filter bank, or around both through a
        // bypass path. The gain profile decides how that switch is set:
        //   "default"                             gain table: amp bypassed below 40 dB of
        //                                         TX gain, in the path from 40 dB up
        //   "default_rf_filter_bypass_always_off" same gain table, but the amp (and the
        //                                         filter bank) are always in the path
        //   "default_rf_filter_bypass_always_on"  amp always bypassed
        //   "manual"                              set "rfic", "dsa" and "amp" (0 or 10 dB)
        //                                         one by one with set_tx_gain(g, name, ch)
        // The driver reads the profile of channel 0 for the whole radio, and it uses the
        // profile only when the gain or frequency is set next. So set it on both channels,
        // before set_tx_gain().
        usrp->set_tx_gain_profile(cfg.tx_amp ? "default_rf_filter_bypass_always_off" : "default", ch);
        usrp->set_tx_gain(cfg.tx_gain[ch], ch);

        // A radar needs a fixed RX gain so echo amplitudes can be compared. The AD9371 has
        // an AGC, but the N310 driver (magnesium) never enables it and does not implement
        // set_rx_agc() (it throws). The gain set here is what the receiver uses.
        usrp->set_rx_gain(cfg.rx_gain[ch], ch);

        // The gain actually set, after UHD rounds it to the steps the stages can do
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

// Picks t0 and starts the RX, TX and trigger workers.
void transceiver::start() {
    if (!threads.empty()) {
        throw std::logic_error("transceiver: already started");
    }
    // throws if setup() was not called
    tx_rate();

    // Seed the device-to-host clock mapping (see host_ns_at_dev_zero). On the N310,
    // get_time_now() is an RPC to MPM, which reads the FPGA's timekeeper somewhere between
    // the two host readings, so the midpoint is the best guess, within half the round trip.
    // receiver() refines it once RX samples arrive.
    const int64_t before       = steady_ns();
    const uhd::time_spec_t now = usrp->get_time_now();
    const int64_t after        = steady_ns();
    host_ns_at_dev_zero.store((before + after) / 2 - to_ns(now), std::memory_order_relaxed);

    // Leave enough margin for the threads to set up before t0: RX and TX create their
    // streamers, and trigger() configures the GPIO.
    t0 = now + uhd::time_spec_t(0.2);
    std::cout << boost::format("[%s] TX/RX start at device time %.6f s") % NOW() % t0.get_real_secs() << std::endl;

    // The shared pulse ring (see rx_pulses). The workers are not running yet, so it can
    // be resized here; its size follows prt_samps(), which setup() may have changed.
    rx_pulses.assign(depth * num_channels * prt_samps(), {0.0F, 0.0F});
    rx_pulse_count = 0;

    want_active = true;

    if (cfg.verbose > 1) {
        std::cout << boost::format("[%s] Spawning worker threads...") % NOW() << std::endl;
    }

    // spawn a thread to handle the RX stream
    threads.emplace_back([this]() { receiver(); });
    uhd::set_thread_name(&threads.back(), "receiver");

    // spawn a thread to handle the TX pulses
    threads.emplace_back([this]() { transmitter(); });
    uhd::set_thread_name(&threads.back(), "transmitter");

    // spawn a thread to drive the GPIO trigger with timed commands
    threads.emplace_back([this]() { trigger(); });
    uhd::set_thread_name(&threads.back(), "trigger");

    // spawn a thread to watch the device's health sensors
    threads.emplace_back([this]() { health_monitor(); });
    uhd::set_thread_name(&threads.back(), "health_monitor");
}

// Stops the workers and waits for them. Each one prints its counters as it exits.
// Safe to call when nothing is running.
void transceiver::stop() {
    want_active = false;
    for (auto& t : threads) {
        t.join();
    }
    threads.clear();
}

// Stops, applies a new configuration and starts again. The device stays open, and its
// clock keeps running, so only t0 is new.
void transceiver::reconfigure(const config& conf) {
    stop();
    cfg = conf;
    setup();
    start();
}

#pragma endregion

#pragma region TX

// Sends one timed burst per pulse, the radio outputs zeros between pulses, so the gaps
// are not underflows.
void transceiver::transmitter() const {
    // One PRT, in TX samples at the host rate (not to scale). Each pulse is one burst:
    // the waveform followed by a zero tail. After the burst, the radio outputs zeros
    // on its own until the next burst.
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
    tx_stream_args.args              = uhd::device_addr_t(cfg.args);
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

    // Zero tail to flush the DUC. Below the master clock rate, the FPGA's DUC interpolates
    // the host samples up to 125 Msps with half-band and CIC filters.
    const size_t tail  = 32;
    const size_t burst = width + tail;
    std::vector<std::complex<float>> pulse(burst, {0.0F, 0.0F});

    if (burst > period) {
        throw std::runtime_error(str(boost::format("TX burst (%u + %u samples) is longer than the PRT (%u samples)") %
                                     width % tail % period));
    }

    // For now, just a simple rectangular pulse or a linear frequency modulated (LFM) chirp.
    if (cfg.waveform == "rect") {
        // A plain rectangular pulse at full scale
        std::fill(pulse.begin(), pulse.begin() + width, std::complex<float>(1.0F, 0.0F));
    } else if (cfg.waveform == "lfm") {
        // A simple linear chirp from -0.5 to +0.5 rad/sample over the pulse.
        for (size_t i = 0; i < width; i++) {
            const double phase = (-0.5 + 0.5 * double(i) / width) * double(i);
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

    // send() returns once the samples are buffered, not when they are transmitted. Left
    // alone, this loop would queue pulses far into the future and a stop would only take
    // effect after they all went out. So stay at most max_lead ahead of the device.
    // host_time() converts device time to host time with the mapping that receiver()
    // keeps current from the RX time stamps, so there is no get_time_now() round trip per
    // pulse, and no drift between the two clocks over a long run.
    const auto max_lead = std::chrono::milliseconds(50);

    uint64_t k = 0;
    while (want_active) {
        const uint64_t tick = k * period;  // from_ticks() takes a signed count
        md.time_spec        = t0 + uhd::time_spec_t::from_ticks(tick, rate);
        std::this_thread::sleep_until(host_time(md.time_spec) - max_lead);

        if (!cfg.tx_enable) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        const size_t sent = tx_stream->send(buffs, burst, md, 0.1);
        if (sent != burst) {
            std::cerr << boost::format("[%s] TX send timed out on pulse %u (%u of %u samples)") % NOW() % k % sent %
                             burst
                      << std::endl;
        }
        k++;
    }

    // Pulses already queued still go out. Wait past the last one so its ACKs are counted.
    std::this_thread::sleep_for(max_lead + std::chrono::milliseconds(100));
    async_active = false;
    async_thread.join();

    if (cfg.verbose) {
        std::cout << boost::format("[%s] TX sent %u pulses") % NOW() % k << std::endl;
    }
}

#pragma endregion

#pragma region RX

void transceiver::receiver() const {
    const size_t period = prt_samps();

    if (cfg.verbose > 1) {
        std::cout << boost::format("[%s] Creating the RX streamer...") % NOW() << std::endl;
    }

    // Set to maximum real-time priority
    uhd::set_thread_priority_safe(1.0F, true);

    // create a receive streamer
    uhd::stream_args_t rx_stream_args("fc32", "sc16");
    rx_stream_args.channels          = {0, 1};
    rx_stream_args.args              = uhd::device_addr_t(cfg.args);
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

    // Range zero. A pulse starts at the radio at t0 + k * PRT, but its leakage into the
    // receiver only shows up rx_delay later in the RX stream: the DUC filter delay,
    // the analog path, then the DDC filter delay on the way back. Both radios run on the
    // same clock, so this delay is fixed. Gate 0 is therefore counted from
    // t_rx = t0 + rx_delay instead of t0. rx_delay is rounded to whole RX samples, which
    // keeps the stream's sample times on the same grid as the gates.
    const size_t delay_samps    = rx_delay_samps();
    const uhd::time_spec_t t_rx = t0 + uhd::time_spec_t::from_ticks(int64_t(delay_samps), rate);

    // Each pulse is received straight into its slot of the shared ring (rx_pulses, see
    // transceiver.hpp): num_channels x period, channel-major. Row c (channel c) starts
    // at pulse[c * period]. Index 0 of each row is the sample taken delay_samps after
    // the burst starts, when the leakage of the pulse appears (range zero).
    // recv() takes one pointer per channel, pointing into those rows.
    std::vector<void*> buffs(num_channels);

    // Start streaming at t_rx, so the RX sample count (tick) since t_rx tells which pulse
    // and which range gate each sample is.
    if (cfg.verbose) {
        std::cout << boost::format("[%s] RX range zero is %u samples (%.3f us) after each burst start") % NOW() %
                         delay_samps % (delay_samps / rate * 1e6)
                  << std::endl;
    }
    uhd::stream_cmd_t cmd(uhd::stream_cmd_t::STREAM_MODE_START_CONTINUOUS);
    cmd.time_spec  = t_rx;
    cmd.stream_now = false;
    rx_stream->issue_stream_cmd(cmd);

    uhd::rx_metadata_t md;
    size_t offset         = 0;
    size_t dropped_count  = 0;
    size_t timeout_count  = 0;
    size_t overflow_count = 0;
    bool complete         = true;  // false if the current pulse is missing samples

    // Event log for overflows and gaps in the stream, to line them up with other events
    // (late triggers, TX errors). Printing from a real-time thread can block, so only the
    // first max_event_logs of each kind are printed; the counters keep counting.
    const size_t max_event_logs = 20;
    int64_t next_tick           = 0;  // tick since t_rx expected for the next sample
    size_t gap_count            = 0;
    int64_t gap_samps           = 0;  // samples lost in all the gaps

    // The first samples arrive at t_rx, so the first recv() must wait at least that long
    double timeout = (t_rx - usrp->get_time_now()).get_real_secs() + 0.1;

    // Device-to-host clock mapping (host_ns_at_dev_zero, used by transmitter() and
    // trigger()). Every recv() that returns samples gives a free pair of readings: the
    // device time of its last sample and the host time when recv() returned. Their
    // difference, host - device, is the clock offset plus the RX latency (network, driver,
    // UHD). The latency varies but has a floor, so the smallest difference over a window
    // comes from the fastest packet and is the closest to the true offset. It is published
    // once per window. If RX stalls, the last value stays: the drift is a few ppm, only
    // microseconds per second, so even a stall of seconds does no harm.
    //
    // The value still includes the smallest RX latency (typically 0.1 to 0.3 ms), so the
    // other threads wake up that much late, which comes out of their lead.
    const int64_t sync_window = 1'000'000'000;  // ns, publish once per second
    const int64_t sync_jump   = 1'000'000;      // ns, a change this big is not drift
    int64_t sync_min          = INT64_MAX;      // smallest host - device in this window
    int64_t sync_start        = steady_ns();
    int64_t sync_first        = 0;
    int64_t sync_first_host   = 0;
    int64_t sync_last         = host_ns_at_dev_zero.load(std::memory_order_relaxed);
    int64_t sync_last_host    = 0;
    int64_t sync_max_step     = 0;
    size_t sync_count         = 0;
    size_t sync_jumps         = 0;

    uint64_t k = 0;
    while (want_active) {
        // Receive straight into the slot of pulse k, stopping at the end of the pulse.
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
        // For the clock mapping
        const int64_t host_ns = steady_ns();
        timeout               = 0.1;

        // Handle error codes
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

        // Check that these samples landed where they belong. The device time stamp of the
        // first sample gives its tick since t_rx, and tick % period is its range gate.
        if (md.has_time_spec) {
            // Clock mapping: host - device for the last sample of this recv()
            const uhd::time_spec_t t_last = md.time_spec + uhd::time_spec_t::from_ticks(int64_t(n) - 1, rate);
            sync_min                      = std::min(sync_min, host_ns - to_ns(t_last));
            if (host_ns - sync_start >= sync_window) {
                const int64_t step = sync_min - sync_last;
                if (sync_count == 0) {
                    // The first one corrects the seed from start(), whose error is up to
                    // half the get_time_now() round trip, so it is not counted as a jump
                    sync_first_host = host_ns;
                    sync_first      = sync_min;
                } else {
                    sync_max_step = std::max(sync_max_step, std::abs(step));
                    if (std::abs(step) > sync_jump && ++sync_jumps <= 5) {
                        // Logging here costs the RX thread a little, but this should not happen
                        std::cerr << boost::format("[%s] WARNING: clock mapping jumped by %+.3f ms") % NOW() %
                                         (step * 1e-6)
                                  << std::endl;
                    }
                }
                host_ns_at_dev_zero.store(sync_min, std::memory_order_relaxed);
                sync_last_host = host_ns;
                sync_last      = sync_min;
                sync_min       = INT64_MAX;
                sync_start     = host_ns;
                sync_count++;
            }

            const int64_t tick = (md.time_spec - t_rx).to_ticks(rate);
            const size_t pos   = size_t(tick % period);

            // A gap: these samples are not the ones expected next, so some were lost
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
        }

        offset += n;
        if (offset < size_t(period)) {
            continue;
        }

        // A full pulse: pulse[c * period + i] is channel c, range gate i
        offset = 0;
        if (!complete) {
            dropped_count++;
            complete = true;
            continue;
        }
        // TODO: Could hand over the pulse to RadarKit here
        k++;
        // Publish pulse k - 1 to the readers. release: a reader that sees the new count
        // (with acquire) also sees all the samples written into the slot before it.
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

    // offset = host - device, so when the device clock runs fast the offset shrinks.
    // Positive drift: the device clock runs faster than the host's steady_clock.
    std::cout << boost::format("[%s] RX clock mapping updated %u times, largest change %.3f us, %u jumps") % NOW() %
                     sync_count % (sync_max_step * 1e-3) % sync_jumps
              << std::endl;
    if (sync_count > 1) {
        std::cout << boost::format("[%s] RX device clock drift %+.3f ppm relative to the host") % NOW() %
                         (-double(sync_last - sync_first) / double(sync_last_host - sync_first_host) * 1e6)
                  << std::endl;
    }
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
//     125 MHz) no matter when the host sent it. This is what is being used, so the edge
//     can be placed anywhere relative to the RF.
//
// Raises the trigger trig_lead seconds before each pulse's RF starts and lowers it when
// the RF ends. Pulse k's burst starts at the radio at t0 + k * PRT, and its RF appears
// tx_delay later (the DUC filter delay, measured on the scope).
//
// The radio's command queue is short, so this thread only stays max_lead ahead of the
// device (a few pulses), unlike transmitter()'s 50 ms. It runs while want_active is set. At
// stop, transmitter() may already have queued up to ~50 ms of pulses that still go on air;
// those get no trigger.
void transceiver::trigger() const {
    const size_t period = prt_samps();

    uhd::set_thread_priority_safe(1.0F, true);

    // The trigger is on bank FP0A. Only data[0] is routed to radio 0 (below), so only
    // that pin follows the timed commands. The other pins stay with the PS.
    const std::string gpio_bank = "FP0A";
    const uint32_t gpio_pins    = 0x00F;
    const std::string src       = "RF0";

    // GPIO setup. This runs inside the 0.2 s margin before t0, alongside the streamer setup
    // in the RX and TX threads. These writes are untimed: no command time is set yet.
    // Timed commands are executed by the radio, so the pin must be sourced from a radio.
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
    const double rise = cfg.tx_delay - cfg.trig_lead;                 // after the burst start
    const double fall = cfg.tx_delay + double(pulse_samps()) / rate;  // RF end

    std::cout << boost::format("[%s] GPIO trigger %.3f us before the RF (rise %+.3f us, fall %+.3f us)") % NOW() %
                     (cfg.trig_lead * 1e6) % (rise * 1e6) % (fall * 1e6)
              << std::endl;

    // The device-to-host clock mapping comes from receiver() (see host_time()), as in
    // transmitter(). It matters more here: with only 5 ms of lead, a fixed mapping would
    // make the commands late after some minutes of clock drift.
    const auto max_lead = std::chrono::milliseconds(5);

    // Wake-up delay: how long after the requested time sleep_until() returned. A delay above
    // max_lead makes the trigger late. The largest one is printed at exit, so host stalls
    // show up even when they stay under max_lead. Late pulses are logged with a time stamp,
    // the first max_late_logs only, because printing can block this thread.
    const size_t max_late_logs = 20;
    double max_wake_delay      = 0.0;  // s
    uint64_t max_wake_pulse    = 0;

    uint64_t k    = 0;
    uint64_t late = 0;
    while (want_active) {
        const uint64_t tick            = k * period;
        const uhd::time_spec_t t_burst = t0 + uhd::time_spec_t::from_ticks(tick, rate);
        const uhd::time_spec_t t_rise  = t_burst + uhd::time_spec_t(rise);
        const auto host_at_rise        = host_time(t_rise);
        const auto wake_at             = host_at_rise - max_lead;
        std::this_thread::sleep_until(wake_at);

        const auto now          = std::chrono::steady_clock::now();
        const double wake_delay = std::chrono::duration<double>(now - wake_at).count();
        if (wake_delay > max_wake_delay) {
            max_wake_delay = wake_delay;
            max_wake_pulse = k;
        }

        // A command whose time has passed still executes, but late, as soon as it arrives
        if (now > host_at_rise) {
            late++;
            if (late <= max_late_logs) {
                std::cerr << boost::format(
                                 "[%s] GPIO late #%u: pulse %u (device time %.6f s) sent %.3f ms after its "
                                 "rise, woke %.3f ms late") %
                                 NOW() % late % k % t_rise.get_real_secs() %
                                 (std::chrono::duration<double>(now - host_at_rise).count() * 1e3) % (wake_delay * 1e3)
                          << std::endl;
            }
        }

        // multi_usrp's command time applies to every register write that follows, from
        // any thread, so clear it right away. No other thread writes registers while
        // pulses run.
        usrp->set_command_time(t_rise);
        usrp->set_gpio_attr(gpio_bank, "OUT", gpio_pins, gpio_pins);
        usrp->set_command_time(t_burst + uhd::time_spec_t(fall));
        usrp->set_gpio_attr(gpio_bank, "OUT", 0, gpio_pins);
        usrp->clear_command_time();
        k++;
    }

    // Commands execute in order, so this untimed write lands after the last falling edge
    usrp->set_gpio_attr(gpio_bank, "OUT", 0, gpio_pins);

    std::cout << boost::format("[%s] GPIO triggered %u pulses, %u late") % NOW() % k % late << std::endl;
    std::cout << boost::format("[%s] GPIO largest wake-up delay %.3f ms, on pulse %u (device time %.6f s)") % NOW() %
                     (max_wake_delay * 1e3) % max_wake_pulse %
                     (t0 + uhd::time_spec_t::from_ticks(int64_t(max_wake_pulse * period), rate)).get_real_secs()
              << std::endl;
}

#pragma endregion

#pragma region HEALTH

// Watches the device's health sensors while the workers run.
void transceiver::health_monitor() const {
    const auto has = [](const std::vector<std::string>& names, const std::string& name) {
        return std::find(names.begin(), names.end(), name) != names.end();
    };

    // Look up the names once: each get_*_sensor_names() is also an RPC call.
    const auto mb_names = usrp->get_mboard_sensor_names();
    const bool has_temp = has(mb_names, "temp");
    const bool has_fan  = has(mb_names, "fan");

    // Lock indicators to check: a label and a function that reads it.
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

    // Gains for the rx_samples.bin header, read back from the device after UHD rounded
    // them to the steps the stages can do.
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
        // A capture is due once per interval if there is enough pulses.
        if (capture_due && rx_pulse_count.load(std::memory_order_acquire) >= capture_pulses) {
            capture_due = false;
            if (write_capture("data/rx_samples.bin", tx_gain, rx_gain)) {
                captures++;
            } else {
                warnings++;
            }
        }

        // Sleep in short steps so that stop() does not wait up to a whole interval.
        if (std::chrono::steady_clock::now() < next) {
            std::this_thread::sleep_for(100ms);
            continue;
        }
        next += interval;
        probes++;
        capture_due = true;

        // A read can fail (e.g., if the network to MPM hiccups).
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

        // TX power, estimated from the latest received pulse.
        static_assert(std::tuple_size<decltype(cfg.rx_dbfs_to_dbm)>::value == num_channels,
                      "config::rx_dbfs_to_dbm needs one value per channel");
        std::vector<double> dbfs;
        uint64_t pulse = 0;
        if (cfg.verbose && tx_power_dbfs(dbfs, pulse)) {
            const double dbm[2] = {dbfs[0] + cfg.rx_dbfs_to_dbm[0], dbfs[1] + cfg.rx_dbfs_to_dbm[1]};
            std::cout << boost::format("[%s] RX power: %.1f dBFS (%.1f dBm), %.1f dBFS (%.1f dBm)%s") % NOW() %
                             dbfs[0] % dbm[0] % dbfs[1] % dbm[1] %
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
//   AD9371:  whole Hz, then rounded to a grid of 2 * master clock / 33546240 / 4
//            (1.863 Hz between 1.5 and 3 GHz)
// With the ADF4351 where UHD puts it, the AD9371 usually cannot reach ADF4351 + freq
// exactly, so RF is off by up to ~1 Hz, and by a different amount on TX and RX because
// their IFs differ. But only every fifth ADF4351 step lands on the AD9371 grid
// (6105 Hz = 3276.8 AD9371 steps). Moving the ADF4351 by up to two steps (~12 kHz, far
// inside the IF filter) onto one of those makes ADF4351 + freq a grid point, as long as
// freq itself is on the grid. Every multiple of the sample rate (1.953125 MHz) is.
//
// The LOs are set directly with set_{tx,rx}_lo_freq(), and the coerced values UHD returns
// decide which step works, so nothing here depends on the constants above being exact.
// Both LOs are shared by the two channels of the AD9371, so this retunes both channels.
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
        const double rfic    = set_lo(lowband + freq, "rfic");
        if (std::abs(rfic - lowband - freq) < 1e-4) {
            return get_rf();
        }
    }
    return get_rf();
}

#pragma endregion

#pragma region RX RING

// Estimates the average power of the TX waveform from the latest complete pulse in the
// shared ring (rx_pulses). With ARRC radars, a fast switch driven by the GPIO trigger
// feeds the receiver from a coupler at the amplifier output while the trigger is high, that is
// during the TX pulse. So range gates 0 to pulse_samps() - 1 hold clean samples of the
// transmitted pulse, and the estimate is the mean of |x|^2 over them, for each channel.
// It is in dB relative to full scale, so a full-scale tone reads 0 dBFS). cfg.rx_dbfs_to_dbm[c],
// measured once against a power meter, converts it to dBm at the amplifier output.
bool transceiver::tx_power_dbfs(std::vector<double>& dbfs, uint64_t& pulse) const {
    const size_t period = prt_samps();
    const size_t width  = std::min(pulse_samps(), period);

    for (int k = 0; k < 3; k++) {
        // acquire: pairs with the release in receiver(), use the samples of pulse n - 1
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
                sum += std::norm(row[i]);  // std::norm() = |x|^2
            }
            dbfs[c] = 10.0 * std::log10(sum / double(width));
        }

        // Keep the sample reads above from moving below the second count read
        std::atomic_thread_fence(std::memory_order_acquire);
        if (rx_pulse_count.load(std::memory_order_relaxed) < n - 1 + depth) {
            pulse = n - 1;
            return true;
        }
    }
    return false;
}

// Copies the latest count complete pulses out of the shared ring, oldest first, into out
// (count x num_channels x prt_samps(), the ring's layout). first is the number of the
// oldest one. The pulses are consecutive: RX publishes them in order, and an incomplete
// pulse is dropped without taking a number.
//
// Same seqlock check as tx_power_dbfs(): RX starts reusing the slot of the oldest pulse,
// n - count, when rx_pulse_count reaches n - count + depth. With depth well above count
// that leaves depth - count PRTs for the copy, which takes well under a millisecond.
// Returns false if fewer than count pulses have arrived, or if every attempt was
// overwritten.
bool transceiver::copy_latest_pulses(size_t count, std::vector<std::complex<float>>& out, uint64_t& first) const {
    static_assert(capture_pulses < depth, "the ring must hold more than one capture");
    if (count >= depth) {
        throw std::invalid_argument("copy_latest_pulses: count must be less than depth");
    }
    const size_t pulse_size = num_channels * prt_samps();
    out.resize(count * pulse_size);

    for (int k = 0; k < 3; k++) {
        // acquire: pairs with the release in receiver(), the samples of pulses below n
        // are complete
        const uint64_t n = rx_pulse_count.load(std::memory_order_acquire);
        if (n < count) {
            return false;
        }
        first = n - count;
        // Copy slot by slot: consecutive pulses can wrap around the end of the ring
        for (size_t i = 0; i < count; i++) {
            const std::complex<float>* slot = rx_slot(first + i);
            std::copy(slot, slot + pulse_size, out.begin() + i * pulse_size);
        }

        // Keep the sample reads above from moving below the second count read
        std::atomic_thread_fence(std::memory_order_acquire);
        if (rx_pulse_count.load(std::memory_order_relaxed) < first + depth) {
            return true;
        }
    }
    return false;
}

// Saves the latest capture_pulses pulses to path, replacing the file. plot_rx.py and
// view_rx.py read it. Layout, little-endian:
//   header, 24 + 16 x num_channels bytes (56 for 2 channels):
//     uint64 num_channels, uint64 prt_samps, uint64 tx_samps (pulse_samps),
//     float64 tx_gain[num_channels] (dB), float64 rx_gain[num_channels] (dB)
//   then complex64 samples: pulse, channel, range gate
// Every header field is 8 bytes, so the complex64 samples after it stay aligned.
// Returns false (and prints why) if nothing was saved.
bool transceiver::write_capture(const char* path, const std::vector<double>& tx_gain,
                                const std::vector<double>& rx_gain) const {
    std::vector<std::complex<float>> pulses;
    uint64_t first = 0;
    if (!copy_latest_pulses(capture_pulses, pulses, first)) {
        std::cerr << boost::format("[%s] WARNING: could not copy %u pulses from the RX ring for %s") % NOW() %
                         capture_pulses % path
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
    ok                       = ok && fwrite(tx_gain.data(), sizeof(double), num_channels, fid) == num_channels;
    ok                       = ok && fwrite(rx_gain.data(), sizeof(double), num_channels, fid) == num_channels;
    ok                       = ok && fwrite(pulses.data(), sizeof(pulses[0]), pulses.size(), fid) == pulses.size();
    ok                       = (fclose(fid) == 0) && ok;
    if (!ok) {
        std::cerr << boost::format("[%s] WARNING: failed to write %s") % NOW() % path << std::endl;
        return false;
    }
    if (cfg.verbose > 1) {
        std::cout << boost::format("[%s] Saved pulses %u to %u (%u x %u) to %s") % NOW() % first %
                         (first + capture_pulses - 1) % num_channels % prt_samps() % path
                  << std::endl;
    }
    return true;
}

#pragma endregion
