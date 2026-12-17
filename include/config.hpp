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
    double master_clock_rate = 125e6;             // in Hz; the sample rates are this / decimation

    // Extra device args, added after the members above (empty: none). When a key appears
    // twice, UHD keeps the last value, so "addr=192.168.10.2" here replaces addr.
    std::string args;

    // Decimation: the sample rate is master_clock_rate / decimation. The FPGA splits it into
    // up to 3 half-bands (one per factor of 2) and a CIC for the rest, R = N / 2^h, at most
    // max_cic_ratio. validate() takes any even decimation it can build this way: up to
    // 256 (N / 2 odd), 512 (N / 4 odd) or 1024 (a multiple of 8). Odd ones (CIC only) are
    // rejected.
    // TX and RX may differ (e.g. TX 8, RX 2): the PRT is then a whole number of samples at
    // both rates, see transceiver::tx_prt_samps().
    int rx_decimation = 64;
    int tx_decimation = 64;

    double freq        = 50.0e6;   // RF frequency in Hz, snapped by tune_freq()
    double prf         = 1600.0;   // pulse repetition frequency in Hz
    double pulse_width = 80.0e-6;  // transmit pulse width in seconds

    // Send the TX bursts and the trigger's dummy bursts. false runs RX only, without a trigger
    bool tx_enable = true;

    // TX gain, one per channel, 0 - 65 dB on the N310. Specified in dB, in 0.5 dB steps.
    // Each channel has its own attenuator in the AD9371 and its own amp stage, so the two
    // can differ (only the LO is shared). In the preference file: "tx_gain = 13.0, 13.0".
    // Frequency (GHz) | Maximum Output Power (dBm) when all amplifiers are enabled
    // 0.01 – 0.5      | 16
    // 0. 5 – 1        | 18
    // 1 – 4           | 18
    // 4 – 6           | 12
    std::array<double, 2> tx_gain = {13.0, 13.0};

    // RX gain, one per channel, 0 to 75 dB on the N310. Specified in dB, in 0.5 dB steps.
    // In the preference file: "rx_gain = 20.0, 20.0".
    std::array<double, 2> rx_gain = {20.0, 20.0};

    // RX offset: the fixed part of rx_delay(), in seconds:
    // rx_delay() = rx_offset + duc_delay(tx_decimation) + ddc_delay(rx_decimation), so that
    // range gate 0 is where the leakage reaches 50%. It is what the DUC and DDC do not
    // explain: the TX path after the radio (JESD204B, AD9371, analog chain), the leakage, and
    // the RX path before the radio. Measured on 2026-12-17 in the RX capture (rx_offset = 0,
    // both decimations at N, rect pulse, the RX DC offset removed): 1.630 us at N = 2 and
    // 1.628 us at N = 8. At N = 64 and 128 the leakage rises within one gate, so the 50%
    // point is only good to ~0.3 sample there (1.77 and 1.75 us). The 16 delays measured on
    // 2026-12-16 fit within 0.2 RX samples. It may change with master_clock_rate.
    double rx_offset = 1.629e-6;

    // Trigger offset: the fixed part of trig_delay(), in seconds:
    // trig_delay() = duc_delay(tx_decimation) + trig_offset, so that the ATR edge marks the 50%
    // point of the RF pulse's rising edge. It is what the DUC does not explain: the fixed TX
    // path after the radio (JESD204B, AD9371, analog chain) minus the ATR's own latency to the
    // front-panel pin. Measured on the scope on 2026-12-17 (trig_offset = 0, rect pulse): the
    // RF's 50% point came 560 ns after the ATR edge starts, at N = 2 and at N = 8 alike (within
    // 5 ns), which also confirms duc_delay(). The edge is slow on the present load: it
    // crosses 0.8 V 40 ns and 1.6 V 150 ns after it starts, so a receiver with a 1.6 V
    // threshold sees it ~150 ns late. It may change with master_clock_rate (the AD9371 profile).
    double trig_offset  = 0.56e-6;
    double trig_padding = 0.0;

    // Transmit waveform name
    std::string waveform = "lfm";

    // Health monitoring (see monitor()): how often to read the sensors (and to
    // save a capture to data/rx_samples.mira), and the motherboard temperature above
    // which to warn.
    double sensor_interval = 5.0;   // in seconds
    double temp_limit      = 70.0;  // in deg C

    // TX power calibration (see tx_power_dbfs()), one per channel: dBm at the amplifier
    // output of channel c = dBFS measured through its coupler + rx_dbfs_to_dbm[c]. Measure
    // them with a power meter; they change with rx_gain and the coupler. 0 until
    // calibrated. In the preference file: "rx_dbfs_to_dbm = 25.0, 24.5".
    std::array<double, 2> rx_dbfs_to_dbm = {0.0, 0.0};  // in dB

    // The device args string for multi_usrp::make(), "type=n3xx,mgmt_addr=...,addr=...,
    // master_clock_rate=125000000", then args. An empty member is left out.
    std::string device_args() const;

    // Reads a preference file of "key = value" lines, where key is a member name above
    // ("freq = 50e6", "tx_enable = true"). '#' starts a comment. Members the file does not
    // mention keep their current values. Returns false if the file cannot be opened.
    // Throws on an unknown key or a value that does not parse, so a typo is not ignored.
    bool read(const std::string& path);

    // The largest CIC ratio R in the FPGA: CIC_MAX_INTERP = 128 in the DUC (the DDC's
    // CIC_MAX_DECIM is 255), in UHD 4.9's rfnoc_block_duc.v.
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
    // trig_delay(): to the start of the trigger's dummy burst on TX ch 2, whose ATR edge then
    //   marks the 50% point of the RF's rising edge, so duc_delay(tx_decimation) + trig_offset.
    double rx_delay() const { return rx_offset + duc_delay(tx_decimation) + ddc_delay(rx_decimation); }
    double trig_delay() const { return duc_delay(tx_decimation) + trig_offset; }

    // Checks that rx_decimation and tx_decimation are decimations the FPGA can build (see
    // rx_decimation above), that rx_decimation is a whole multiple of tx_decimation, and that
    // trig_delay() is not negative. Throws std::invalid_argument otherwise. main() calls it
    // before opening the device, transceiver::reconfigure() before stopping the threads.
    void validate() const;
};
