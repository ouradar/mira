#include "messenger.hpp"
#include "common.hpp"
#include <uhd/types/metadata.hpp>
#include <boost/format.hpp>
#include <algorithm>
#include <iostream>
#include <string>
#include <vector>

size_t messenger(uhd::tx_streamer::sptr tx_stream, std::atomic<bool>& want_active,
                 const std::vector<size_t>& device_channels, std::atomic<uint64_t>* ack_counts) {
    // Counted per channel (amd.channel is the streamer channel index), so a channel
    // that is not transmitting shows up as missing ACKs.
    const size_t num_channels = tx_stream->get_num_channels();
    std::vector<size_t> ack_count(num_channels, 0);
    std::vector<size_t> underflow_count(num_channels, 0);
    std::vector<size_t> seq_error_count(num_channels, 0);
    std::vector<size_t> late_count(num_channels, 0);
    size_t other_count = 0;
    // The device channel of streamer channel i, for the logs
    const auto device = [&](size_t i) { return i < device_channels.size() ? device_channels[i] : i; };

    uhd::async_metadata_t amd;
    while (want_active) {
        if (!tx_stream->recv_async_msg(amd, 0.1)) {
            continue;  // timed out, nothing to report
        }
        if (amd.channel >= num_channels) {
            other_count++;
            continue;
        }
        const size_t ch = amd.channel;
        switch (amd.event_code) {
            case uhd::async_metadata_t::EVENT_CODE_BURST_ACK:
                // a burst (one pulse) finished on this channel
                ack_count[ch]++;
                if (ack_counts) {
                    ack_counts[ch].store(ack_count[ch], std::memory_order_relaxed);
                }
                break;
            case uhd::async_metadata_t::EVENT_CODE_UNDERFLOW:
            case uhd::async_metadata_t::EVENT_CODE_UNDERFLOW_IN_PACKET:
                // ran out of samples in the middle of a burst
                underflow_count[ch]++;
                break;
            case uhd::async_metadata_t::EVENT_CODE_SEQ_ERROR:
            case uhd::async_metadata_t::EVENT_CODE_SEQ_ERROR_IN_BURST:
                // a packet was lost between host and device. These events usually carry no
                // time spec, so the device time is printed only when there is one; NOW() is
                // when the host received the event.
                seq_error_count[ch]++;
                if (seq_error_count[ch] <= 5) {
                    const std::string when =
                        amd.has_time_spec ? str(boost::format(" at device time %.6f s") % amd.time_spec.get_real_secs())
                                          : std::string();
                    std::cerr << boost::format("[%s] TX sequence error on ch %u (%s)%s") % NOW() % device(amd.channel) %
                                     (amd.event_code == uhd::async_metadata_t::EVENT_CODE_SEQ_ERROR_IN_BURST
                                          ? "in burst"
                                          : "between bursts") %
                                     when
                              << std::endl;
                }
                break;
            case uhd::async_metadata_t::EVENT_CODE_TIME_ERROR:
                // a burst arrived after its time_spec had passed
                late_count[ch]++;
                if (late_count[ch] <= 5) {
                    std::cerr << boost::format("[%s] TX late on ch %u at device time %.6f s") % NOW() %
                                     device(amd.channel) % amd.time_spec.get_real_secs()
                              << std::endl;
                }
                break;
            default:
                other_count++;
                break;
        }
    }

    for (size_t ch = 0; ch < num_channels; ch++) {
        // Report the count of each type of event for each channel
        std::cout << boost::format("[%s] TX ch %u: burst ACKs = %u, underflow = %u, seq_error = %u, late = %u") %
                         NOW() % device(ch) % ack_count[ch] % underflow_count[ch] % seq_error_count[ch] % late_count[ch]
                  << std::endl;
    }
    if (other_count) {
        std::cout << boost::format("[%s] TX other events = %u") % NOW() % other_count << std::endl;
    }
    return *std::min_element(ack_count.begin(), ack_count.end());
}
