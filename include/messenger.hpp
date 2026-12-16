#pragma once

#include <uhd/stream.hpp>
#include <atomic>

// TX errors are not returned by send(). The device reports them asynchronously, so a
// separate loop reads them with recv_async_msg(). Each channel reports separately.
// Events carry the streamer's channel index (0, 1, ...), not the device channel, so
// first_channel is added to it in the logs: 2 for a streamer on device channel 2.
// Each streamer has its own async queue, so each needs its own messenger.
void messenger(uhd::tx_streamer::sptr tx_stream, std::atomic<bool>& want_active, size_t first_channel = 0);
