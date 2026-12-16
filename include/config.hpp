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

    // Decimation must be a power of 2. Changing it also changes the delays: each decimation
    // has its own rx_delay and trig_delay values, selected automatically by finalize_delays().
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
    std::array<double, 2> tx_gain = {13.0, 13.0};  // in dB

    // RX gain, one per channel, 0 to 75 dB on the N310. Specified in dB, in 0.5 dB steps.
    // In the preference file: "rx_gain = 20.0, 20.0".
    std::array<double, 2> rx_gain = {20.0, 20.0};  // in dB

    // RX delay by decimation (time from burst start to TX leakage in RX stream).
    // finalize_delays() selects the value for the current rx_decimation.
    double rx_delay_2   = 1.5e-6;
    double rx_delay_4   = 2.5e-6;
    double rx_delay_8   = 4.4e-6;
    double rx_delay_16  = 7.2e-6;
    double rx_delay_32  = 12.8e-6;
    double rx_delay_64  = 23.0e-6;
    double rx_delay_128 = 46.0e-6;

    // GPIO trigger delay by decimation. finalize_delays() selects the value for
    // the current rx_decimation and stores it in trig_delay.
    double trig_delay_2   = 0.2e-6;
    double trig_delay_4   = 0.5e-6;
    double trig_delay_8   = 1.3e-6;
    double trig_delay_16  = 2.5e-6;
    double trig_delay_32  = 5.7e-6;
    double trig_delay_64  = 10.5e-6;
    double trig_delay_128 = 21.0e-6;

    // Active RX and trigger delays, set by finalize_delays() based on the decimation.
    // These are computed from the rx_delay_* and trig_delay_* values above.
    double rx_delay   = 23e-6;
    double trig_delay = 10.5e-6;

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

    // Validates that rx_decimation and tx_decimation are powers of 2, and sets rx_delay
    // and trig_delay based on the current rx_decimation. Throws std::invalid_argument if
    // the decimations are not powers of 2.
    void finalize_delays();
};
