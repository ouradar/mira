#pragma once

#include <array>
#include <string>

// The radar parameters. Plain values only: no device, no threads. The values below are
// the hard-coded defaults. At startup, main() overrides them with read() from the
// preference file (pref.conf), then with the command line.
// A transceiver keeps its own copy, so the caller can change this object freely and
// hand it over with transceiver::reconfigure().
class config {
 public:
    int verbose = 0;

    // The USRP device. device_args() joins these into the device args string that UHD takes.
    std::string type         = "n3xx";            // device family; UHD only looks for this kind
    std::string addr         = "192.168.20.2";    // port for the samples: SFP1, 10 GbE (HG FPGA image)
    std::string mgmt_addr    = "192.168.21.109";  // RJ45 port: MPM, the N310's control software
    std::string clock_source = "internal";        // "internal", "external" or "gpsdo"
    double master_clock_rate = 125e6;             // in Hz; the sample rates are this / decimation
    // Extra device args, added after the members above (empty: none). When a key appears
    // twice, UHD keeps the last value, so "addr=192.168.10.2" here replaces addr.
    std::string args;

    int tx_decimation = 64;
    int rx_decimation = 64;

    double freq          = 50.0e6;   // RF frequency in Hz, snapped by tune_freq()
    double prf           = 1600.0;   // pulse repetition frequency in Hz
    double pulse_width   = 80.0e-6;  // transmit pulse width in seconds
    std::string waveform = "lfm";    // "rect" or "lfm"

    // Decimation: the sample rate is master_clock_rate / decimation. The FPGA splits it into
    // up to 3 half-bands (one per factor of 2) and a CIC for the rest, R = N / 2^h, at most
    // max_cic_ratio. validate() takes any even decimation it can build this way: up to
    // 256 (N / 2 odd), 512 (N / 4 odd) or 1024 (a multiple of 8). Odd ones (CIC only) are
    // rejected.
    // TX and RX may differ (e.g. TX 2, RX 8; RX must be a whole multiple of TX): the PRT is
    // then a whole number of samples at both rates, see transceiver::tx_prt_samps().

    bool tx_enable = true;

    // TX gain, one per channel, 0 - 65 dB on the N310. Specified in dB, in 0.5 dB steps.
    // RX gain, one per channel, 0 to 75 dB on the N310. Specified in dB, in 0.5 dB steps.
    // RX power calibration to map dBFS to dBm, one per channel.
    std::array<double, 2> tx_gain        = {0.0, 0.0};
    std::array<double, 2> rx_gain        = {0.0, 0.0};
    std::array<double, 2> rx_dbfs_to_dbm = {0.0, 0.0};  // in dB

    // RX offset: the fixed part of rx_delay(), in seconds:
    // rx_delay() = rx_offset + duc_delay(tx_decimation) + ddc_delay(rx_decimation), so that
    // range gate 0 is where the leakage reaches 50%. It is what the DUC and DDC do not
    // explain: the TX path after the radio (JESD204B, AD9371, analog chain), the leakage, and
    // the RX path before the radio. Measured on 2026-12-21 with util/calibrate.py
    // (rx_offset = 0, rect pulse, the RX DC offset removed), UHD 4.11 and the HG trigger-shaper
    // FPGA image, 125 MHz clock: 1.7296 and 1.7299 us on ch 0 and 1 at TX 2 / RX 10; TX/RX 2/4,
    // 8/8 and 2/32 land within 8, 12 and 26 ns of it. On UHD 4.9 and its FPGA image it was
    // 1.629 us (2026-12-17, both decimations at N; the 16 delays measured on 2026-12-16 fit
    // within 0.2 RX samples): the 4.11 image adds ~100 ns on the RX side. It changes with
    // master_clock_rate (the AD9371 profile): 1.754 us at 122.88 MHz, 1.411 us at 153.6 MHz.
    double rx_offset = 1.73e-6;

    // Trigger offset: the fixed part of trig_delay(), in seconds:
    // trig_delay() = duc_delay(tx_decimation) + trig_offset, the time from a burst's first
    // waveform sample to the 50% point of the RF's rising edge, as seen from the ATR edge that
    // the burst raises. It is what the DUC does not explain: the fixed TX path after the radio
    // (JESD204B, AD9371, analog chain) minus the ATR's own latency to the front-panel pin.
    // Measured on the scope on 2026-12-17 with the earlier trigger, the ATR of a dummy burst
    // on TX ch 2 (trig_offset = 0, rect pulse): the RF's 50% point came 560 ns after the ATR
    // edge starts, at N = 2 and at N = 8 alike (within 5 ns), which also confirms duc_delay().
    // The trigger shaper starts counting on the same ATR edge (tx_running), on ch 0, so the
    // value should carry over: duc_delay(64) + 0.56 us = 10.72 us, the ~10.7 us lead of the
    // ch 0 ATR over the RF seen before. Checked with the shaper on 2026-12-21 (TX decimation 2,
    // scope at 1 us/div): the RF starts within ~40 ns of the pin's edge. The edge is slow on the
    // present load: it crosses 0.8 V 40 ns and 1.6 V 150 ns after it starts, so a receiver
    // with a 1.6 V threshold sees it ~150 ns late. It changes with master_clock_rate (the
    // AD9371 profile): 0.42 us at 153.6 MHz, 0.56 us at 122.88 MHz too.
    double trig_offset = 0.56e-6;

    // The trigger windows A to D (index 0 to 3), made by the FPGA's trigger shaper (see
    // transceiver::setup_trigger()). Window k is active from trig_window_delay[k] after the
    // 50% point of each RF pulse's rising edge, in seconds, for a width, on the front-panel
    // pins in the bit mask trig_window_pins[k] (bit i = FP0 data[i], pins 0 to 11). The width
    // is one of two kinds, set by trig_window_follow[k]:
    //   following (true): the pulse width plus trig_window_width[k], the padding (any sign,
    //     as long as the sum is positive). The pulse is the one the radio sends, whole TX
    //     samples (transceiver::tx_pulse_samps()), so with delay 0 and padding 0 the window
    //     closes at the 50% point of the RF's falling edge, and it follows pulse_width;
    //   fixed (false): trig_window_width[k] seconds, whatever the pulse. Width 0 turns the
    //     window off.
    // In the preference file both come from the one key trig_window_width, a number for a
    // fixed width or "pulse" with an optional signed padding for a following one:
    // "trig_window_width = pulse, pulse+4e-6, 1e-6, 0". An off window holds its pins at the
    // inactive level: low, or high with trig_window_invert[k] (active low). A pin belongs
    // to one window at most. A negative delay opens the window before the RF; when that is
    // earlier than the ATR edge itself, each burst starts with zeros (transceiver::
    // tx_pad_samps()). A window must close before the next pulse's burst starts.
    static constexpr size_t num_trig_windows                       = 4;
    std::array<double, num_trig_windows> trig_window_delay         = {0.0, 0.0, 0.0, 0.0};
    std::array<bool, num_trig_windows> trig_window_follow          = {true, false, false, false};
    std::array<double, num_trig_windows> trig_window_width         = {0.0, 0.0, 0.0, 0.0};
    std::array<unsigned long, num_trig_windows> trig_window_pins   = {0x003, 0x00C, 0x030, 0x000};
    std::array<unsigned long, num_trig_windows> trig_window_invert = {0, 0, 0, 0};

    // Window k is on: it follows the pulse, or has a fixed width above 0
    bool trig_window_on(size_t k) const { return trig_window_follow[k] || trig_window_width[k] > 0.0; }

    // Window k's width as written in the preference file: "pulse", "pulse+4e-06" or "1e-06"
    std::string trig_window_text(size_t k) const;

    // Health monitoring (see monitor()): how often to read the sensors (and to
    // save a capture to data/rx_samples.mira), and the motherboard temperature above
    // which to warn.
    double sensor_interval = 5.0;   // in seconds
    double temp_limit      = 70.0;  // in deg C

    // TX power calibration (see tx_power_dbfs()), one per channel: dBm at the amplifier
    // output of channel c = dBFS measured through its coupler + rx_dbfs_to_dbm[c]. Measure
    // them with a power meter; they change with rx_gain and the coupler. 0 until
    // calibrated. In the preference file: "rx_dbfs_to_dbm = 25.0, 24.5".

    // The device args string for multi_usrp::make(), "type=n3xx,mgmt_addr=...,addr=...,
    // master_clock_rate=125000000", then args. An empty member is left out.
    std::string device_args() const;

    // Reads a preference file of "key = value" lines, where key is a member name above
    // ("freq = 50e6", "tx_enable = true"). '#' starts a comment. Members the file does not
    // mention keep their current values. Returns false if the file cannot be opened.
    // Throws on an unknown key or a value that does not parse, so a typo is not ignored.
    bool read(const std::string& path);

    // The largest CIC ratio R in the FPGA: CIC_MAX_INTERP = 128 in the DUC (the DDC's
    // CIC_MAX_DECIM is 255), in rfnoc_block_duc.v in UHD 4.9 and rfnoc_block_duc_ss.v on master,
    // the build the N310 runs.
    static constexpr int max_cic_ratio = 128;

    // The DUC's delay at that decimation, in seconds: from a burst's time spec to the 50%
    // point of its rising edge at the DUC output, derived from the FPGA's filters (see
    // config.cpp). It is the only part of the TX path that depends on the decimation.
    double duc_delay(int decimation) const;

    // The DDC's delay at that decimation, in seconds: from a signal at the radio's input
    // to the RX sample whose time spec it shows up at, derived from the FPGA's filters (see
    // config.cpp). It is the only part of the RX path that depends on the decimation.
    double ddc_delay(int decimation) const;

    // The delays, in seconds from a pulse's burst start, computed from the members above
    // whenever they are asked for, so they always follow the decimations:
    // rx_delay(): to range zero, where the TX leakage in the RX stream reaches 50%, so
    //   rx_offset + duc_delay(tx_decimation) + ddc_delay(rx_decimation);
    // trig_delay(): from the ATR edge (the burst's first waveform sample) to the 50% point of
    //   the RF's rising edge, so duc_delay(tx_decimation) + trig_offset. A trigger window
    //   with delay 0 opens trig_delay() after the edge.
    double rx_delay() const { return rx_offset + duc_delay(tx_decimation) + ddc_delay(rx_decimation); }
    double trig_delay() const { return duc_delay(tx_decimation) + trig_offset; }

    // Checks that rx_decimation and tx_decimation are decimations the FPGA can build (see
    // rx_decimation above), that rx_decimation is a whole multiple of tx_decimation, that
    // trig_delay() is not negative, and that the trigger windows have valid widths and pins
    // (the checks that need the sample rates, and so the pulse in whole samples, are in
    // transceiver::setup_trigger()). Throws
    // std::invalid_argument otherwise. main() calls it
    // before opening the device, transceiver::reconfigure() before stopping the threads.
    void validate() const;
};
