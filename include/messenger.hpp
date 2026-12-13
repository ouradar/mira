#pragma once

#include <uhd/stream.hpp>
#include <atomic>

// TX errors are not returned by send(). The device reports them asynchronously, so a
// separate loop reads them with recv_async_msg(). Each channel reports separately.
void messenger(uhd::tx_streamer::sptr tx_stream, std::atomic<bool>& want_active);
