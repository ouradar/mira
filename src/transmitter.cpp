// transmitter(): the real-time TX worker, one timed burst per pulse, paced by the RX stream.
// No file I/O or sensor reads here (see CLAUDE.md).

#include "transceiver.hpp"
#include "common.hpp"
#include "messenger.hpp"
#include <uhd/utils/thread.hpp>
#include <boost/format.hpp>
#include <algorithm>
#include <chrono>
#include <complex>
#include <cstdint>
#include <iostream>

#pragma region TX

// Sends one timed burst per pulse. Between bursts the radio outputs zeros on its own,
// so the gaps are not underflows.
void transceiver::transmitter() const {
    // One PRT of pulse k, in TX samples (not to scale). The boxes are the burst, the only
    // samples sent; in the idle gap nothing is sent and the radio outputs zeros on its own.
    //
    //   t_burst   t0 + k * tx_period                                         t0 + (k + 1) * tx_period
    //   v         v                                                          v
    //   +---------+-----------------+-----------+                  +---------+-------------
    //   |   pad   |    waveform     |   tail    |      idle        |   pad   |    waveform
    //   |  zeros  |                 | 32 zeros  | radio outputs 0  |  zeros  |
    //   +---------+-----------------+-----------+                  +---------+-------------
    //   |<- pad ->|<---- width ---->|<-- tail ->|
    //   |<--------------- burst --------------->|
    //             |<----------------------- tx_period ---------------------->|
    //   ^         ^
    //   |         +-- the waveform starts: its RF 50% point comes trig_delay() later
    //   +-- the burst starts: tx_running rises and the trigger windows count from here
    //
    // The pulse times (t0 + k * tx_period) are where the waveform starts: the RF and the RX
    // range zero are counted from there. pad (tx_pad_samps(), usually 0) moves only the
    // burst start, t_burst, and with it the ATR edge the trigger windows count from, for
    // windows that open more than trig_delay() before the RF. The tail flushes the DUC.

    const size_t tx_period = tx_prt_samps();
    const size_t rx_period = rx_prt_samps();
    const size_t pad       = tx_pad_samps();
    const size_t width     = tx_pulse_samps();

    if (cfg.verbose > 1) {
        std::cout << boost::format("[%s] Creating the TX streamer...") % NOW() << std::endl;
    }

    uhd::set_thread_priority_safe(1.0F, true);

    uhd::stream_args_t tx_stream_args("fc32", "sc16");
    tx_stream_args.channels          = {tx_channels.begin(), tx_channels.end()};
    tx_stream_args.args              = uhd::device_addr_t(cfg.device_args());
    uhd::tx_streamer::sptr tx_stream = usrp->get_tx_stream(tx_stream_args);
    if (tx_stream->get_num_channels() != num_channels) {
        throw std::runtime_error("TX streamer channel count does not match transceiver::num_channels");
    }
    const double rate = tx_rate();

    if (cfg.verbose > 1) {
        std::cout
            << boost::format(
                   "[%s] TX rate %f Msps, PRT %u samples (%.4f kHz), pulsewidth %u samples (%.4f us) on %u channels") %
                   NOW() % (rate * 1e-6) % tx_period % (rate / tx_period * 1e-3) % width % (width / rate * 1e6) %
                   num_channels
            << std::endl;
    }

    // setup() has checked that the burst fits in the PRT
    const size_t burst = pad + width + tx_tail_samps;
    std::vector<std::complex<float>> pulse(burst, {0.0F, 0.0F});

    if (pad > 0 && cfg.verbose) {
        std::cout << boost::format("[%s] TX bursts start %u samples (%.3f us) before the waveform, for the trigger") %
                         NOW() % pad % (double(pad) / rate * 1e6)
                  << std::endl;
    }

    std::complex<float>* const waveform = pulse.data() + pad;
    if (cfg.waveform == "rect") {
        std::fill(waveform, waveform + width, std::complex<float>(1.0F, 0.0F));
    } else if (cfg.waveform == "lfm") {
        // Linear chirp from -omega to +omega rad/sample
        const double omega = 2 * M_PI * 0.1e6 / tx_rate();
        for (size_t i = 0; i < width; i++) {
            const double phase = (-omega + omega * double(i) / width) * double(i);
            waveform[i]        = std::complex<float>(std::cos(phase), std::sin(phase));
        }
    } else {
        throw std::runtime_error(str(boost::format("Unknown waveform: %s") % cfg.waveform));
    }

    std::atomic<bool> message_active(true);
    size_t pulse_acks = 0;  // the fewest ACKs on any TX channel, set when the thread ends
    tx_pulse_count.store(0, std::memory_order_relaxed);
    for (auto& acks : tx_ack_count) {
        acks.store(0, std::memory_order_relaxed);
    }
    std::thread pulse_message_thread([&]() {
        // A thread of its own, so run_worker() does not catch its exceptions
        try {
            pulse_acks =
                messenger(tx_stream, message_active, {tx_channels.begin(), tx_channels.end()}, &tx_ack_count[0]);
        } catch (const std::exception& e) {
            fail("pulse_messenger", e.what());
        }
    });
    // Ends and joins the messenger however this function is left: if send() throws, destroying a
    // thread that is still joinable would end the process.
    struct messenger_guard {
        std::atomic<bool>& active;
        std::thread& thread;
        void finish() {
            active = false;
            if (thread.joinable()) {
                thread.join();
            }
        }
        ~messenger_guard() { finish(); }
    } guard{message_active, pulse_message_thread};
    uhd::set_thread_name(&pulse_message_thread, "pulse_messenger");

    // send() returns once the samples are buffered, not sent. Stay about max_lead ahead of
    // the device, or a stop would wait for every pulse queued far into the future. The lead
    // is counted in pulses: pulse k is queued once the RX stream has reached pulse k - lead
    // (see wait_for_pulse below). The first lead pulses are queued right away, before t0.
    const auto max_lead = std::chrono::milliseconds(50);
    const int64_t lead =
        std::max<int64_t>(1, std::llround(std::chrono::duration<double>(max_lead).count() * rate / double(tx_period)));
    const int64_t tx_period_i64 = int64_t(tx_period);
    const int64_t rx_period_i64 = int64_t(rx_period);
    if (cfg.verbose > 1) {
        std::cout << boost::format("[%s] TX queues %d pulses ahead of the RX stream") % NOW() % lead << std::endl;
    }

    // Pulses that could not be sent within 1 s; only the first max_timeout_logs are logged
    const uint64_t max_timeout_logs = 20;
    uint64_t pulse_timeouts         = 0;

    // Sends one burst of samps samples from data (the same samples on every channel of
    // stream) at time t. Returns false if it timed out.
    //
    // The device buffers ~256 KiB of TX samples per channel (~64k sc16 samples, a bit less
    // with small bursts because of the packet headers). Only the burst samples take space,
    // not the idle gaps, so it holds e.g. 331 bursts at decimation 64 but only 50 at
    // decimation 8 (1282 samples each, 31 ms at 1600 Hz), fewer than lead. When it is
    // full, send() blocks until the radio plays a burst and frees space, which can be
    // no sooner than t0 (0.2 s after start()) while the first pulses are queued. So the
    // device paces this thread, and a timeout here is not a reason to give up on the pulse.
    //
    // send() splits a burst into packets of up to get_max_num_samps() (2000) samples and
    // may return after some of them. The rest goes out as a continuation of the same
    // burst (no time spec, no start of burst), or the burst would have no end.
    const auto send_burst = [](const uhd::tx_streamer::sptr& stream, const std::complex<float>* data, size_t samps,
                               const uhd::time_spec_t& t, size_t& sent) {
        const size_t nchan = stream->get_num_channels();
        uhd::tx_metadata_t md;
        md.end_of_burst = true;
        md.time_spec    = t;
        sent            = 0;
        int attempts    = 0;
        while (sent < samps && attempts++ < 10) {
            md.start_of_burst = (sent == 0);
            md.has_time_spec  = (sent == 0);
            const std::vector<const void*> rest(nchan, data + sent);
            sent += stream->send(rest, samps - sent, md, 0.1);
        }
        if (sent == samps) {
            return true;
        }
        // A burst started but not ended would hold the stream: end it with an empty packet
        if (sent > 0) {
            uhd::tx_metadata_t md_end;
            md_end.end_of_burst = true;
            stream->send(std::vector<const void*>(nchan, data), 0, md_end, 0.1);
        }
        return false;
    };

    // Waits until the RX stream reaches the start of pulse j, that is until the device clock
    // has passed t_rx + j * rx_period / rx_rate(). Returns false if the workers are stopping.
    //
    // This is how this thread keeps pace with the device without any host-device clock
    // mapping. recv() only returns samples the device has produced, so rx_tick advances
    // exactly with the device clock. The host clock only times each short sleep, sized from the
    // samples still missing, and every wake-up checks rx_tick again, so host errors (drift, a
    // late wake-up) never add up. A pulse at or below rx_tick returns at once: before t0 rx_tick
    // is 0, so every j up to 0 passes, which lets the thread queue its first lead pulses.
    //
    // rx_tick counts RX samples, so this uses the RX rate, not rate (the TX rate) above.
    const double rx_rate_hz   = rx_rate();
    const auto wait_for_pulse = [this, rx_rate_hz, rx_period_i64](int64_t j) {
        const int64_t tick = j * rx_period_i64;
        while (want_active) {
            const int64_t now = rx_tick.load(std::memory_order_relaxed);
            if (now >= tick) {
                return true;
            }
            // At least 100 us, so a wait that is nearly done does not spin
            const double secs = std::max(double(tick - now) / rx_rate_hz, 100e-6);
            std::this_thread::sleep_for(std::chrono::duration<double>(secs));
        }
        return false;
    };

    uint64_t k = 0;
    while (want_active) {
        if (!wait_for_pulse(int64_t(k) - lead)) {
            break;
        }
        // The waveform of pulse k starts at t0 + k * tx_period; the burst pad samples earlier
        const uhd::time_spec_t t_burst =
            t0 + uhd::time_spec_t::from_ticks(int64_t(k) * tx_period_i64 - int64_t(pad), rate);

        size_t sent = 0;
        if (cfg.tx_enable && !send_burst(tx_stream, pulse.data(), burst, t_burst, sent) &&
            pulse_timeouts++ < max_timeout_logs) {
            std::cerr << boost::format("[%s] TX send timed out on pulse %u (%u of %u samples)") % NOW() % k % sent %
                             burst
                      << std::endl;
        }
        k++;
        tx_pulse_count.store(k, std::memory_order_relaxed);  // for monitor() only, no ordering needed
    }

    // Pulses already queued still go out. Wait past the last one so its ACKs are counted.
    std::this_thread::sleep_for(max_lead + std::chrono::milliseconds(100));
    guard.finish();

    if (cfg.verbose) {
        std::cout << boost::format("[%s] TX sent %u pulses, %u send timeouts") % NOW() % (cfg.tx_enable ? k : 0) %
                         pulse_timeouts
                  << std::endl;
    }
    // About lead ACKs short at stop is normal: the last bursts may still be queued when the
    // messengers stop. More than that means TX events went missing. One known cause is too
    // many events per second for one radio (see messenger.hpp); another is ACKs that stop
    // for good partway through a run (monitor() logs when). Either way the underflow and
    // late counts above may be short too.
    const size_t sent = cfg.tx_enable ? k : 0;
    if (pulse_acks + size_t(lead) < sent) {
        std::cerr << boost::format(
                         "[%s] TX ch %u/%u: %u of %u burst ACKs missing, so underflow and late counts may be "
                         "incomplete (see the TX pulses lines for when the ACKs stopped)") %
                         NOW() % tx_channels[0] % tx_channels[1] % (sent - pulse_acks) % sent
                  << std::endl;
    }
}

#pragma endregion
