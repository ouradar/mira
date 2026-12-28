#include "config.hpp"
#include "common.hpp"
#include <boost/format.hpp>
#include <iterator>
#include <cmath>
#include <utility>
#include <boost/program_options.hpp>
#include <algorithm>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <iostream>
#include <type_traits>
#include <vector>

namespace po = boost::program_options;

// The file is parsed with boost::program_options, the same library that parses the
// command line. Each option is bound to a member, so po::notify() writes the values
// straight into this object. An option that is not in the file is not stored in the
// variables_map, and notify() leaves its member alone. That is why no option has a
// default_value() here: a default would overwrite the member even when the file does
// not mention it.
//
// po's config file format: "key = value" per line, split at the first '=' (so the
// extra args value can contain '=' and ','), whitespace trimmed, and everything from
// '#' to the end of the line is a comment. Numbers go through boost::lexical_cast, so
// 50e6 works. A bool accepts true/false, yes/no, on/off or 1/0.
//
// po can fill a std::vector from a key that is repeated on several lines, but not from
// one line with several values. So an array such as tx_gain, rx_gain or rx_dbfs_to_dbm is
// read as a string
// and split here (parse_array).

namespace {

// Splits "25.0, 24.5" (commas and/or spaces) into exactly out.size() numbers. Whole numbers
// (unsigned long) take a 0x prefix for hex, as the trigger pin masks do: "0x03, 0x0C".
template <typename T, size_t N>
void parse_array(const std::string& key, const std::string& text, std::array<T, N>& out) {
    std::string s = text;
    std::replace(s.begin(), s.end(), ',', ' ');
    std::istringstream in(s);
    std::array<T, N> values;
    for (auto& v : values) {
        std::string token;
        size_t used = 0;
        try {
            if (!(in >> token)) {
                throw std::invalid_argument("too few");
            }
            if constexpr (std::is_floating_point_v<T>) {
                v = std::stod(token, &used);
            } else {
                // base 0: decimal, 0x... hex or 0... octal, like C
                v = std::stoul(token, &used, 0);
            }
        } catch (const std::exception&) {
            used = 0;
        }
        if (used == 0 || used != token.size()) {
            throw std::runtime_error(str(boost::format("%s needs %u numbers, got \"%s\"") % key % N % text));
        }
    }
    std::string extra;
    if (in >> extra) {
        throw std::runtime_error(str(boost::format("%s needs %u numbers, got \"%s\"") % key % N % text));
    }
    out = values;
}

// Splits the trigger window widths, "pulse, pulse+4e-6, 1e-6, 0", into exactly N values. A
// number is a fixed width (follow false); "pulse" alone or followed by a signed padding
// follows the pulse (follow true, width = the padding). Spaces around the sign are allowed
// ("pulse + 4e-6") within one comma-separated item: commas separate the windows, and so do
// spaces between plain numbers, as in the other arrays.
template <size_t N>
void parse_trig_widths(const std::string& key, const std::string& text, std::array<bool, N>& follow,
                       std::array<double, N>& width) {
    const auto fail = [&]() {
        return std::runtime_error(str(boost::format("%s needs %u widths (seconds, or pulse with an optional signed "
                                                    "padding, as in pulse+4e-6), got \"%s\"") %
                                      key % N % text));
    };

    // The tokens, with "pulse" joined to the sign and number that follow it in the same item
    std::vector<std::string> tokens;
    std::istringstream items(text);
    std::string item;
    while (std::getline(items, item, ',')) {
        std::istringstream in(item);
        std::vector<std::string> words;
        std::string word;
        while (in >> word) {
            words.push_back(word);
        }
        for (size_t i = 0; i < words.size(); i++) {
            std::string token = words[i];
            if (token.rfind("pulse", 0) == 0) {
                // "pulse" + "+4e-6", "pulse" + "+" + "4e-6", "pulse+" + "4e-6"
                while (i + 1 < words.size() &&
                       ((token == "pulse" && (words[i + 1][0] == '+' || words[i + 1][0] == '-')) ||
                        token.back() == '+' || token.back() == '-')) {
                    token += words[++i];
                }
            }
            tokens.push_back(token);
        }
    }
    if (tokens.size() != N) {
        throw fail();
    }

    std::array<bool, N> f;
    std::array<double, N> w;
    for (size_t k = 0; k < N; k++) {
        std::string number = tokens[k];
        f[k]               = number.rfind("pulse", 0) == 0;
        if (f[k]) {
            number.erase(0, 5);
            if (number.empty()) {
                w[k] = 0.0;
                continue;
            }
            if (number[0] != '+' && number[0] != '-') {
                throw fail();
            }
        }
        size_t used = 0;
        try {
            w[k] = std::stod(number, &used);
        } catch (const std::exception&) {
            used = 0;
        }
        if (used == 0 || used != number.size()) {
            throw fail();
        }
    }
    follow = f;
    width  = w;
}

}  // namespace

std::string config::device_args() const {
    std::string out;
    auto add = [&out](const std::string& item) {
        if (!item.empty()) {
            out += (out.empty() ? "" : ",") + item;
        }
    };
    if (!type.empty()) add("type=" + type);
    if (!mgmt_addr.empty()) add("mgmt_addr=" + mgmt_addr);
    if (!addr.empty()) add("addr=" + addr);
    // %.0f: whole Hz, so 125e6 is written as 125000000 rather than 1.25e+08
    if (master_clock_rate > 0) add(str(boost::format("master_clock_rate=%.0f") % master_clock_rate));
    add(args);
    return out;
}

std::string config::trig_window_text(size_t k) const {
    if (!trig_window_follow[k]) {
        return str(boost::format("%g") % trig_window_width[k]);
    }
    if (trig_window_width[k] == 0.0) {
        return "pulse";
    }
    return str(boost::format("pulse%+g") % trig_window_width[k]);
}

bool config::read(const std::string& path) {
    std::ifstream file(path);
    if (!file) {
        return false;
    }

    // clang-format off
    // the arrays, split into their members below
    std::string tx_gain_text;
    std::string rx_gain_text;
    std::string rx_dbfs_to_dbm_text;
    std::string trig_window_delay_text;
    std::string trig_window_width_text;
    std::string trig_window_pins_text;
    std::string trig_window_invert_text;

    po::options_description opts("preferences");
    opts.add_options()
        ("verbose",            po::value<int>(&verbose))
        ("type",               po::value<std::string>(&type))
        ("addr",               po::value<std::string>(&addr))
        ("mgmt_addr",          po::value<std::string>(&mgmt_addr))
        ("master_clock_rate",  po::value<double>(&master_clock_rate))
        ("clock_source",       po::value<std::string>(&clock_source))
        ("args",               po::value<std::string>(&args))
        ("tx_decimation",      po::value<int>(&tx_decimation))
        ("rx_decimation",      po::value<int>(&rx_decimation))
        ("freq",               po::value<double>(&freq))
        ("prf",                po::value<double>(&prf))
        ("pulsewidth",         po::value<double>(&pulsewidth))
        ("waveform",           po::value<std::string>(&waveform))
        ("tx_enable",          po::value<bool>(&tx_enable))
        ("tx_gain",            po::value<std::string>(&tx_gain_text))
        ("rx_gain",            po::value<std::string>(&rx_gain_text))
        ("rx_dbfs_to_dbm",     po::value<std::string>(&rx_dbfs_to_dbm_text))
        ("rx_offset",          po::value<double>(&rx_offset))
        ("trig_offset",        po::value<double>(&trig_offset))
        ("trig_window_delay",  po::value<std::string>(&trig_window_delay_text))
        ("trig_window_width",  po::value<std::string>(&trig_window_width_text))
        ("trig_window_pins",   po::value<std::string>(&trig_window_pins_text))
        ("trig_window_invert", po::value<std::string>(&trig_window_invert_text))
        ("sensor_interval",    po::value<double>(&sensor_interval))
        ("temp_limit",         po::value<double>(&temp_limit))
    ;
    // clang-format on

    // The last argument (allow_unregistered) is false: an unknown key throws
    // po::unknown_option instead of being skipped.
    po::variables_map vm;
    try {
        po::store(po::parse_config_file(file, opts, false), vm);
        po::notify(vm);
        if (vm.count("tx_gain")) {
            parse_array("tx_gain", tx_gain_text, tx_gain);
        }
        if (vm.count("rx_gain")) {
            parse_array("rx_gain", rx_gain_text, rx_gain);
        }
        if (vm.count("rx_dbfs_to_dbm")) {
            parse_array("rx_dbfs_to_dbm", rx_dbfs_to_dbm_text, rx_dbfs_to_dbm);
        }
        if (vm.count("trig_window_delay")) {
            parse_array("trig_window_delay", trig_window_delay_text, trig_window_delay);
        }
        if (vm.count("trig_window_width")) {
            parse_trig_widths("trig_window_width", trig_window_width_text, trig_window_follow, trig_window_width);
        }
        if (vm.count("trig_window_pins")) {
            parse_array("trig_window_pins", trig_window_pins_text, trig_window_pins);
        }
        if (vm.count("trig_window_invert")) {
            parse_array("trig_window_invert", trig_window_invert_text, trig_window_invert);
        }
    } catch (const std::exception& e) {
        throw std::runtime_error(str(boost::format("%s: %s") % path % e.what()));
    }

    std::cout << boost::format("[%s] Read %u preferences from %s") % NOW() % vm.size() % path << std::endl;
    return true;
}

// The DUC's delay, in seconds, derived from the UHD FPGA (fpga/usrp3/lib/rfnoc/duc.v).
// rfnoc_block_duc picks rfnoc_block_duc_ss (which wraps duc.v) when NIPC = 1 and USE_MS = 0,
// which the N310 image gets (it sets neither RF_BW nor USE_MS); duc_ms.sv is for wideband
// images only.
// UHD splits a decimation (interpolation, on TX) N into h half-band stages, one per factor
// of 2 up to 3 (duc_block_control.cpp), and a CIC for the rest, R = N / 2^h:
//   - each half-band is a 47-tap symmetric FIR interpolating by 2 (axi_hb47): its group
//     delay is (47 - 1) / 2 = 23 samples at its output rate, 2^k times the TX rate for
//     stage k, so 23 x N / 2^k clock ticks;
//   - the CIC has 4 stages, so 4 (R - 1) + 1 taps at the clock rate: a group delay of
//     2 (R - 1) ticks.
// Their register pipelines add clock cycles, not samples, and do not count: the DUC
// is data-driven, axi_rate_change gives its first output sample the time spec of the
// burst's first input sample, and the radio plays that output sample at the time spec.
// The other parts of the TX path (radio, JESD204B, the AD9371, the analog chain) do not
// depend on the decimation.
// Group delay is where an impulse comes out. A burst is a step instead, from zero before
// its first sample to full amplitude at it, and the 50% point of a step sits halfway
// between those two samples, half a TX sample (N / 2 ticks) earlier. That point is what
// rx_delay and the trigger use.
double config::duc_delay(int decimation) const {
    int h = 0;
    int r = decimation;
    while (h < 3 && r % 2 == 0) {
        h++;
        r /= 2;
    }
    const double n            = double(decimation);
    const double cic_tks      = 2.0 * double(r - 1);
    const double halfband_tks = 23.0 * (1.0 - std::ldexp(1.0, -h)) * n;  // 23 N (1/2 + ... + 1/2^h)
    return (halfband_tks + cic_tks - n / 2.0) / master_clock_rate;
}

// The DDC's delay, in seconds, derived from the UHD FPGA (fpga/usrp3/lib/rfnoc/ddc.v).
// rfnoc_block_ddc picks rfnoc_block_ddc_ss (which wraps ddc.v) when NIPC = 1, which the N310
// image gets (it sets no RF_BW); ddc_ms.sv is for wideband images only.
// The DDC runs the DUC's chain backwards: first the CIC (4 stages, R = N / 2^h, the same split
// as the DUC, see ddc_block_control.cpp), then the h half-bands, at rates falling by 2:
//   - the CIC: 4 (R - 1) + 1 taps at the clock rate, a group delay of 2 (R - 1) ticks;
//   - half-band 1, 47 taps (hbdec1), at 1/R of the clock rate: 23 R ticks;
//   - half-band 2, 47 taps (hbdec2), at 1/(2R): 23 x 2R ticks;
//   - half-band 3, 63 taps (hbdec3, longer than the DUC's), at 1/(4R): 31 x 4R ticks.
// Each RX sample is the filter output computed when the last of its N input samples
// arrives, but it carries the time spec of the first of them (axi_rate_change stamps an
// output packet with its first input sample's time). That is N - 1 ticks earlier, so the
// delay seen in the RX stream is the group delay minus N - 1 ticks.
double config::ddc_delay(int decimation) const {
    constexpr double halfband_taps[3] = {47.0, 47.0, 63.0};
    int h                             = 0;
    int r                             = decimation;
    while (h < 3 && r % 2 == 0) {
        r /= 2;
        h++;
    }
    double ticks = 2.0 * double(r - 1);  // the CIC
    double step  = double(r);            // ticks per sample at the half-band's input
    for (int k = 0; k < h; k++) {
        ticks += (halfband_taps[k] - 1.0) / 2.0 * step;
        step *= 2.0;
    }
    return (ticks - double(decimation - 1)) / master_clock_rate;
}

void config::validate() const {
    if (!std::isfinite(prf) || prf <= 0.0) {
        throw std::invalid_argument("prf must be a finite, positive frequency in Hz");
    }
    // transceiver::setup() checks the whole burst (padding, pulse, tail) in TX samples; this
    // catches a pulse that cannot fit before the device is opened.
    if (!std::isfinite(pulsewidth) || pulsewidth <= 0.0 || pulsewidth * prf >= 1.0) {
        throw std::invalid_argument(
            str(boost::format("pulsewidth = %g s must be above 0 and shorter than the PRT, %g s at prf = %g Hz") %
                pulsewidth % (1.0 / prf) % prf));
    }
    if (waveform != "lfm" && waveform != "rect") {
        throw std::invalid_argument(str(boost::format("waveform = %s: use lfm or rect") % waveform));
    }

    // A decimation must be even and its CIC ratio at most max_cic_ratio. UHD warns about an
    // odd one (the CIC alone, no half-band, so more droop and aliasing) and runs it anyway,
    // but duc_delay() and ddc_delay() are not verified without a half-band. Too large a
    // CIC ratio would be coerced by UHD, which setup() also catches, but only after the
    // device is opened. An error here stops trxd before that.
    const auto check = [](int decimation, const char* which) {
        if (decimation < 2 || decimation % 2 != 0) {
            throw std::invalid_argument(
                str(boost::format("%s = %d: MIRA needs an even decimation (at least one half-band filter)") % which %
                    decimation));
        }
        int h = 0;
        int r = decimation;
        while (h < 3 && r % 2 == 0) {
            h++;
            r /= 2;
        }
        if (r > max_cic_ratio) {
            throw std::invalid_argument(
                str(boost::format(
                        "%s = %d needs a CIC ratio of %d (with %d half-band filters); the FPGA's CIC goes up to %d "
                        "(even decimations up to 256, multiples of 4 up to 512, of 8 up to 1024)") %
                    which % decimation % r % h % max_cic_ratio));
        }
    };
    check(tx_decimation, "tx_decimation");
    check(rx_decimation, "rx_decimation");

    // MIRA's rule: RX never samples faster than TX, and every RX sample starts on a TX sample
    // (TX 8 / RX 8, 16, 32, ...; not TX 8 / RX 2 or 10). The code would handle any pair
    // (the PRT is a multiple of the lcm of the two, see transceiver::grid_ticks()), but only
    // these are allowed.
    if (rx_decimation % tx_decimation != 0) {
        throw std::invalid_argument(
            str(boost::format("rx_decimation = %d must be a whole multiple of tx_decimation = %d (e.g. %d, %d, %d)") %
                rx_decimation % tx_decimation % tx_decimation % (2 * tx_decimation) % (4 * tx_decimation)));
    }

    // The N310's references. UHD would reject another name too, but only after the device
    // is opened.
    if (clock_source != "internal" && clock_source != "external" && clock_source != "gpsdo") {
        throw std::invalid_argument(
            str(boost::format("clock_source = %s: use internal, external or gpsdo") % clock_source));
    }

    // trig_delay(): from the ATR edge to the RF's 50% point. ATR raises the pin when the
    // radio starts playing a burst, so the edge follows its time spec by a fixed latency,
    // while the RF follows it by the DUC delay and the fixed path after the radio.
    // trig_offset (measured on the scope) is the difference of the two fixed parts. The RF
    // cannot come before the edge that its own burst raises.
    // rx_delay() may be negative (range zero before the burst start), so it is not checked.
    if (trig_delay() < 0.0) {
        throw std::invalid_argument(
            str(boost::format("trig_delay = %.3f us is negative: trig_offset = %.3f us is below -%.3f us, the DUC "
                              "delay at tx_decimation = %d") %
                (trig_delay() * 1e6) % (trig_offset * 1e6) % (duc_delay(tx_decimation) * 1e6) % tx_decimation));
    }

    // The trigger windows. Each FP0 pin has one 2-bit entry in the shaper's pin map, so a
    // pin can follow one window only. The N310 has 12 front-panel pins (data[0] to [11]).
    unsigned long taken = 0;
    for (size_t k = 0; k < num_trig_windows; k++) {
        const char name = char('A' + k);
        if (!std::isfinite(trig_window_delay[k]) || !std::isfinite(trig_window_width[k])) {
            throw std::invalid_argument(
                str(boost::format("trigger window %c: delay %g s and width %s must be numbers") % name %
                    trig_window_delay[k] % trig_window_text(k)));
        }
        if (!trig_window_follow[k] && trig_window_width[k] < 0.0) {
            throw std::invalid_argument(
                str(boost::format("trigger window %c: width %g s must be 0 or more") % name % trig_window_width[k]));
        }
        // A following window needs a positive width. transceiver::setup_trigger() checks again
        // with the pulse in whole TX samples; this catches it before the device is opened.
        if (trig_window_follow[k] && !(pulsewidth + trig_window_width[k] > 0.0)) {
            throw std::invalid_argument(
                str(boost::format("trigger window %c: width %s = %.3f us %+.3f us is not positive") % name %
                    trig_window_text(k) % (pulsewidth * 1e6) % (trig_window_width[k] * 1e6)));
        }
        if (trig_window_pins[k] & ~0xFFFUL) {
            throw std::invalid_argument(
                str(boost::format("trigger window %c: pins 0x%x, the N310 has pins 0 to 11 (0x000 to 0xFFF)") % name %
                    trig_window_pins[k]));
        }
        if (trig_window_pins[k] & taken) {
            throw std::invalid_argument(
                str(boost::format("trigger window %c: pins 0x%03x already belong to another window") % name %
                    (trig_window_pins[k] & taken)));
        }
        taken |= trig_window_pins[k];
        if (trig_window_invert[k] > 1) {
            throw std::invalid_argument(
                str(boost::format("trigger window %c: invert must be 0 or 1, not %u") % name % trig_window_invert[k]));
        }
    }
}
