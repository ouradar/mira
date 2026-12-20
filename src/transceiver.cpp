#include "transceiver.hpp"
#include "common.hpp"
#include "messenger.hpp"
#include <uhd/rfnoc/radio_control.hpp>
#include <uhd/utils/thread.hpp>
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
#include <tuple>

using namespace std::chrono_literals;

#pragma region SETUP

// Opens the device. The clock and time source are set once, here: changing the clock
// source makes the N310 resynchronize its clocks, best done before anything is tuned.
transceiver::transceiver(const config& conf) : cfg(conf) {
    usrp = uhd::usrp::multi_usrp::make(cfg.device_args());

    if (conf.verbose > 1) {
        std::cout << boost::format("Using Device: %s") % usrp->get_pp_string() << std::endl;
    }
    if (conf.verbose) {
        std::cout << boost::format("[%s] Clock and time source: %s") % NOW() % cfg.clock_source << std::endl;
    }
    usrp->set_sync_source(cfg.clock_source, cfg.clock_source);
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

    // UHD coerces the rates; the derived values (tx_prt_samps(), ...) use the ones it set
    tx_rate_    = usrp->get_tx_rate();
    rx_rate_    = usrp->get_rx_rate();
    clock_rate_ = clock_rate;

    // The PRT is counted in master clock ticks (see tx_prt_samps()), which needs each rate
    // to be the clock divided by a whole number. UHD could coerce a rate to one that is not
    // (or not the decimation asked for): then stop rather than drift.
    for (const auto& [name, rate, decimation] :
         {std::make_tuple("TX", tx_rate_, cfg.tx_decimation), std::make_tuple("RX", rx_rate_, cfg.rx_decimation)}) {
        if (std::abs(rate * double(decimation) - clock_rate) > 1e-3) {
            throw std::runtime_error(
                str(boost::format("%s rate %.3f Sps is not the master clock / %d (UHD coerced it)") % name % rate %
                    decimation));
        }
    }
    if (tx_rate_ != rx_rate_) {
        std::cout << boost::format("[%s] TX %.6f Msps, RX %.6f Msps: PRT %u TX samples = %u RX samples") % NOW() %
                         (tx_rate_ / 1e6) % (rx_rate_ / 1e6) % tx_prt_samps() % rx_prt_samps()
                  << std::endl;
    }

    const double rate      = tx_rate();
    const double best_freq = tune_freq();
    const double freq_unit = clock_rate / double(grid_ticks());
    std::cout << boost::format("[%s] Center frequency %.6f MHz -> %.6f MHz (%d x %.6f MHz)") % NOW() %
                     (cfg.freq / 1e6) % (best_freq / 1e6) % int(std::lround(best_freq / freq_unit)) % (freq_unit / 1e6)
              << std::endl;

    // UHD splits a tune between the analog LOs and a digital NCO (the "DSP" shift in the
    // DUC/DDC), putting into the NCO whatever the LOs cannot hit. The NCO is pinned to 0:
    // the LOs run continuously, locked to the sample clock, while the NCO's phase across
    // the idle gaps between bursts is not documented.
    uhd::tune_request_t tune_req(best_freq);
    tune_req.dsp_freq_policy = uhd::tune_request_t::POLICY_MANUAL;
    tune_req.dsp_freq        = 0.0;

    const size_t tx_period = tx_prt_samps();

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

        // A frequency error accumulates: pulse k is off by k * error * tx_period / rate cycles.
        //
        // The error cannot be read below the resolution of the reported frequency. UHD gives
        // RF as a double: below 300 MHz it is rfic - lowband, two ~2 GHz doubles, and a double
        // between 2^30 and 2^31 (1.07 - 2.15 GHz) moves in steps of 2^-22 Hz = 2.4e-7 Hz (one
        // "ulp", unit in the last place). So an exact tune can read back one ulp off, which
        // looked like a phase step of 5.4e-8 deg/pulse at 1600 Hz. The synthesizers themselves
        // land exactly (whole steps of each, see snap_lowband_lo()); only the double rounds.
        // Within two ulps of the largest LO, report the tune as exact.
        const double rfic       = usrp->get_tx_lo_freq("rfic", ch);
        const double resolution = 2.0 * (std::nextafter(rfic, 2.0 * rfic) - rfic);
        const double error      = tx_actual - best_freq;
        if (std::abs(error) <= resolution) {
            std::cout << boost::format("[%s] TX ch %u actual %.6f Hz, exact, phase step 0 deg/pulse") % NOW() % ch %
                             best_freq
                      << std::endl;
        } else {
            const double cycles   = tx_actual * double(tx_period) / rate;
            const double step_deg = 360.0 * (cycles - std::round(cycles));
            std::cout << boost::format(
                             "[%s] TX ch %u actual %.6f Hz (%+.3g Hz off), phase step %.3g deg/pulse (%.3g "
                             "deg/s)") %
                             NOW() % ch % tx_actual % error % step_deg % (step_deg * cfg.prf)
                      << std::endl;
        }

        // For echoes, what matters is RX == TX: the TX phase then cancels on receive.
        // Tolerance: each value is the difference of two ~2 GHz doubles.
        if (std::abs(rx_actual - tx_actual) > 1e-3) {
            std::cerr << boost::format(
                             "[%s] WARNING: ch %u RX %.6f Hz != TX %.6f Hz, echo phase drifts %.3g deg/pulse") %
                             NOW() % ch % rx_actual % tx_actual %
                             (360.0 * (rx_actual - tx_actual) * double(tx_period) / rate)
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

    setup_trigger();
}

// The trigger. GPIO pins cannot be streamed, so the radio drives them one of three ways:
//   Timed commands: the pin is in manual mode (CTRL = 0) and the host writes its OUT
//     register with set_command_time(), two writes per pulse. It needs a real-time thread
//     a few ms ahead of the device, and every write goes through the radio's command FIFO
//     (~110 entries, shared with the RX stream command). A write that arrives after its
//     time still executes, at once: an edge at the wrong moment.
//   ATR (automatic transmit/receive): the FPGA sets the pin from the radio's TX/RX state.
//     It goes high when the radio starts a burst, but the RF only appears after the TX
//     path delay (~10.7 us at decimation 64, almost all of it the DUC filters, see
//     config::duc_delay()), so on ch 0 a plain ATR trigger always leads the RF, and that
//     cannot be adjusted. (The earlier trigger worked around it with ATR on dummy bursts on
//     TX ch 2, radio 1, played trig_delay() after each pulse.)
//   The trigger shaper, in our own FPGA build (UHD 4.11 + atr_shaper.v): on each rising edge
//     of TX ch 0's tx_running, the signal ATR follows (a burst starting at radio 0, before
//     the DUC), each of 4 windows counts master clock ticks (8 ns at 125 MHz) and is active
//     from DELAY to DELAY + WIDTH ticks. A pin map gives each front-panel pin a window, and
//     the pins whose bit is set in gpio_atr's fabric_ctrl register follow their window
//     instead of the ATR or OUT registers. Only the rising edge counts: tx_running falls 32
//     samples after the burst (the zero tail), later than the RF.
// This uses the shaper. A window with DELAY = 0 changes the pin on the same clock cycle as a
// plain ATR edge on ch 0, so DELAY = trig_delay() puts an edge at the 50% point of the RF's
// rising edge (the same trig_offset as the dummy-burst trigger had). The edges come from the
// TX data path, with the 50 ms TX lead: a burst that arrives late is dropped by the radio (a
// late packet), and its trigger with it. Without the shaper in the FPGA (a stock image, or
// the GPIO-fix-only one), readback 21 reads 0x0BADC0DE and trxd runs without a trigger.
void transceiver::setup_trigger() {
    // The shaper's registers sit in radio 0's register space (ch 0). multi_usrp hands out the
    // RFNoC radio block of a channel; regs() is its raw register interface, poke32() a write
    // and peek32() a read, each one control transaction over the CHDR link (not an MPM RPC).
    auto& regs = usrp->get_radio_control(0).regs();

    shaper                = false;
    const uint32_t status = regs.peek32(shaper_status);
    if ((status >> 16) != shaper_magic || ((status >> 8) & 0xFF) != shaper_version) {
        std::cerr << boost::format(
                         "[%s] WARNING: no trigger: the FPGA has no trigger shaper version %u (readback 21 = "
                         "0x%08x). Load the atrshaper image.") %
                         NOW() % shaper_version % status
                  << std::endl;
        return;
    }
    shaper = true;

    const double clock      = clock_rate();
    const double pad        = double(tx_pad_samps()) / tx_rate();
    const int64_t max_ticks = (int64_t(1) << 24) - 1;  // DELAY and WIDTH are 24-bit (134 ms at 125 MHz)
    const int64_t prt       = prt_ticks();

    std::array<uint32_t, config::num_trig_windows> window{}, width{};
    uint32_t pin_map = 0;  // 2 bits per pin: the window it follows
    uint32_t pins    = 0;  // every pin of a window
    uint32_t idle    = 0;  // the inverted windows' pins: high when inactive
    for (size_t k = 0; k < config::num_trig_windows; k++) {
        const char name     = char('A' + k);
        const uint32_t mask = uint32_t(cfg.trig_window_pins[k]);
        const bool on       = cfg.trig_window_on(k);
        const bool invert   = cfg.trig_window_invert[k] != 0;
        // The shaper counts from the burst start; the waveform starts pad later
        const int64_t delay_ticks = std::llround((pad + cfg.trig_delay() + cfg.trig_window_delay[k]) * clock);
        const int64_t width_ticks = trig_window_ticks(k);
        const double width_s      = double(width_ticks) / clock;
        if (on) {
            if (delay_ticks < 0 || delay_ticks > max_ticks || width_ticks < 1 || width_ticks > max_ticks) {
                throw std::runtime_error(
                    str(boost::format("trigger window %c (width %s): delay %d ticks and width %d ticks must be 0 to %d "
                                      "and 1 to %d") %
                        name % cfg.trig_window_text(k) % delay_ticks % width_ticks % max_ticks % max_ticks));
            }
            // The next burst's edge restarts the window: it must have closed by then
            if (delay_ticks + width_ticks > prt) {
                throw std::runtime_error(str(boost::format("trigger window %c (%.3f us + %.3f us after the RF, width "
                                                           "%s) does not end before the next pulse's burst") %
                                             name % (cfg.trig_window_delay[k] * 1e6) % (width_s * 1e6) %
                                             cfg.trig_window_text(k)));
            }
            window[k] = (1u << 31) | uint32_t(delay_ticks);
            width[k]  = uint32_t(width_ticks);
        }
        if (invert) {
            window[k] |= 1u << 30;
            idle |= mask;
        }
        for (uint32_t i = 0; i < 12; i++) {
            if (mask & (1u << i)) {
                pin_map |= uint32_t(k) << (2 * i);
            }
        }
        pins |= mask;
        if (mask && cfg.verbose) {
            if (on) {
                // A following window also shows the pulse and padding its width comes from
                const std::string from = cfg.trig_window_follow[k] ? str(boost::format(", pulse %.3f us %+.3f us") %
                                                                         (double(tx_pulse_samps()) / tx_rate() * 1e6) %
                                                                         (cfg.trig_window_width[k] * 1e6))
                                                                   : "";
                std::cout << boost::format(
                                 "[%s] Trigger window %c on pins 0x%03x: %.3f us to %.3f us from the RF's 50%% point "
                                 "(%.3f us%s)%s (%d + %d ticks from the burst start)") %
                                 NOW() % name % mask % (cfg.trig_window_delay[k] * 1e6) %
                                 ((cfg.trig_window_delay[k] + width_s) * 1e6) % (width_s * 1e6) % from %
                                 (invert ? ", active low" : "") % delay_ticks % width_ticks
                          << std::endl;
            } else {
                std::cout << boost::format("[%s] Trigger window %c on pins 0x%03x: off (held %s)") % NOW() % name %
                                 mask % (invert ? "high" : "low")
                          << std::endl;
            }
        }
    }

    // The pins need a radio source, RF0 for radio 0: the source bank FP0 has one entry per pin.
    // MPM's set_gpio_src only ORs radio-source bits in: a pin that another program (or the
    // earlier dummy-burst trigger, RF2) left on another radio source cannot be moved.
    for (const auto& src_bank : usrp->get_gpio_src_banks()) {
        auto srcs = usrp->get_gpio_src(src_bank);
        for (size_t i = 0; i < srcs.size(); i++) {
            if (pins & (1u << i)) {
                srcs[i] = "RF0";
            }
        }
        usrp->set_gpio_src(src_bank, srcs);
        const auto now = usrp->get_gpio_src(src_bank);
        for (size_t i = 0; i < now.size(); i++) {
            if ((pins & (1u << i)) && now[i] != "RF0") {
                std::cerr << boost::format(
                                 "[%s] WARNING: GPIO %s data[%u] source is %s, not RF0. A previous run (or another "
                                 "program) left a radio source on it: run systemctl restart usrp-hwd on the N310") %
                                 NOW() % src_bank % i % now[i]
                          << std::endl;
            }
        }
    }

    // Bank FP0A is radio 0's gpio_atr. With fabric_ctrl cleared, the pins are in manual mode
    // (CTRL = 0) at their inactive level (OUT); then the shaper takes them over.
    const std::string bank = "FP0A";
    regs.poke32(fp_fabric_ctrl, 0);
    usrp->set_gpio_attr(bank, "CTRL", 0, pins);
    usrp->set_gpio_attr(bank, "OUT", idle, pins);
    usrp->set_gpio_attr(bank, "DDR", pins, pins);  // 1 = output
    for (size_t k = 0; k < config::num_trig_windows; k++) {
        // Width first, then the window register with its enable bit; that write also clears the
        // window's overlap status
        regs.poke32(shaper_width + uint32_t(k) * shaper_stride, width[k]);
        regs.poke32(shaper_window + uint32_t(k) * shaper_stride, window[k]);
    }
    regs.poke32(shaper_pin_map, pin_map);
    regs.poke32(fp_fabric_ctrl, pins);

    std::cout << boost::format("[%s] Trigger shaper on %s pins 0x%03x (pin map 0x%06x), status 0x%08x") % NOW() % bank %
                     pins % pin_map % regs.peek32(shaper_status)
              << std::endl;
}

size_t transceiver::tx_pad_samps() const {
    if (!shaper) {
        return 0;
    }
    // The earliest window opening, in seconds from the ATR edge of a burst with no padding
    double earliest = 0.0;
    for (size_t k = 0; k < config::num_trig_windows; k++) {
        if (cfg.trig_window_on(k)) {
            earliest = std::min(earliest, cfg.trig_delay() + cfg.trig_window_delay[k]);
        }
    }
    // Less 1e-6 sample so that a value that is whole in theory is not rounded up by a hair
    return size_t(std::max(0.0, std::ceil(-earliest * tx_rate() - 1e-6)));
}

// Picks t0 and starts the workers.
void transceiver::start() {
    if (!threads.empty()) {
        throw std::logic_error("transceiver: already started");
    }
    // throws if setup() was not called
    tx_rate();

    // Margin for the streamers and the GPIO setup in the threads. t0 is then rounded up to a
    // multiple of grid_ticks(), counted in master clock ticks (8 ns at 125 MHz). A DUC or
    // DDC at decimation R makes one sample every R ticks; a time spec on a tick between
    // them is moved to a sample by the radio, and which one it picks is not documented. On
    // the grid, every TX burst and the RX start land exactly on a sample of both rates, so
    // where the pulse lands in the RX gates is the same in every run.
    const double mcr    = clock_rate();
    const int64_t grid  = grid_ticks();
    const int64_t ticks = (usrp->get_time_now() + uhd::time_spec_t(0.25)).to_ticks(mcr);
    t0                  = uhd::time_spec_t::from_ticks((ticks + grid - 1) / grid * grid, mcr);
    std::cout << boost::format("[%s] TX/RX start at device time %.6f s") % NOW() % t0.get_real_secs() << std::endl;

    // No worker runs yet, so the ring can be resized: setup() may have changed rx_prt_samps()
    rx_pulses.assign(capacity * num_channels * rx_prt_samps(), {0.0F, 0.0F});
    rx_pulse_count = 0;
    rx_tick        = 0;

    want_active = true;

    if (cfg.verbose > 1) {
        std::cout << boost::format("[%s] Spawning worker threads...") % NOW() << std::endl;
    }

    threads.emplace_back([this]() { receiver(); });
    uhd::set_thread_name(&threads.back(), "receiver");

    threads.emplace_back([this]() { transmitter(); });
    uhd::set_thread_name(&threads.back(), "transmitter");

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
    // Check the new configuration first: an invalid one throws while the radar keeps
    // running with the old one.
    conf.validate();
    stop();
    cfg = conf;
    setup();
    start();
}

#pragma endregion

#pragma region TX

// Sends one timed burst per pulse. Between bursts the radio outputs zeros on its own,
// so the gaps are not underflows.
void transceiver::transmitter() const {
    // One PRT of pulse k, in TX samples (not to scale). The boxes are the burst, the only
    // samples sent; in the idle gap nothing is sent and the radio outputs zeros on its own.
    //
    //   t_burst   t0 + k * tx_period                                         t0 + (k + 1) * tx_period
    //   v         v                                                          v
    //   +---------+-----------------+-----------+                  +---------+-------------
    //   |   pad   |    waveform     |   tail    |      idle        |   pad   |    waveform
    //   |  zeros  |                 | 32 zeros  | radio outputs 0  |  zeros  |
    //   +---------+-----------------+-----------+                  +---------+-------------
    //   |<- pad ->|<---- width ---->|<-- tail ->|
    //   |<--------------- burst --------------->|
    //             |<----------------------- tx_period ---------------------->|
    //   ^         ^
    //   |         +-- the waveform starts: its RF 50% point comes trig_delay() later
    //   +-- the burst starts: tx_running rises and the trigger windows count from here
    //
    // The pulse times (t0 + k * tx_period) are where the waveform starts: the RF and the RX
    // range zero are counted from there. pad (tx_pad_samps(), usually 0) moves only the
    // burst start, t_burst, and with it the ATR edge the trigger windows count from, for
    // windows that open more than trig_delay() before the RF. The tail flushes the DUC.

    const size_t tx_period = tx_prt_samps();
    const size_t rx_period = rx_prt_samps();
    const size_t pad       = tx_pad_samps();
    const size_t width     = tx_pulse_samps();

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
                   NOW() % (rate * 1e-6) % tx_period % (rate / tx_period * 1e-3) % width % (width / rate * 1e6) %
                   num_channels
            << std::endl;
    }

    // Zero tail to flush the DUC's half-band and CIC filters, which interpolate up to the
    // master clock rate. Without it, the last ~21 samples are lost at end of burst.
    const size_t tail  = 32;
    const size_t burst = pad + width + tail;
    std::vector<std::complex<float>> pulse(burst, {0.0F, 0.0F});

    if (burst > tx_period) {
        throw std::runtime_error(
            str(boost::format("TX burst (%u + %u + %u samples) is longer than the PRT (%u samples)") % pad % width %
                tail % tx_period));
    }
    if (pad > 0 && cfg.verbose) {
        std::cout << boost::format("[%s] TX bursts start %u samples (%.3f us) before the waveform, for the trigger") %
                         NOW() % pad % (double(pad) / rate * 1e6)
                  << std::endl;
    }

    std::complex<float>* const waveform = pulse.data() + pad;
    if (cfg.waveform == "rect") {
        std::fill(waveform, waveform + width, std::complex<float>(1.0F, 0.0F));
    } else if (cfg.waveform == "lfm") {
        // Linear chirp from -omega to +omega rad/sample
        const double omega = 2 * M_PI * 0.1e6 / tx_rate();
        for (size_t i = 0; i < width; i++) {
            const double phase = (-omega + omega * double(i) / width) * double(i);
            waveform[i]        = std::complex<float>(std::cos(phase), std::sin(phase));
        }
    } else {
        throw std::runtime_error(str(boost::format("Unknown waveform: %s") % cfg.waveform));
    }

    std::atomic<bool> message_active(true);
    size_t pulse_acks = 0;  // the fewest ACKs on ch 0 and 1, set when the thread ends
    tx_pulse_count.store(0, std::memory_order_relaxed);
    for (auto& acks : tx_ack_count) {
        acks.store(0, std::memory_order_relaxed);
    }
    std::thread pulse_message_thread([&]() { pulse_acks = messenger(tx_stream, message_active, 0, &tx_ack_count[0]); });
    uhd::set_thread_name(&pulse_message_thread, "pulse_messenger");

    // send() returns once the samples are buffered, not sent. Stay about max_lead ahead of
    // the device, or a stop would wait for every pulse queued far into the future. The lead
    // is counted in pulses: pulse k is queued once the RX stream has reached pulse k - lead
    // (see wait_for_pulse below). The first lead pulses are queued right away, before t0.
    const auto max_lead = std::chrono::milliseconds(50);
    const int64_t lead =
        std::max<int64_t>(1, std::llround(std::chrono::duration<double>(max_lead).count() * rate / double(tx_period)));
    const int64_t tx_period_i64 = int64_t(tx_period);
    const int64_t rx_period_i64 = int64_t(rx_period);
    if (cfg.verbose > 1) {
        std::cout << boost::format("[%s] TX queues %d pulses ahead of the RX stream") % NOW() % lead << std::endl;
    }

    // Pulses that could not be sent within 1 s; only the first max_timeout_logs are logged
    const uint64_t max_timeout_logs = 20;
    uint64_t pulse_timeouts         = 0;

    // Sends one burst of samps samples from data (the same samples on every channel of
    // stream) at time t. Returns false if it timed out.
    //
    // The device buffers ~256 KiB of TX samples per channel (~64k sc16 samples, a bit less
    // with small bursts because of the packet headers). Only the burst samples take space,
    // not the idle gaps, so it holds e.g. 331 bursts at decimation 64 but only 50 at
    // decimation 8 (1282 samples each, 31 ms at 1600 Hz), fewer than lead. When it is
    // full, send() blocks until the radio plays a burst and frees space, which can be
    // no sooner than t0 (0.2 s after start()) while the first pulses are queued. So the
    // device paces this thread, and a timeout here is not a reason to give up on the pulse.
    //
    // send() splits a burst into packets of up to get_max_num_samps() (2000) samples and
    // may return after some of them. The rest goes out as a continuation of the same
    // burst (no time spec, no start of burst), or the burst would have no end.
    const auto send_burst = [](const uhd::tx_streamer::sptr& stream, const std::complex<float>* data, size_t samps,
                               const uhd::time_spec_t& t, size_t& sent) {
        const size_t nchan = stream->get_num_channels();
        uhd::tx_metadata_t md;
        md.end_of_burst = true;
        md.time_spec    = t;
        sent            = 0;
        int attempts    = 0;
        while (sent < samps && attempts++ < 10) {
            md.start_of_burst = (sent == 0);
            md.has_time_spec  = (sent == 0);
            const std::vector<const void*> rest(nchan, data + sent);
            sent += stream->send(rest, samps - sent, md, 0.1);
        }
        if (sent == samps) {
            return true;
        }
        // A burst started but not ended would hold the stream: end it with an empty packet
        if (sent > 0) {
            uhd::tx_metadata_t md_end;
            md_end.end_of_burst = true;
            stream->send(std::vector<const void*>(nchan, data), 0, md_end, 0.1);
        }
        return false;
    };

    // Waits until the RX stream reaches the start of pulse j, that is until the device clock
    // has passed t_rx + j * rx_period / rx_rate(). Returns false if the workers are stopping.
    //
    // This is how this thread keeps pace with the device without any host-device clock
    // mapping. recv() only returns samples the device has produced, so rx_tick advances
    // exactly with the device clock. The host clock only times each short sleep, sized from the
    // samples still missing, and every wake-up checks rx_tick again, so host errors (drift, a
    // late wake-up) never add up. A pulse at or below rx_tick returns at once: before t0 rx_tick
    // is 0, so every j up to 0 passes, which lets the thread queue its first lead pulses.
    //
    // rx_tick counts RX samples, so this uses the RX rate, not rate (the TX rate) above.
    const double rx_rate_hz   = rx_rate();
    const auto wait_for_pulse = [this, rx_rate_hz, rx_period_i64](int64_t j) {
        const int64_t tick = j * rx_period_i64;
        while (want_active) {
            const int64_t now = rx_tick.load(std::memory_order_relaxed);
            if (now >= tick) {
                return true;
            }
            // At least 100 us, so a wait that is nearly done does not spin
            const double secs = std::max(double(tick - now) / rx_rate_hz, 100e-6);
            std::this_thread::sleep_for(std::chrono::duration<double>(secs));
        }
        return false;
    };

    uint64_t k = 0;
    while (want_active) {
        if (!wait_for_pulse(int64_t(k) - lead)) {
            break;
        }
        // The waveform of pulse k starts at t0 + k * tx_period; the burst pad samples earlier
        const uhd::time_spec_t t_burst =
            t0 + uhd::time_spec_t::from_ticks(int64_t(k) * tx_period_i64 - int64_t(pad), rate);

        size_t sent = 0;
        if (cfg.tx_enable && !send_burst(tx_stream, pulse.data(), burst, t_burst, sent) &&
            pulse_timeouts++ < max_timeout_logs) {
            std::cerr << boost::format("[%s] TX send timed out on pulse %u (%u of %u samples)") % NOW() % k % sent %
                             burst
                      << std::endl;
        }
        k++;
        tx_pulse_count.store(k, std::memory_order_relaxed);  // for monitor() only, no ordering needed
    }

    // Pulses already queued still go out. Wait past the last one so its ACKs are counted.
    std::this_thread::sleep_for(max_lead + std::chrono::milliseconds(100));
    message_active = false;
    pulse_message_thread.join();

    if (cfg.verbose) {
        std::cout << boost::format("[%s] TX sent %u pulses, %u send timeouts") % NOW() % (cfg.tx_enable ? k : 0) %
                         pulse_timeouts
                  << std::endl;
    }
    // About lead ACKs short at stop is normal: the last bursts may still be queued when the
    // messengers stop. More than that means TX events went missing. One known cause is too
    // many events per second for one radio (see messenger.hpp); another is ACKs that stop
    // for good partway through a run (monitor() logs when). Either way the underflow and
    // late counts above may be short too.
    const size_t sent = cfg.tx_enable ? k : 0;
    if (pulse_acks + size_t(lead) < sent) {
        std::cerr << boost::format(
                         "[%s] TX ch 0/1: %u of %u burst ACKs missing, so underflow and late counts may be "
                         "incomplete (see the TX pulses lines for when the ACKs stopped)") %
                         NOW() % (sent - pulse_acks) % sent
                  << std::endl;
    }
}

#pragma endregion

#pragma region RX

void transceiver::receiver() const {
    // One PRT of pulse
    const size_t rx_period = rx_prt_samps();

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
                         (1.0e-6 * rate) % rx_period % num_channels % spb
                  << std::endl;
    }

    // A pulse's leakage shows up in the RX stream rx_delay() after its burst starts (DUC
    // delay, analog path, DDC delay). Counting gates from t_rx = t0 + rx_delay(), in whole
    // samples, makes gate 0 range zero.
    const int64_t delay_samps   = rx_delay_samps();
    const uhd::time_spec_t t_rx = t0 + uhd::time_spec_t::from_ticks(int64_t(delay_samps), rate);

    // recv() takes one pointer per channel: the channel rows of the current ring slot
    std::vector<void*> buffs(num_channels);

    // The exact rx_delay() too: gate 0 is it rounded to whole samples, so the leakage's 50%
    // point sits at gate rx_delay - delay_samps, within half a sample (util/calibrate.py)
    if (cfg.verbose) {
        std::cout << boost::format(
                         "[%s] RX range zero is %u samples (%.3f us) after each waveform start (exact %.4f)") %
                         NOW() % delay_samps % (delay_samps / rate * 1e6) % (cfg.rx_delay() * rate)
                  << std::endl;
    }
    // Starting at t_rx, the sample count since t_rx gives the pulse and the range gate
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

    // Printing can block a real-time thread: only the first max_event_logs of each kind
    const size_t max_event_logs = 20;
    int64_t next_tick           = 0;  // tick since t_rx expected for the next sample
    int64_t gap_samps           = 0;  // samples lost in all the gaps
    size_t gap_count            = 0;

    // The first samples arrive at t_rx, so the first recv() must wait at least that long
    double timeout = (t_rx - usrp->get_time_now()).get_real_secs() + 0.1;

    uint64_t k = 0;
    while (want_active) {
        std::complex<float>* const pulse = rx_slot(k);
        for (size_t c = 0; c < num_channels; c++) {
            buffs[c] = &pulse[c * rx_period + offset];
        }
        const size_t num_samps = std::min<size_t>(spb, rx_period - offset);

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

        // The time stamp tells where these samples belong: tick % rx_period is the range gate
        if (md.has_time_spec) {
            const int64_t tick = (md.time_spec - t_rx).to_ticks(rate);
            const size_t pos   = size_t(tick % rx_period);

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
            // The device clock for transmitter(). relaxed: a counter, it does not publish other data.
            rx_tick.store(next_tick, std::memory_order_relaxed);
            if (pos != offset) {
                // Out of step (after an overflow): drop this pulse and resume at the
                // right position, so the next pulse starts cleanly at range zero.
                complete = false;
                offset   = (pos + n) % rx_period;
                if (pos + n > size_t(rx_period)) {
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
        if (offset < size_t(rx_period)) {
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
    bool capture_due     = true;
    uint64_t last_pulses = 0;  // TX progress at the previous interval
    std::array<uint64_t, num_channels> last_acks{};
    uint32_t last_overlaps = 0;  // the shaper's overlap counts at the previous interval

    while (want_active) {
        if (capture_due && rx_pulse_count.load(std::memory_order_acquire) >= num_pulses) {
            capture_due = false;
            if (write_capture("data/rx_samples.mira", tx_gain, rx_gain)) {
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

        // Trigger shaper overlaps: a burst started while a window was still open, which restarts
        // the window (setup_trigger() rejects windows longer than the PRT, so expect none).
        // Readback 21 holds the overlap flags in the low word and an 8-bit count per window
        // (saturating at 255) in the high word, which the FPGA latches when the low word is read:
        // read the low word first. Register reads are control transactions, kept out of the
        // real-time threads like the sensors.
        if (shaper) {
            try {
                auto& regs           = usrp->get_radio_control(0).regs();
                const uint32_t lo    = regs.peek32(shaper_status);
                const uint32_t count = regs.peek32(shaper_counts);
                if (count != last_overlaps) {
                    warnings++;
                    std::cerr << boost::format(
                                     "[%s] WARNING: trigger window overlaps (A B C D): %u %u %u %u, flags 0x%x") %
                                     NOW() % (count & 0xFF) % ((count >> 8) & 0xFF) % ((count >> 16) & 0xFF) %
                                     (count >> 24) % ((lo >> 4) & 0xF)
                              << std::endl;
                    last_overlaps = count;
                } else if (cfg.verbose > 1) {
                    std::cout << boost::format("[%s] Trigger shaper status 0x%08x, no new overlaps") % NOW() % lo
                              << std::endl;
                }
            } catch (const std::exception& e) {
                warnings++;
                std::cerr << boost::format("[%s] WARNING: trigger shaper read failed: %s") % NOW() % e.what()
                          << std::endl;
            }
        }

        static_assert(std::tuple_size<decltype(cfg.rx_dbfs_to_dbm)>::value == num_channels,
                      "config::rx_dbfs_to_dbm needs one value per channel");
        std::vector<double> dbfs;
        uint64_t pulse = 0;
        if (cfg.verbose && tx_power_dbfs(dbfs, pulse)) {
            const double dbm[2] = {dbfs[0] + cfg.rx_dbfs_to_dbm[0], dbfs[1] + cfg.rx_dbfs_to_dbm[1]};
            std::cout << boost::format("[%s] RX power: %.1f dBm (%.1f dBFS), %.1f dBm (%.1f dBFS)%s") % NOW() % dbm[0] %
                             dbfs[0] % dbm[1] % dbfs[1] %
                             ((dbm[0] > -16 || dbm[1] > -16) ? " (WARNING: max -15 dBm!)" : "")
                      << std::endl;
        }

        // TX progress: pulses queued and burst ACKs per channel since the last interval. The
        // ACKs trail the pulses by the lead (~50 ms), so the increments match only on
        // average. A channel whose ACKs stop while pulses still go out is marked: the device
        // stopped reporting its TX events (underflows and late bursts with them).
        if (cfg.verbose && cfg.tx_enable) {
            const uint64_t pulses = tx_pulse_count.load(std::memory_order_relaxed);
            std::string line      = str(boost::format("TX pulses %u (+%u), ACKs") % pulses % (pulses - last_pulses));
            std::string stalled;
            for (size_t ch = 0; ch < tx_ack_count.size(); ch++) {
                const uint64_t acks = tx_ack_count[ch].load(std::memory_order_relaxed);
                line += str(boost::format(" ch %u %u (+%u)") % ch % acks % (acks - last_acks[ch]));
                if (last_pulses > 0 && acks == last_acks[ch] && pulses > last_pulses) {
                    stalled += str(boost::format(" %u") % ch);
                }
                last_acks[ch] = acks;
            }
            last_pulses = pulses;
            std::cout << boost::format("[%s] %s%s") % NOW() % line %
                             (stalled.empty() ? "" : " (WARNING: no new ACKs on ch" + stalled + ")")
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
// freq itself is on the grid. The grid is the master clock / 67092480 = / (2^14 x 4095), so
// clock / D is on it when D divides 2^14 x 4095: every power of 2 up to 2^14, 10, 20, 40
// and 80 do, 100 does not (25). tune_freq() then must also be a multiple of clock / 20
// (6.25 MHz), or the snap fails and setup() warns that RX != TX. 50 MHz works for all.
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
// 0 to rx_pulse_samps() - 1 hold the TX pulse. cfg.rx_dbfs_to_dbm converts to dBm.
bool transceiver::tx_power_dbfs(std::vector<double>& dbfs, uint64_t& pulse) const {
    const size_t rx_period = rx_prt_samps();
    const size_t width     = std::min(rx_pulse_samps(), rx_period);

    for (int k = 0; k < 3; k++) {
        // acquire: pairs with the release in receiver()
        const uint64_t n = rx_pulse_count.load(std::memory_order_acquire);
        if (n == 0) {
            return false;
        }
        const std::complex<float>* slot = rx_slot(n - 1);

        dbfs.assign(num_channels, 0.0);
        for (size_t c = 0; c < num_channels; c++) {
            const std::complex<float>* row = slot + c * rx_period;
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
    const size_t pulse_size = num_channels * rx_prt_samps();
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

// Saves the latest num_pulses pulses to path (a .mira file), replacing the file.
// util/dataview.py and the VS Code extension in vscode-mira/ read it. Layout, little-endian:
//   header, 32 + 16 x num_channels bytes (64 for 2 channels):
//     char magic[4] = "MIRA", uint32 version = capture_version,
//     uint64 num_channels, uint64 prt_samps (rx_prt_samps(): range gates per pulse),
//     uint64 tx_samps (rx_pulse_samps(): the pulse width in range gates),
//     float64 tx_gain[num_channels] (dB), float64 rx_gain[num_channels] (dB)
//   then complex64 samples: pulse, channel, range gate
// magic + version take 8 bytes and every other header field is 8 bytes, so the
// samples stay aligned. Bump capture_version whenever the layout changes, and teach
// the readers the new version. Both sample counts are in RX samples, also when TX runs at
// another rate: the readers only see range gates.
bool transceiver::write_capture(const char* path, const std::vector<double>& tx_gain,
                                const std::vector<double>& rx_gain) const {
    constexpr uint32_t capture_version = 1;
    std::vector<std::complex<float>> pulses;
    uint64_t first = 0;
    if (!copy_latest_pulses(num_pulses, pulses, first)) {
        std::cerr << boost::format("[%s] WARNING: could not copy %u pulses from the RX ring for %s") % NOW() %
                         num_pulses % path
                  << std::endl;
        return false;
    }

    // Write to a temporary file, then rename it over path. rename() within one file
    // system is atomic, so a viewer watching path sees either the old capture or the
    // new one, never a half-written file.
    const std::string tmp = std::string(path) + ".tmp";
    FILE* fid             = fopen(tmp.c_str(), "wb");
    if (fid == nullptr) {
        std::cerr << boost::format("[%s] WARNING: failed to open %s for writing") % NOW() % tmp << std::endl;
        return false;
    }
    const char magic[4]      = {'M', 'I', 'R', 'A'};
    const uint64_t header[3] = {num_channels, rx_prt_samps(), rx_pulse_samps()};
    bool ok                  = fwrite(magic, 1, 4, fid) == 4;
    ok &= fwrite(&capture_version, sizeof(capture_version), 1, fid) == 1;
    ok &= fwrite(header, sizeof(header[0]), 3, fid) == 3;
    ok &= fwrite(tx_gain.data(), sizeof(double), num_channels, fid) == num_channels;
    ok &= fwrite(rx_gain.data(), sizeof(double), num_channels, fid) == num_channels;
    ok &= fwrite(pulses.data(), sizeof(pulses[0]), pulses.size(), fid) == pulses.size();
    ok &= fclose(fid) == 0;
    if (!ok || std::rename(tmp.c_str(), path) != 0) {
        std::cerr << boost::format("[%s] WARNING: failed to write %s") % NOW() % path << std::endl;
        std::remove(tmp.c_str());
        return false;
    }
    if (cfg.verbose > 1) {
        std::cout << boost::format("[%s] Saved pulses %u to %u (%u x %u) to %s") % NOW() % first %
                         (first + num_pulses - 1) % num_channels % rx_prt_samps() % path
                  << std::endl;
    }
    return true;
}

#pragma endregion
