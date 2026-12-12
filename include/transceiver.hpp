#pragma once

#include "config.hpp"
#include <uhd/usrp/multi_usrp.hpp>
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <stdexcept>
#include <thread>
#include <vector>

// Owns the device and the worker threads, and applies a config to them.
//
//   transceiver trx(cfg);  // open the device, set the clock and time source
//   trx.setup();           // rates, antennas, tuning, gains
//   trx.start();           // pick t0, start the RX, TX and trigger workers
//   ...
//   trx.stop();            // stop and join the workers
//
// The configuration never changes while the workers run: they read cfg without locks.
// To change it, reconfigure() stops the workers, applies the new values and starts
// again. A restart costs the 0.2 s margin before t0 (see start()).
class transceiver {
 public:
    explicit transceiver(const config& conf);
    ~transceiver();

    transceiver(const transceiver&)            = delete;
    transceiver& operator=(const transceiver&) = delete;

    // Values derived from the configuration. They live here, not in config, because
    // they depend on the sample rates the device actually set, which setup() reads back.
    double tx_rate() const { return checked_rate(tx_rate_); }
    double rx_rate() const { return checked_rate(rx_rate_); }
    size_t prt_samps() const { return size_t(std::llround(tx_rate() / cfg.prf)); }
    size_t pulse_samps() const { return size_t(std::llround(cfg.pulse_width * tx_rate())); }
    size_t rx_delay_samps() const { return size_t(std::llround(cfg.rx_delay * rx_rate())); }
    double tune_freq() const { return std::round(cfg.freq / tx_rate()) * tx_rate(); }

    // Methods that change the device state.
    void setup();
    void start();
    void stop();
    void reconfigure(const config& conf);

 private:
    config cfg;
    uhd::usrp::multi_usrp::sptr usrp;

    double tx_rate_ = 0.0;  // set by setup()
    double rx_rate_ = 0.0;  // set by setup()
    uhd::time_spec_t t0;    // device time of the first pulse, set by start()

    std::atomic<bool> want_active{false};

    // Maps device time to host time: the host steady_clock time, in ns since its epoch, at
    // which the device time was 0. transmitter() and trigger() sleep on the host clock
    // until shortly before a device time, so they convert with it (see host_time()).
    // start() seeds it with one get_time_now(). The two clocks drift apart by a few ppm,
    // so receiver() then keeps it current from the RX time stamps.
    mutable std::atomic<int64_t> host_ns_at_dev_zero{0};

    static constexpr size_t depth          = 64;
    static constexpr size_t capture_pulses = 16;
    static constexpr size_t num_channels   = 2;
    mutable std::vector<std::complex<float>> rx_pulses;
    mutable std::atomic<uint64_t> rx_pulse_count{0};
    std::vector<std::thread> threads;

    // Start of the ring slot that holds complete pulse k (see rx_pulses)
    std::complex<float>* rx_slot(uint64_t k) const { return &rx_pulses[(k % depth) * num_channels * prt_samps()]; }

    // Host steady_clock now, in ns since its epoch
    static int64_t steady_ns() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    // A device time in ns. The whole seconds and the fraction are kept apart until the
    // end, so no precision is lost however long the device has been running.
    static int64_t to_ns(const uhd::time_spec_t& t) {
        return int64_t(t.get_full_secs()) * 1'000'000'000 + std::llround(t.get_frac_secs() * 1e9);
    }

    // Device time t as host steady_clock time
    std::chrono::steady_clock::time_point host_time(const uhd::time_spec_t& t) const {
        // relaxed: the offset is a single value, it does not publish other data
        const int64_t ns = host_ns_at_dev_zero.load(std::memory_order_relaxed) + to_ns(t);
        return std::chrono::steady_clock::time_point(
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds(ns)));
    }

    static double checked_rate(double rate) {
        if (rate <= 0.0) {
            throw std::logic_error("transceiver: call setup() before using the sample rates");
        }
        return rate;
    }

    // Worker threads.
    void transmitter() const;
    void receiver() const;
    void trigger() const;
    void health_monitor() const;

    // Convenience functions
    double snap_lowband_lo(double freq, size_t ch, bool tx) const;
    bool tx_power_dbfs(std::vector<double>& dbfs, uint64_t& pulse) const;
    bool copy_latest_pulses(size_t count, std::vector<std::complex<float>>& out, uint64_t& first) const;
    bool write_capture(const char* path, const std::vector<double>& tx_gain, const std::vector<double>& rx_gain) const;
};
