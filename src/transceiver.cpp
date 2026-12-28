// The transceiver: opening the device, setup(), start(), stop(), reconfigure(), and the
// low-band LO snap. The workers and the trigger are in their own files: transmitter.cpp,
// receiver.cpp, monitor.cpp and trigger.cpp, all members of the class in transceiver.hpp.

#include "transceiver.hpp"
#include "common.hpp"
#include <uhd/utils/thread.hpp>
#include <boost/format.hpp>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>
#include <tuple>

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
    usrp->set_clock_source(cfg.clock_source);
    usrp->set_time_source(cfg.clock_source);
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
    // Each AD9371 (one per radio) shares one TX LO and one RX LO between its two channels:
    // ch 0 and 1 on radio 0, ch 2 and 3 on radio 1. Pair ch is TX tx = tx_channels[ch] and
    // RX rx = rx_channels[ch], both on the same radio, so each radio's LOs are tuned and
    // snapped by its own pair.
    static_assert(std::tuple_size<decltype(cfg.tx_gain)>::value == num_channels &&
                      std::tuple_size<decltype(cfg.rx_gain)>::value == num_channels,
                  "config::tx_gain and rx_gain need one value per channel");
    for (size_t ch = 0; ch < num_channels; ch++) {
        const size_t tx = tx_channels[ch];
        const size_t rx = rx_channels[ch];
        usrp->set_tx_antenna("TX/RX", tx);
        usrp->set_rx_antenna("RX2", rx);

        // Needed even below 300 MHz: it selects the band (mixing path, RF switches, filter
        // banks). snap_lowband_lo() then only moves the LO frequencies.
        usrp->set_tx_freq(tune_req, tx);
        usrp->set_rx_freq(tune_req, rx);

        // Below 300 MHz, set_*_freq() leaves TX and RX up to ~1 Hz off, by different amounts
        const double tx_actual = snap_lowband_lo(best_freq, tx, true);
        const double rx_actual = snap_lowband_lo(best_freq, rx, false);
        if (cfg.verbose > 1) {
            std::cout << boost::format(
                             "[%s] TX ch %u LOs: rfic %.6f - lowband %.6f Hz, RX ch %u LOs: rfic %.6f - lowband %.6f "
                             "Hz") %
                             NOW() % tx % usrp->get_tx_lo_freq("rfic", tx) % usrp->get_tx_lo_freq("lowband", tx) % rx %
                             usrp->get_rx_lo_freq("rfic", rx) % usrp->get_rx_lo_freq("lowband", rx)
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
        const double rfic       = usrp->get_tx_lo_freq("rfic", tx);
        const double resolution = 2.0 * (std::nextafter(rfic, 2.0 * rfic) - rfic);
        const double error      = tx_actual - best_freq;
        if (std::abs(error) <= resolution) {
            std::cout << boost::format("[%s] TX ch %u actual %.6f Hz, exact, phase step 0 deg/pulse") % NOW() % tx %
                             best_freq
                      << std::endl;
        } else {
            const double cycles   = tx_actual * double(tx_period) / rate;
            const double step_deg = 360.0 * (cycles - std::round(cycles));
            std::cout << boost::format(
                             "[%s] TX ch %u actual %.6f Hz (%+.3g Hz off), phase step %.3g deg/pulse (%.3g "
                             "deg/s)") %
                             NOW() % tx % tx_actual % error % step_deg % (step_deg * cfg.prf)
                      << std::endl;
        }

        // For echoes, what matters is RX == TX: the TX phase then cancels on receive.
        // Tolerance: each value is the difference of two ~2 GHz doubles.
        if (std::abs(rx_actual - tx_actual) > 1e-3) {
            std::cerr << boost::format(
                             "[%s] WARNING: RX ch %u %.6f Hz != TX ch %u %.6f Hz, echo phase drifts %.3g deg/pulse") %
                             NOW() % rx % rx_actual % tx % tx_actual %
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
        // The driver uses the radio's first channel's profile (ch 0 or 2) for the whole radio,
        // and only at the next gain or frequency change, so set it before set_tx_gain().
        usrp->set_tx_gain_profile("default_rf_filter_bypass_always_off", tx);
        usrp->set_tx_gain(cfg.tx_gain[ch], tx);

        // Fixed RX gain: the N310 driver never enables the AD9371's AGC (set_rx_agc() throws)
        usrp->set_rx_gain(cfg.rx_gain[ch], rx);

        // Read back the gain profile and verify
        if (usrp->get_tx_gain_profile(tx) != "default_rf_filter_bypass_always_off") {
            std::cerr << boost::format(
                             "[%s] WARNING: TX ch %u gain profile is %s, not default_rf_filter_bypass_always_off") %
                             NOW() % tx % usrp->get_tx_gain_profile(tx)
                      << std::endl;
        }

        // get_*_gain() returns the gain after UHD rounded it to the stages' steps
        if (cfg.verbose) {
            std::cout << boost::format("[%s] RX ch %u: %.6f MHz, G = %.1f dB (range %.1f to %.1f dB)") % NOW() % rx %
                             (usrp->get_rx_freq(rx) / 1e6) % usrp->get_rx_gain(rx) %
                             usrp->get_rx_gain_range(rx).start() % usrp->get_rx_gain_range(rx).stop()
                      << std::endl;
            std::cout << boost::format("[%s] TX ch %u: %.6f MHz, G = %.1f dB (range %.1f to %.1f dB)") % NOW() % tx %
                             (usrp->get_tx_freq(tx) / 1e6) % usrp->get_tx_gain(tx) %
                             usrp->get_tx_gain_range(tx).start() % usrp->get_tx_gain_range(tx).stop()
                      << std::endl;
        }
    }

    setup_trigger();

    // The burst must fit in the PRT, checked here because the padding depends on the trigger
    // shaper that setup_trigger() found
    const size_t pad   = tx_pad_samps();
    const size_t width = tx_pulse_samps();
    if (width < 1) {
        throw std::runtime_error(str(boost::format("pulsewidth = %g s is less than one TX sample at %.6f Msps") %
                                     cfg.pulsewidth % (rate / 1e6)));
    }
    if (pad + width + tx_tail_samps > tx_period) {
        throw std::runtime_error(
            str(boost::format("TX burst (%u + %u + %u samples) is longer than the PRT (%u samples)") % pad % width %
                size_t(tx_tail_samps) % tx_period));
    }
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

    failed_     = false;
    want_active = true;

    if (cfg.verbose > 1) {
        std::cout << boost::format("[%s] Spawning worker threads...") % NOW() << std::endl;
    }

    threads.emplace_back([this]() { run_worker("receiver", &transceiver::receiver); });
    uhd::set_thread_name(&threads.back(), "receiver");

    threads.emplace_back([this]() { run_worker("transmitter", &transceiver::transmitter); });
    uhd::set_thread_name(&threads.back(), "transmitter");

    threads.emplace_back([this]() { run_worker("monitor", &transceiver::monitor); });
    uhd::set_thread_name(&threads.back(), "monitor");
}

void transceiver::run_worker(const char* name, void (transceiver::*worker)() const) const {
    try {
        (this->*worker)();
    } catch (const std::exception& e) {
        fail(name, e.what());
    } catch (...) {
        fail(name, "unknown exception");
    }
}

void transceiver::fail(const char* name, const std::string& what) const {
    failed_     = true;
    want_active = false;
    std::cerr << boost::format("[%s] ERROR: %s failed, stopping: %s") % NOW() % name % what << std::endl;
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
        // so lowband + freq = ...844.93 Hz becomes ...844 Hz, past half a grid step (0.93 Hz),
        // and lands one step (1.863 Hz) low. Requesting the nearest whole Hz keeps it within
        // 0.5 Hz of the grid point, so the grid rounding recovers it.
        const double rfic = set_lo(std::round(lowband + freq), "rfic");
        if (std::abs(rfic - lowband - freq) < 1e-4) {
            return get_rf();
        }
    }
    return get_rf();
}

#pragma endregion
