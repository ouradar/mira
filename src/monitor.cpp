// monitor(): the health worker (normal priority): sensors, TX progress, and the capture
// file, write_capture(). Disk writes and sensor reads belong here, not in the real-time
// workers.

#include "transceiver.hpp"
#include "common.hpp"
#include <uhd/rfnoc/radio_control.hpp>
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
    for (size_t ch = 0; ch < num_channels; ch++) {
        const size_t tx = tx_channels[ch];
        const size_t rx = rx_channels[ch];
        if (has(usrp->get_tx_sensor_names(tx), "lo_locked")) {
            locks.push_back({str(boost::format("TX ch %u lo_locked") % tx),
                             [this, tx] { return usrp->get_tx_sensor("lo_locked", tx); }});
        }
        if (has(usrp->get_rx_sensor_names(rx), "lo_locked")) {
            locks.push_back({str(boost::format("RX ch %u lo_locked") % rx),
                             [this, rx] { return usrp->get_rx_sensor("lo_locked", rx); }});
        }
    }
    if (cfg.verbose) {
        std::cout << boost::format("[%s] Monitoring health every %.1f s") % NOW() % cfg.sensor_interval << std::endl;
    }

    // Gains for the capture header, as UHD rounded them
    std::vector<double> tx_gain(num_channels, NAN), rx_gain(num_channels, NAN);
    try {
        for (size_t ch = 0; ch < num_channels; ch++) {
            tx_gain[ch] = usrp->get_tx_gain(tx_channels[ch]);
            rx_gain[ch] = usrp->get_rx_gain(rx_channels[ch]);
        }
    } catch (const std::exception& e) {
        std::cerr << boost::format("[%s] WARNING: gain read failed, the capture header will have NaN: %s") % NOW() %
                         e.what()
                  << std::endl;
    }

    const auto interval = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<double>(cfg.sensor_interval));
    auto next              = std::chrono::steady_clock::now();
    bool capture_due       = true;
    size_t probes          = 0;
    size_t warnings        = 0;
    size_t captures        = 0;
    int64_t last_tick      = 0;  // RX progress at the previous interval
    uint64_t last_pulses   = 0;  // TX progress at the previous interval
    uint32_t last_overlaps = 0;  // the shaper's overlap counts at the previous interval
    std::array<uint64_t, num_channels> last_acks{};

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

        // RX progress: recv() only times out when the samples stop (a pulled cable, say), which
        // is not an error to UHD. TX waits for RX, so the radar is then silent. 0: not started yet.
        const int64_t tick = rx_tick.load(std::memory_order_relaxed);
        if (tick > 0 && tick == last_tick) {
            warnings++;
            std::cerr << boost::format("[%s] WARNING: no new RX samples since the last check, TX is waiting for them") %
                             NOW()
                      << std::endl;
        }
        last_tick = tick;

        // The two lines below print with verbose, or whenever they carry a warning
        static_assert(std::tuple_size<decltype(cfg.rx_dbfs_to_dbm)>::value == num_channels,
                      "config::rx_dbfs_to_dbm needs one value per channel");
        std::vector<double> dbfs;
        uint64_t pulse = 0;
        if (tx_power_dbfs(dbfs, pulse)) {
            const double dbm[2] = {dbfs[0] + cfg.rx_dbfs_to_dbm[0], dbfs[1] + cfg.rx_dbfs_to_dbm[1]};
            const bool too_high = dbm[0] > -16 || dbm[1] > -16;
            warnings += too_high;
            if (cfg.verbose || too_high) {
                (too_high ? std::cerr : std::cout)
                    << boost::format("[%s] RX power: %.1f dBm (%.1f dBFS), %.1f dBm (%.1f dBFS)%s") % NOW() % dbm[0] %
                           dbfs[0] % dbm[1] % dbfs[1] % (too_high ? " (WARNING: max -15 dBm!)" : "")
                    << std::endl;
            }
        }

        // TX progress: pulses queued and burst ACKs per channel since the last interval. The
        // ACKs trail the pulses by the lead (~50 ms), so the increments match only on
        // average. A channel whose ACKs stop while pulses still go out is marked: the device
        // stopped reporting its TX events (underflows and late bursts with them).
        if (cfg.tx_enable) {
            const uint64_t pulses = tx_pulse_count.load(std::memory_order_relaxed);
            std::string line      = str(boost::format("TX pulses %u (+%u), ACKs") % pulses % (pulses - last_pulses));
            std::string stalled;
            for (size_t ch = 0; ch < tx_ack_count.size(); ch++) {
                const uint64_t acks = tx_ack_count[ch].load(std::memory_order_relaxed);
                line += str(boost::format(" ch %u %u (+%u)") % tx_channels[ch] % acks % (acks - last_acks[ch]));
                if (last_pulses > 0 && acks == last_acks[ch] && pulses > last_pulses) {
                    stalled += str(boost::format(" %u") % tx_channels[ch]);
                }
                last_acks[ch] = acks;
            }
            last_pulses = pulses;
            warnings += !stalled.empty();
            if (cfg.verbose || !stalled.empty()) {
                (stalled.empty() ? std::cout : std::cerr)
                    << boost::format("[%s] %s%s") % NOW() % line %
                           (stalled.empty() ? "" : " (WARNING: no new ACKs on ch" + stalled + ")")
                    << std::endl;
            }
        }
    }

    std::cout << boost::format("[%s] Sensors probed %u times, %u captures saved, %u warnings") % NOW() % probes %
                     captures % warnings
              << std::endl;
}

#pragma endregion

#pragma region CAPTURE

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
