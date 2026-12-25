// receiver(): the real-time RX worker, which fills the pulse ring, and the ring's readers
// (tx_power_dbfs(), copy_latest_pulses()), kept next to their writer for the seqlock.
// No file I/O or sensor reads in receiver() (see CLAUDE.md).

#include "transceiver.hpp"
#include "common.hpp"
#include <uhd/utils/thread.hpp>
#include <boost/format.hpp>
#include <algorithm>
#include <chrono>
#include <complex>
#include <cstdint>
#include <iostream>

#pragma region RX

void transceiver::receiver() const {
    // One PRT of pulse
    const size_t rx_period = rx_prt_samps();

    if (cfg.verbose > 1) {
        std::cout << boost::format("[%s] Creating the RX streamer...") % NOW() << std::endl;
    }

    uhd::set_thread_priority_safe(1.0F, true);

    uhd::stream_args_t rx_stream_args("fc32", "sc16");
    // One device channel per pair, in pair order: recv() fills buffs[i] from rx_channels[i]
    rx_stream_args.channels          = {rx_channels.begin(), rx_channels.end()};
    rx_stream_args.args              = uhd::device_addr_t(cfg.device_args());
    uhd::rx_streamer::sptr rx_stream = usrp->get_rx_stream(rx_stream_args);
    if (rx_stream->get_num_channels() != num_channels) {
        throw std::runtime_error("RX streamer channel count does not match transceiver::num_channels");
    }
    const size_t spb  = rx_stream->get_max_num_samps();
    const double rate = rx_rate();

    if (cfg.verbose) {
        std::cout << boost::format("[%s] RX rate %f Msps, PRT %u samples, %u channels, %u spb") % NOW() %
                         (1.0e-6 * rate) % rx_period % num_channels % spb
                  << std::endl;
    }

    // A pulse's leakage shows up in the RX stream rx_delay() after its burst starts (DUC
    // delay, analog path, DDC delay). Counting gates from t_rx = t0 + rx_delay(), in whole
    // samples, makes gate 0 range zero.
    const int64_t delay_samps   = rx_delay_samps();
    const uhd::time_spec_t t_rx = t0 + uhd::time_spec_t::from_ticks(int64_t(delay_samps), rate);

    // recv() takes one pointer per channel: the channel rows of the current ring slot
    std::vector<void*> buffs(num_channels);

    // The exact rx_delay() too: gate 0 is it rounded to whole samples, so the leakage's 50%
    // point sits at gate rx_delay - delay_samps, within half a sample
    if (cfg.verbose) {
        std::cout << boost::format(
                         "[%s] RX range zero is %u samples (%.3f us) after each waveform start (exact %.4f)") %
                         NOW() % delay_samps % (delay_samps / rate * 1e6) % (cfg.rx_delay() * rate)
                  << std::endl;
    }
    // Starting at t_rx, the sample count since t_rx gives the pulse and the range gate
    uhd::stream_cmd_t cmd(uhd::stream_cmd_t::STREAM_MODE_START_CONTINUOUS);
    cmd.time_spec  = t_rx;
    cmd.stream_now = false;
    rx_stream->issue_stream_cmd(cmd);

    uhd::rx_metadata_t md;
    size_t offset         = 0;
    size_t dropped_count  = 0;
    size_t timeout_count  = 0;
    size_t overflow_count = 0;
    bool complete         = true;  // false if the current pulse is missing samples

    // Printing can block a real-time thread: only the first max_event_logs of each kind
    const size_t max_event_logs = 20;
    int64_t next_tick           = 0;  // tick since t_rx expected for the next sample
    int64_t gap_samps           = 0;  // samples lost in all the gaps
    size_t gap_count            = 0;

    // The first samples arrive at t_rx, so the first recv() must wait at least that long
    double timeout = (t_rx - usrp->get_time_now()).get_real_secs() + 0.1;

    uint64_t k = 0;
    while (want_active) {
        std::complex<float>* const pulse = rx_slot(k);
        for (size_t c = 0; c < num_channels; c++) {
            buffs[c] = &pulse[c * rx_period + offset];
        }
        const size_t num_samps = std::min<size_t>(spb, rx_period - offset);

        size_t n = 0;
        try {
            n = rx_stream->recv(buffs, num_samps, md, timeout);
        } catch (const std::exception& e) {
            // The stream is gone. Stop every worker: TX paces itself on this one and would wait
            // forever. Leave the loop normally, to stop the stream and print the counts below.
            fail("receiver", e.what());
            break;
        }
        timeout = 0.1;

        switch (md.error_code) {
            case uhd::rx_metadata_t::ERROR_CODE_NONE:
                break;
            case uhd::rx_metadata_t::ERROR_CODE_TIMEOUT:
                timeout_count++;
                continue;
            case uhd::rx_metadata_t::ERROR_CODE_OVERFLOW:
                // Samples were lost. The next packet's time stamp is used to realign, and
                // the gap check below reports how many were lost.
                overflow_count++;
                complete = false;
                if (overflow_count <= max_event_logs) {
                    std::cerr << boost::format("[%s] RX overflow #%u after %u complete pulses") % NOW() %
                                     overflow_count % k
                              << std::endl;
                }
                continue;
            default:
                std::cerr << "[" << NOW() << "] Receiver error: " << md.strerror() << std::endl;
                std::cerr << "[" << NOW() << "] Unexpected error on recv, continuing..." << std::endl;
                complete = false;
                continue;
        }
        if (n == 0) {
            continue;
        }

        // The time stamp tells where these samples belong: tick % rx_period is the range gate
        if (md.has_time_spec) {
            const int64_t tick = (md.time_spec - t_rx).to_ticks(rate);
            const size_t pos   = size_t(tick % rx_period);

            if (tick != next_tick) {
                gap_count++;
                gap_samps += tick - next_tick;
                if (gap_count <= max_event_logs) {
                    std::cerr << boost::format(
                                     "[%s] RX gap #%u: %d samples (%.3f ms) lost, resumed at device time %.6f s") %
                                     NOW() % gap_count % (tick - next_tick) % ((tick - next_tick) / rate * 1e3) %
                                     md.time_spec.get_real_secs()
                              << std::endl;
                }
            }
            next_tick = tick + int64_t(n);
            // The device clock for transmitter(). relaxed: a counter, it does not publish other data.
            rx_tick.store(next_tick, std::memory_order_relaxed);
            if (pos != offset) {
                // Out of step (after an overflow): drop this pulse and resume at the
                // right position, so the next pulse starts cleanly at range zero.
                complete = false;
                offset   = (pos + n) % rx_period;
                if (pos + n > size_t(rx_period)) {
                    dropped_count++;
                }
                if (offset == 0) {
                    dropped_count++;
                    complete = true;
                }
                continue;
            }
        } else {
            next_tick += int64_t(n);
            rx_tick.store(next_tick, std::memory_order_relaxed);
        }

        offset += n;
        if (offset < size_t(rx_period)) {
            continue;
        }

        offset = 0;
        if (!complete) {
            dropped_count++;
            complete = true;
            continue;
        }
        k++;
        // Publish pulse k - 1. release: a reader that sees the count also sees its samples.
        rx_pulse_count.store(k, std::memory_order_release);
    }
    rx_stream->issue_stream_cmd(uhd::stream_cmd_t::STREAM_MODE_STOP_CONTINUOUS);

    std::cout << boost::format("[%s] RX received %u pulses") % NOW() % k << std::endl;
    std::cout << boost::format("[%s] RX dropped_count = %u") % NOW() % dropped_count << std::endl;
    std::cout << boost::format("[%s] RX timeout_count = %u") % NOW() % timeout_count << std::endl;
    std::cout << boost::format("[%s] RX overflow_count = %u") % NOW() % overflow_count << std::endl;
    std::cout << boost::format("[%s] RX gaps = %u, %d samples (%.3f ms) lost") % NOW() % gap_count % gap_samps %
                     (gap_samps / rate * 1e3)
              << std::endl;
}

#pragma endregion

#pragma region RX RING

// TX power of the latest pulse, in dBFS per channel. On ARRC radars, a switch driven by
// the trigger feeds RX from a coupler at the amplifier output during the pulse, so gates
// 0 to rx_pulse_samps() - 1 hold the TX pulse. cfg.rx_dbfs_to_dbm converts to dBm.
bool transceiver::tx_power_dbfs(std::vector<double>& dbfs, uint64_t& pulse) const {
    const size_t rx_period = rx_prt_samps();
    const size_t width     = std::min(rx_pulse_samps(), rx_period);

    for (int k = 0; k < 3; k++) {
        // acquire: pairs with the release in receiver()
        const uint64_t n = rx_pulse_count.load(std::memory_order_acquire);
        if (n == 0) {
            return false;
        }
        const std::complex<float>* slot = rx_slot(n - 1);

        dbfs.assign(num_channels, 0.0);
        for (size_t c = 0; c < num_channels; c++) {
            const std::complex<float>* row = slot + c * rx_period;
            const size_t trim              = width / 10;
            double sum                     = 0.0;
            for (size_t i = trim; i < width - trim; i++) {
                sum += std::norm(row[i]);  // |x|^2
            }
            dbfs[c] = 10.0 * std::log10(sum / double(width - 2 * trim));
        }

        // Keep the sample reads above from moving below the second count read
        std::atomic_thread_fence(std::memory_order_acquire);
        if (rx_pulse_count.load(std::memory_order_relaxed) < n - 1 + capacity) {
            pulse = n - 1;
            return true;
        }
    }
    return false;
}

// Copies the latest count pulses, oldest first, into out (the ring's layout); first is
// the number of the oldest. Same seqlock check as tx_power_dbfs(): the oldest slot is
// reused when the count reaches first + capacity, which leaves capacity - count PRTs for the
// copy. Returns false if fewer than count pulses have arrived, or if every try was
// overwritten.
bool transceiver::copy_latest_pulses(size_t count, std::vector<std::complex<float>>& out, uint64_t& first) const {
    static_assert(num_pulses < capacity, "the ring must hold more than one capture");
    if (count >= capacity) {
        throw std::invalid_argument("copy_latest_pulses: count must be less than capacity");
    }
    const size_t pulse_size = num_channels * rx_prt_samps();
    out.resize(count * pulse_size);

    for (int k = 0; k < 3; k++) {
        // acquire: pairs with the release in receiver()
        const uint64_t n = rx_pulse_count.load(std::memory_order_acquire);
        if (n < count) {
            return false;
        }
        first = n - count;
        // Slot by slot: the pulses can wrap around the end of the ring
        for (size_t i = 0; i < count; i++) {
            const std::complex<float>* slot = rx_slot(first + i);
            std::copy(slot, slot + pulse_size, out.begin() + i * pulse_size);
        }

        // Keep the sample reads above from moving below the second count read
        std::atomic_thread_fence(std::memory_order_acquire);
        if (rx_pulse_count.load(std::memory_order_relaxed) < first + capacity) {
            return true;
        }
    }
    return false;
}

#pragma endregion
