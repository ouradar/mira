#pragma once

#include <uhd/stream.hpp>
#include <atomic>
#include <cstdint>
#include <vector>

// TX errors are not returned by send(). The device reports them asynchronously, so a
// separate loop reads them with recv_async_msg(). Each channel reports separately.
// Events carry the streamer's channel index (0, 1, ...), not the device channel, so the logs
// name device_channels[index] (the streamer's stream_args.channels; empty: the index itself).
// Each streamer has its own async queue, so each needs its own messenger.
//
// The events can be lost before they reach the host. The FPGA radio queues each channel's
// events in a 32-entry FIFO (radio_tx_core.v) and sends them to the host one at a time as
// control-port writes, each waiting for the host's response packet (UHD's
// ctrlport_endpoint answers every async message). A radio's channels share that path, so
// it delivers ~8000 events/s at most from a Mac over 10 GbE (one round trip, ~120 us,
// each), a bit fewer at rx_decimation 256. A channel sends one EOB ACK per pulse: with TX
// on ch 0 and 1, both on radio 0, the FIFOs fill above ~4000 pulses/s and the FPGA silently
// drops new events (ACKs, and underflows or late packets just the same). The RF is not
// affected. Channels 2 and 3 (radio 1) have a path of their own, which is why trxd
// transmits on ch 0 and 2 (transceiver::tx_channels): ~8000 pulses/s each.
//
// Returns the fewest burst ACKs received on any channel, for the caller to compare with
// the bursts sent. If ack_counts is given, it also publishes each channel's running ACK
// count there as it goes (ack_counts[i] for streamer channel i), for another thread to read.
size_t messenger(uhd::tx_streamer::sptr tx_stream, std::atomic<bool>& want_active,
                 const std::vector<size_t>& device_channels = {}, std::atomic<uint64_t>* ack_counts = nullptr);
