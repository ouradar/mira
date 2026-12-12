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
    int verbose      = 0;
    std::string args = "type:n3xx,addr=192.168.10.2,master_clock_rate=125e6";

    // Changing the decimation also changes tx_delay and rx_delay: measure them again.
    int rx_decimation = 64;
    int tx_decimation = 64;

    double freq        = 50.0e6;   // RF frequency in Hz, snapped by tune_freq()
    double prf         = 1600.0;   // pulse repetition frequency in Hz
    double pulse_width = 80.0e-6;  // transmit pulse width in seconds

    // Send the TX bursts. false runs RX (and the trigger) only
    bool tx_enable = true;

    // TX gain, one per channel, 0 - 65 dB on the N310. Specified in dB, in 0.5 dB steps.
    // Each channel has its own attenuator in the AD9371 and its own amp stage, so the two
    // can differ (only the LO is shared). In the preference file: "tx_gain = 13.0, 13.0".
    // Frequency (GHz) | Maximum Output Power (dBm) when all amplifiers are enabled
    // 0.01 – 0.5      | 16
    // 0. 5 – 1        | 18
    // 1 – 4           | 18
    // 4 – 6           | 12
    bool tx_amp                   = true;  // keep the TX amplifier stage in the path at every gain (see setup())
    std::array<double, 2> tx_gain = {13.0, 13.0};  // in dB

    // Transmit delay. The time from a burst starting at the radio to its
    // RF appearing at the TX/RX port, mostly the DUC filter delay.
    // NOTE: Measure again when changing the decimation.
    double tx_delay = 10.7e-6;

    // RX gain, one per channel, 0 to 75 dB on the N310. Specified in dB, in 0.5 dB steps.
    // In the preference file: "rx_gain = 20.0, 20.0".
    std::array<double, 2> rx_gain = {20.0, 20.0};  // in dB

    // RX delay. This is the time from the start of a burst to the appearance of the first
    // signal in the RX stream. It includes the DUC delay, the analog path, and the DDC delay.
    // NOTE: Measure again when changing the decimation.
    double rx_delay = 23e-6;

    // GPIO trigger timing. The trigger rises trig_lead before the RF and falls when the RF ends.
    double trig_lead = 0.2e-6;

    // Transmit waveform name
    std::string waveform = "lfm";

    // Health monitoring (see health_monitor()): how often to read the sensors (and to
    // save a capture to data/rx_samples.bin), and the motherboard temperature above
    // which to warn.
    double sensor_interval = 5.0;   // in seconds
    double temp_limit      = 70.0;  // in deg C

    // TX power calibration (see tx_power_dbfs()), one per channel: dBm at the amplifier
    // output of channel c = dBFS measured through its coupler + rx_dbfs_to_dbm[c]. Measure
    // them with a power meter; they change with rx_gain and the coupler. 0 until
    // calibrated. In the preference file: "rx_dbfs_to_dbm = 25.0, 24.5".
    std::array<double, 2> rx_dbfs_to_dbm = {0.0, 0.0};  // in dB

    // Reads a preference file of "key = value" lines, where key is a member name above
    // ("freq = 50e6", "tx_amp = true"). '#' starts a comment. Members the file does not
    // mention keep their current values. Returns false if the file cannot be opened.
    // Throws on an unknown key or a value that does not parse, so a typo is not ignored.
    bool read(const std::string& path);
};
