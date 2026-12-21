// The trigger: setup_trigger() programs the FPGA's trigger shaper (atr_shaper.v), and
// tx_pad_samps(), the zeros a burst starts with when a window opens before it.

#include "transceiver.hpp"
#include "common.hpp"
#include <uhd/rfnoc/radio_control.hpp>
#include <boost/format.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>

#pragma region TRIGGER

// The trigger. GPIO pins cannot be streamed, so the radio drives them one of three ways:
//   Timed commands: the pin is in manual mode (CTRL = 0) and the host writes its OUT
//     register with set_command_time(), two writes per pulse. It needs a real-time thread
//     a few ms ahead of the device, and every write goes through the radio's command FIFO
//     (~110 entries, shared with the RX stream command). A write that arrives after its
//     time still executes, at once: an edge at the wrong moment.
//   ATR (automatic transmit/receive): the FPGA sets the pin from the radio's TX/RX state.
//     It goes high when the radio starts a burst, but the RF only appears after the TX
//     path delay (~10.7 us at decimation 64, almost all of it the DUC filters, see
//     config::duc_delay()), so on ch 0 a plain ATR trigger always leads the RF, and that
//     cannot be adjusted. (The earlier trigger worked around it with ATR on dummy bursts on
//     TX ch 2, radio 1, played trig_delay() after each pulse.)
//   The trigger shaper, in our own FPGA build (UHD 4.11 + atr_shaper.v): on each rising edge
//     of TX ch 0's tx_running, the signal ATR follows (a burst starting at radio 0, before
//     the DUC), each of 4 windows counts master clock ticks (8 ns at 125 MHz) and is active
//     from DELAY to DELAY + WIDTH ticks. A pin map gives each front-panel pin a window, and
//     the pins whose bit is set in gpio_atr's fabric_ctrl register follow their window
//     instead of the ATR or OUT registers. Only the rising edge counts: tx_running falls 32
//     samples after the burst (the zero tail), later than the RF.
// This uses the shaper. A window with DELAY = 0 changes the pin on the same clock cycle as a
// plain ATR edge on ch 0, so DELAY = trig_delay() puts an edge at the 50% point of the RF's
// rising edge (the same trig_offset as the dummy-burst trigger had). The edges come from the
// TX data path, with the 50 ms TX lead: a burst that arrives late is dropped by the radio (a
// late packet), and its trigger with it. Without the shaper in the FPGA (a stock image, or
// the GPIO-fix-only one), readback 21 reads 0x0BADC0DE and trxd runs without a trigger.
void transceiver::setup_trigger() {
    // The shaper's registers sit in radio 0's register space (ch 0). multi_usrp hands out the
    // RFNoC radio block of a channel; regs() is its raw register interface, poke32() a write
    // and peek32() a read, each one control transaction over the CHDR link (not an MPM RPC).
    auto& regs = usrp->get_radio_control(0).regs();

    shaper                = false;
    const uint32_t status = regs.peek32(shaper_status);
    if ((status >> 16) != shaper_magic || ((status >> 8) & 0xFF) != shaper_version) {
        std::cerr << boost::format(
                         "[%s] WARNING: no trigger: the FPGA has no trigger shaper version %u (readback 21 = "
                         "0x%08x). Load the atrshaper image.") %
                         NOW() % shaper_version % status
                  << std::endl;
        return;
    }
    shaper = true;

    const double clock      = clock_rate();
    const double pad        = double(tx_pad_samps()) / tx_rate();
    const int64_t max_ticks = (int64_t(1) << 24) - 1;  // DELAY and WIDTH are 24-bit (134 ms at 125 MHz)
    const int64_t prt       = prt_ticks();

    std::array<uint32_t, config::num_trig_windows> window{}, width{};
    uint32_t pin_map = 0;  // 2 bits per pin: the window it follows
    uint32_t pins    = 0;  // every pin of a window
    uint32_t idle    = 0;  // the inverted windows' pins: high when inactive
    for (size_t k = 0; k < config::num_trig_windows; k++) {
        const char name     = char('A' + k);
        const uint32_t mask = uint32_t(cfg.trig_window_pins[k]);
        const bool on       = cfg.trig_window_on(k);
        const bool invert   = cfg.trig_window_invert[k] != 0;
        // The shaper counts from the burst start; the waveform starts pad later
        const int64_t delay_ticks = std::llround((pad + cfg.trig_delay() + cfg.trig_window_delay[k]) * clock);
        const int64_t width_ticks = trig_window_ticks(k);
        const double width_s      = double(width_ticks) / clock;
        if (on) {
            if (delay_ticks < 0 || delay_ticks > max_ticks || width_ticks < 1 || width_ticks > max_ticks) {
                throw std::runtime_error(
                    str(boost::format("trigger window %c (width %s): delay %d ticks and width %d ticks must be 0 to %d "
                                      "and 1 to %d") %
                        name % cfg.trig_window_text(k) % delay_ticks % width_ticks % max_ticks % max_ticks));
            }
            // The next burst's edge restarts the window: it must have closed by then
            if (delay_ticks + width_ticks > prt) {
                throw std::runtime_error(str(boost::format("trigger window %c (%.3f us + %.3f us after the RF, width "
                                                           "%s) does not end before the next pulse's burst") %
                                             name % (cfg.trig_window_delay[k] * 1e6) % (width_s * 1e6) %
                                             cfg.trig_window_text(k)));
            }
            window[k] = (1u << 31) | uint32_t(delay_ticks);
            width[k]  = uint32_t(width_ticks);
        }
        if (invert) {
            window[k] |= 1u << 30;
            idle |= mask;
        }
        for (uint32_t i = 0; i < 12; i++) {
            if (mask & (1u << i)) {
                pin_map |= uint32_t(k) << (2 * i);
            }
        }
        pins |= mask;
        if (mask && cfg.verbose) {
            if (on) {
                // A following window also shows the pulse and padding its width comes from
                const std::string from = cfg.trig_window_follow[k] ? str(boost::format(", pulse %.3f us %+.3f us") %
                                                                         (double(tx_pulse_samps()) / tx_rate() * 1e6) %
                                                                         (cfg.trig_window_width[k] * 1e6))
                                                                   : "";
                std::cout << boost::format("[%s] Trigger window %c on pins 0x%03x: %.3f us to %.3f us") % NOW() % name %
                                 mask % (cfg.trig_window_delay[k] * 1e6) % ((cfg.trig_window_delay[k] + width_s) * 1e6)
                          << std::endl;
            } else {
                std::cout << boost::format("[%s] Trigger window %c on pins 0x%03x: off (held %s)") % NOW() % name %
                                 mask % (invert ? "high" : "low")
                          << std::endl;
            }
        }
    }

    // The pins need a radio source, RF0 for radio 0: the source bank FP0 has one entry per pin.
    // MPM's set_gpio_src only ORs radio-source bits in: a pin that another program (or the
    // earlier dummy-burst trigger, RF2) left on another radio source cannot be moved.
    for (const auto& src_bank : usrp->get_gpio_src_banks()) {
        auto srcs = usrp->get_gpio_src(src_bank);
        for (size_t i = 0; i < srcs.size(); i++) {
            if (pins & (1u << i)) {
                srcs[i] = "RF0";
            }
        }
        usrp->set_gpio_src(src_bank, srcs);
        const auto now = usrp->get_gpio_src(src_bank);
        for (size_t i = 0; i < now.size(); i++) {
            if ((pins & (1u << i)) && now[i] != "RF0") {
                std::cerr << boost::format(
                                 "[%s] WARNING: GPIO %s data[%u] source is %s, not RF0. A previous run (or another "
                                 "program) left a radio source on it: run systemctl restart usrp-hwd on the N310") %
                                 NOW() % src_bank % i % now[i]
                          << std::endl;
            }
        }
    }

    // Bank FP0A is radio 0's gpio_atr. With fabric_ctrl cleared, the pins are in manual mode
    // (CTRL = 0) at their inactive level (OUT); then the shaper takes them over.
    const std::string bank = "FP0A";
    regs.poke32(fp_fabric_ctrl, 0);
    usrp->set_gpio_attr(bank, "CTRL", 0, pins);
    usrp->set_gpio_attr(bank, "OUT", idle, pins);
    usrp->set_gpio_attr(bank, "DDR", pins, pins);  // 1 = output
    for (size_t k = 0; k < config::num_trig_windows; k++) {
        // Width first, then the window register with its enable bit; that write also clears the
        // window's overlap status
        regs.poke32(shaper_width + uint32_t(k) * shaper_stride, width[k]);
        regs.poke32(shaper_window + uint32_t(k) * shaper_stride, window[k]);
    }
    regs.poke32(shaper_pin_map, pin_map);
    regs.poke32(fp_fabric_ctrl, pins);

    std::cout << boost::format("[%s] Trigger shaper on %s pins 0x%03x (pin map 0x%06x), status 0x%08x") % NOW() % bank %
                     pins % pin_map % regs.peek32(shaper_status)
              << std::endl;
}

size_t transceiver::tx_pad_samps() const {
    if (!shaper) {
        return 0;
    }
    // The earliest window opening, in seconds from the ATR edge of a burst with no padding
    double earliest = 0.0;
    for (size_t k = 0; k < config::num_trig_windows; k++) {
        if (cfg.trig_window_on(k)) {
            earliest = std::min(earliest, cfg.trig_delay() + cfg.trig_window_delay[k]);
        }
    }
    // Less 1e-6 sample so that a value that is whole in theory is not rounded up by a hair
    return size_t(std::max(0.0, std::ceil(-earliest * tx_rate() - 1e-6)));
}

#pragma endregion
