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
#include <string>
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
    // at 125 MHz): a TX sample lasts tx_decimation() ticks, an RX sample rx_decimation()
    // ticks. The PRT is a multiple of grid_ticks(), the least common multiple of the two, so
    // it is a whole number of samples at both rates: TX pulse k starts at k * tx_prt_samps()
    // and RX pulse k at k * rx_prt_samps(), the same moment, for every k. Rounding each rate
    // on its own would let the two drift apart by a fraction of a sample per pulse. (TX 8 /
    // RX 10: 15.625 and 12.5 Msps, neither a multiple of the other; the grid is 40 ticks.)
    double tx_rate() const { return checked_rate(tx_rate_); }
    double rx_rate() const { return checked_rate(rx_rate_); }
    int64_t tx_decimation() const { return std::llround(clock_rate() / tx_rate()); }
    int64_t rx_decimation() const { return std::llround(clock_rate() / rx_rate()); }
    int64_t grid_ticks() const { return std::lcm(tx_decimation(), rx_decimation()); }
    int64_t prt_ticks() const { return std::llround(clock_rate() / cfg.prf / double(grid_ticks())) * grid_ticks(); }
    size_t tx_prt_samps() const { return size_t(prt_ticks() / tx_decimation()); }
    size_t rx_prt_samps() const { return size_t(prt_ticks() / rx_decimation()); }
    // The pulse width in TX samples, and the same span in RX samples (range gates)
    size_t tx_pulse_samps() const { return size_t(std::llround(cfg.pulsewidth * tx_rate())); }
    size_t rx_pulse_samps() const { return size_t(std::llround(double(tx_pulse_samps()) * rx_rate() / tx_rate())); }
    // Zeros at the start of every TX burst, before the waveform, in TX samples. The trigger
    // shaper counts from the ATR edge that a burst raises when it starts, so a trigger window
    // can open no earlier than trig_delay() before the RF. A window that opens earlier
    // (trig_window_delay below -trig_delay()) needs the burst to start earlier: by this many
    // samples, rounded up. The waveform, and so the RF and the RX range zero, stay where they
    // are. 0 without the shaper.
    size_t tx_pad_samps() const;
    // Trigger window k's width in master clock ticks. A window that follows the pulse
    // (config::trig_window_follow) is the pulse the radio sends, tx_pulse_samps() whole TX
    // samples, plus its padding, so it changes with pulsewidth and stays exact in ticks: with
    // padding 0 it closes at the 50% point of the RF's falling edge, which comes
    // tx_pulse_samps() samples after the rising one. A fixed window is its width alone. Not
    // checked here (setup_trigger() does): it may be 0 or less.
    int64_t trig_window_ticks(size_t k) const {
        const int64_t extra = std::llround(cfg.trig_window_width[k] * clock_rate());
        return cfg.trig_window_follow[k] ? int64_t(tx_pulse_samps()) * tx_decimation() + extra : extra;
    }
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

    // True once a worker has ended on an error. The other workers are then stopping too; the
    // caller still calls stop() to join them. start() clears it.
    bool failed() const { return failed_; }

 private:
    config cfg;
    uhd::usrp::multi_usrp::sptr usrp;

    double tx_rate_    = 0.0;  // set by setup()
    double rx_rate_    = 0.0;  // set by setup()
    double clock_rate_ = 0.0;  // the master clock rate, set by setup()
    uhd::time_spec_t t0;       // set by start()

    // Cleared by stop(), or by fail() in a worker
    mutable std::atomic<bool> want_active{false};
    mutable std::atomic<bool> failed_{false};

    // The device clock, as seen in the RX stream: the tick (RX sample count since t_rx)
    // after the last sample received, 0 before the first. receiver() stores it after every
    // recv(). Unlike rx_pulse_count it also advances over gaps, so it always follows the
    // device. transmitter() paces itself on it (see wait_for_pulse there).
    mutable std::vector<std::complex<float>> rx_pulses;
    mutable std::atomic<uint64_t> rx_pulse_count{0};
    mutable std::atomic<int64_t> rx_tick{0};

    // Pulse ring: capacity slots of num_channels x rx_prt_samps(), channel-major. receiver()
    // publishes pulse k by storing k + 1 in rx_pulse_count (release); readers check the
    // count again after reading (seqlock), see tx_power_dbfs().
    static constexpr size_t capacity     = 64;
    static constexpr size_t num_pulses   = 16;
    static constexpr size_t num_channels = 2;

    // Zeros at the end of every TX burst, in TX samples. They flush the DUC's half-band and CIC
    // filters, which interpolate up to the master clock rate: without them, the last ~21
    // samples are lost at end of burst.
    static constexpr size_t tx_tail_samps = 32;

    // Device channels of pair i (TX tx_channels[i] with RX rx_channels[i]; config::tx_gain[i],
    // rx_gain[i], tx_ack_count[i], ring and capture row i). Radio 0 has ch 0 and 1 (RF0, RF1),
    // radio 1 has ch 2 and 3 (RF2, RF3), each on its own daughterboard and AD9371.
    //
    // TX: each radio has its own TX event path (see messenger.hpp), so one channel per radio
    // gets the whole ~8000 events/s and the burst ACKs keep up to about twice the PRF of ch 0
    // and 1. The trigger shaper follows ch 0, so tx_channels[0] must stay 0.
    //
    // RX: one channel per radio too, so each pair sits whole on one daughterboard. The other
    // pair's transmitter and receiver are then on another board and chip, not next to this
    // pair's receiver inside one AD9371, which improves the isolation between the pairs, and
    // both pairs have the same leakage path (TX/RX to RX2 on the same board).
    //
    // Each radio has its own LOs, so the phase between the two channels changes at every
    // tune, on TX and on RX; within a run it stays fixed.
    static constexpr std::array<size_t, num_channels> tx_channels = {0, 2};
    static constexpr std::array<size_t, num_channels> rx_channels = {0, 2};

    // The FPGA's trigger shaper (see setup_trigger()), in radio 0's register space. Settings
    // register n is at host address 0x80000 + 8 n (UHD's ctrlport_to_settings_bus), readback
    // n at the same place. The settings registers are write-only: they read 0x0BADC0DE.
    static constexpr uint32_t shaper_pin_map = 0x80638;  // reg 199, 2 bits per FP pin: its window
    static constexpr uint32_t shaper_window  = 0x80640;  // reg 200 + 2k, window k: enable, invert, delay
    static constexpr uint32_t shaper_width   = 0x80648;  // reg 201 + 2k, window k: width
    static constexpr uint32_t shaper_stride  = 0x10;     // between windows
    static constexpr uint32_t fp_fabric_ctrl = 0x805F0;  // reg 190, gpio_atr's fabric_ctrl: pin follows the shaper
    static constexpr uint32_t shaper_status  = 0x800A8;  // readback 21: magic, version, overlap flags, enables
    static constexpr uint32_t shaper_counts  = 0x800AC;  // readback 21, upper word: overlap counts
    static constexpr uint32_t shaper_magic   = 0xA75A;
    static constexpr uint32_t shaper_version = 2;

    // Set by setup_trigger(): the FPGA has the shaper (version shaper_version), and the
    // trigger is on. Written before the threads start and only read by them.
    bool shaper = false;

    // TX progress for monitor(): pulses queued by transmitter() and the burst ACKs the
    // messenger has counted, per TX channel. Comparing them every interval shows when the
    // device stops reporting TX events.
    mutable std::atomic<uint64_t> tx_pulse_count{0};
    mutable std::array<std::atomic<uint64_t>, num_channels> tx_ack_count{};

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

    // Runs a worker. An exception that leaves a thread's function ends the whole process at
    // once (std::terminate), so this catches it and calls fail() instead.
    void run_worker(const char* name, void (transceiver::*worker)() const) const;
    // Logs the error, marks the run as failed and tells every worker to stop.
    void fail(const char* name, const std::string& what) const;

    // Worker threads.
    void transmitter() const;
    void receiver() const;
    void monitor() const;
    // void controller() const;

    // Convenience functions
    void setup_trigger();
    double snap_lowband_lo(double freq, size_t ch, bool tx) const;
    bool tx_power_dbfs(std::vector<double>& dbfs, uint64_t& pulse) const;
    bool copy_latest_pulses(size_t count, std::vector<std::complex<float>>& out, uint64_t& first) const;
    bool write_capture(const char* path, const std::vector<double>& tx_gain, const std::vector<double>& rx_gain) const;
};
