#pragma once

#include "config.hpp"
#include <uhd/usrp/multi_usrp.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <complex>
#include <numeric>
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

    // They depend on the rates the device actually set, so they throw before setup().
    //
    // TX and RX may run at different rates (tx_decimation != rx_decimation). Both are the
    // master clock divided by an integer, so the common unit is the master clock tick (8 ns
    // at 125 MHz): a TX sample lasts tx_decim() ticks, an RX sample rx_decim() ticks. The PRT
    // is a multiple of grid_ticks(), the least common multiple of the two, so it is a whole
    // number of samples at both rates: TX pulse k starts at k * tx_prt_samps() and RX pulse
    // k at k * rx_prt_samps(), the same moment, for every k. Rounding each rate on its own
    // would let the two drift apart by a fraction of a sample per pulse. (TX 8 / RX 10:
    // 15.625 and 12.5 Msps, neither a multiple of the other; the grid is 40 ticks.)
    double tx_rate() const { return checked_rate(tx_rate_); }
    double rx_rate() const { return checked_rate(rx_rate_); }
    int64_t tx_decim() const { return std::llround(clock_rate() / tx_rate()); }
    int64_t rx_decim() const { return std::llround(clock_rate() / rx_rate()); }
    int64_t grid_ticks() const { return std::lcm(tx_decim(), rx_decim()); }
    int64_t prt_ticks() const { return std::llround(clock_rate() / cfg.prf / double(grid_ticks())) * grid_ticks(); }
    size_t tx_prt_samps() const { return size_t(prt_ticks() / tx_decim()); }
    size_t rx_prt_samps() const { return size_t(prt_ticks() / rx_decim()); }
    // The pulse width in TX samples, and the same span in RX samples (range gates)
    size_t tx_pulse_samps() const { return size_t(std::llround(cfg.pulse_width * tx_rate())); }
    size_t rx_pulse_samps() const { return size_t(std::llround(double(tx_pulse_samps()) * rx_rate() / tx_rate())); }
    // Signed: a negative rx_offset (as when measuring it) can make rx_delay() negative, which
    // only means that range zero is before the burst start
    int64_t rx_delay_samps() const { return std::llround(cfg.rx_delay() * rx_rate()); }
    // A multiple of clock / grid_ticks(): a whole number of RF cycles in every PRT, so each
    // pulse starts at the same RF phase on TX and is received at the same phase on RX
    double tune_freq() const {
        const double unit = clock_rate() / double(grid_ticks());
        return std::round(cfg.freq / unit) * unit;
    }

    void setup();
    void start();
    void stop();
    void reconfigure(const config& conf);

 private:
    config cfg;
    uhd::usrp::multi_usrp::sptr usrp;

    double tx_rate_    = 0.0;  // set by setup()
    double rx_rate_    = 0.0;  // set by setup()
    double clock_rate_ = 0.0;  // the master clock rate, set by setup()
    uhd::time_spec_t t0;       // set by start()

    std::atomic<bool> want_active{false};

    // The device clock, as seen in the RX stream: the tick (RX sample count since t_rx)
    // after the last sample received, 0 before the first. receiver() stores it after every
    // recv(). Unlike rx_pulse_count it also advances over gaps, so it always follows the
    // device. transmitter() paces itself on it (see wait_for_tick()).
    mutable std::vector<std::complex<float>> rx_pulses;
    mutable std::atomic<uint64_t> rx_pulse_count{0};
    mutable std::atomic<int64_t> rx_tick{0};

    // Pulse ring: capacity slots of num_channels x rx_prt_samps(), channel-major. receiver()
    // publishes pulse k by storing k + 1 in rx_pulse_count (release); readers check the
    // count again after reading (seqlock), see tx_power_dbfs().
    static constexpr size_t capacity     = 64;
    static constexpr size_t num_pulses   = 16;
    static constexpr size_t num_channels = 2;

    // TX channel of the dummy bursts that drive the ATR trigger (see setup_trigger())
    static constexpr size_t dummy_channel = 2;

    // TX progress for monitor(): pulses queued by transmitter() and the burst ACKs each
    // messenger has counted, per device TX channel (0, 1 and dummy_channel). Comparing
    // them every interval shows when the device stops reporting TX events.
    mutable std::atomic<uint64_t> tx_pulse_count{0};
    mutable std::array<std::atomic<uint64_t>, dummy_channel + 1> tx_ack_count{};

    std::vector<std::thread> threads;

    // Start of the ring slot of pulse k
    std::complex<float>* rx_slot(uint64_t k) const {
        return &rx_pulses[(k % capacity) * num_channels * rx_prt_samps()];
    }

    static double checked_rate(double rate) {
        if (rate <= 0.0) {
            throw std::logic_error("transceiver: call setup() before using the sample rates");
        }
        return rate;
    }
    double clock_rate() const { return checked_rate(clock_rate_); }

    // Worker threads.
    void transmitter() const;
    void receiver() const;
    void monitor() const;
    // void controller() const;

    // Convenience functions
    void setup_trigger();
    bool wait_for_tick(int64_t tick) const;
    double snap_lowband_lo(double freq, size_t ch, bool tx) const;
    bool tx_power_dbfs(std::vector<double>& dbfs, uint64_t& pulse) const;
    bool copy_latest_pulses(size_t count, std::vector<std::complex<float>>& out, uint64_t& first) const;
    bool write_capture(const char* path, const std::vector<double>& tx_gain, const std::vector<double>& rx_gain) const;
};
