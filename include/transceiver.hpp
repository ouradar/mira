#pragma once

#include "config.hpp"
#include <uhd/usrp/multi_usrp.hpp>
#include <atomic>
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
//   trx.start();           // pick t0, start the workers
//   ...
//   trx.stop();            // stop and join the workers
//
// cfg never changes while the workers run, so they read it without locks. To change it,
// reconfigure() stops the workers and starts them again.
class transceiver {
 public:
    explicit transceiver(const config& conf);
    ~transceiver();

    transceiver(const transceiver&)            = delete;
    transceiver& operator=(const transceiver&) = delete;

    // They depend on the rates the device actually set, so they throw before setup()
    double tx_rate() const { return checked_rate(tx_rate_); }
    double rx_rate() const { return checked_rate(rx_rate_); }
    size_t prt_samps() const { return size_t(std::llround(tx_rate() / cfg.prf)); }
    size_t pulse_samps() const { return size_t(std::llround(cfg.pulse_width * tx_rate())); }
    size_t rx_delay_samps() const { return size_t(std::llround(cfg.rx_delay * rx_rate())); }
    double tune_freq() const { return std::round(cfg.freq / tx_rate()) * tx_rate(); }

    void setup();
    void start();
    void stop();
    void reconfigure(const config& conf);

 private:
    config cfg;
    uhd::usrp::multi_usrp::sptr usrp;

    double tx_rate_ = 0.0;  // set by setup()
    double rx_rate_ = 0.0;  // set by setup()
    uhd::time_spec_t t0;    // set by start()

    std::atomic<bool> want_active{false};

    // The device clock, as seen in the RX stream: the tick (RX sample count since t_rx)
    // after the last sample received, 0 before the first. receiver() stores it after every
    // recv(). Unlike rx_pulse_count it also advances over gaps, so it always follows the
    // device. transmitter() and trigger() pace themselves on it (see wait_for_tick()).
    mutable std::vector<std::complex<float>> rx_pulses;
    mutable std::atomic<uint64_t> rx_pulse_count{0};
    mutable std::atomic<int64_t> rx_tick{0};

    // Set by receiver() once its timed stream command is issued; trigger() waits for it. The
    // radio executes its command queue in order, so a stream command queued behind the
    // trigger's first GPIO edges (timed up to 8 pulses after t0) would run after its own
    // time: ERROR_CODE_LATE_COMMAND, and RX never starts.
    mutable std::atomic<bool> rx_stream_issued{false};

    // Pulse ring: capacity slots of num_channels x prt_samps(), channel-major. receiver()
    // publishes pulse k by storing k + 1 in rx_pulse_count (release); readers check the
    // count again after reading (seqlock), see tx_power_dbfs().
    static constexpr size_t capacity     = 64;
    static constexpr size_t num_pulses   = 16;
    static constexpr size_t num_channels = 2;

    std::vector<std::thread> threads;

    // Start of the ring slot of pulse k
    std::complex<float>* rx_slot(uint64_t k) const { return &rx_pulses[(k % capacity) * num_channels * prt_samps()]; }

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
    void monitor() const;
    // void controller() const;

    // Convenience functions
    bool wait_for_tick(int64_t tick) const;
    double snap_lowband_lo(double freq, size_t ch, bool tx) const;
    bool tx_power_dbfs(std::vector<double>& dbfs, uint64_t& pulse) const;
    bool copy_latest_pulses(size_t count, std::vector<std::complex<float>>& out, uint64_t& first) const;
    bool write_capture(const char* path, const std::vector<double>& tx_gain, const std::vector<double>& rx_gain) const;
};
