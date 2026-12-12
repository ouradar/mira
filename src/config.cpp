#include "config.hpp"
#include "common.hpp"
#include <boost/format.hpp>
#include <boost/program_options.hpp>
#include <algorithm>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <iostream>

namespace po = boost::program_options;

// The file is parsed with boost::program_options, the same library that parses the
// command line. Each option is bound to a member, so po::notify() writes the values
// straight into this object. An option that is not in the file is not stored in the
// variables_map, and notify() leaves its member alone. That is why no option has a
// default_value() here: a default would overwrite the member even when the file does
// not mention it.
//
// po's config file format: "key = value" per line, split at the first '=' (so the
// device args value can contain '=' and ','), whitespace trimmed, and everything from
// '#' to the end of the line is a comment. Numbers go through boost::lexical_cast, so
// 50e6 works. A bool accepts true/false, yes/no, on/off or 1/0.
//
// po can fill a std::vector from a key that is repeated on several lines, but not from
// one line with several values. So an array such as tx_gain, rx_gain or rx_dbfs_to_dbm is
// read as a string
// and split here (parse_array).

namespace {

// Splits "25.0, 24.5" (commas and/or spaces) into exactly out.size() numbers
template <size_t N>
void parse_array(const std::string& key, const std::string& text, std::array<double, N>& out) {
    std::string s = text;
    std::replace(s.begin(), s.end(), ',', ' ');
    std::istringstream in(s);
    std::array<double, N> values;
    for (auto& v : values) {
        if (!(in >> v)) {
            throw std::runtime_error(str(boost::format("%s needs %u numbers, got \"%s\"") % key % N % text));
        }
    }
    std::string extra;
    if (in >> extra) {
        throw std::runtime_error(str(boost::format("%s needs %u numbers, got \"%s\"") % key % N % text));
    }
    out = values;
}

}  // namespace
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

    po::options_description opts("preferences");
    opts.add_options()
        ("verbose",         po::value<int>(&verbose))
        ("args",            po::value<std::string>(&args))
        ("rx_decimation",   po::value<int>(&rx_decimation))
        ("tx_decimation",   po::value<int>(&tx_decimation))
        ("freq",            po::value<double>(&freq))
        ("prf",             po::value<double>(&prf))
        ("pulse_width",     po::value<double>(&pulse_width))
        ("tx_enable",       po::value<bool>(&tx_enable))
        ("tx_amp",          po::value<bool>(&tx_amp))
        ("tx_gain",         po::value<std::string>(&tx_gain_text))
        ("tx_delay",        po::value<double>(&tx_delay))
        ("rx_gain",         po::value<std::string>(&rx_gain_text))
        ("rx_delay",        po::value<double>(&rx_delay))
        ("trig_lead",       po::value<double>(&trig_lead))
        ("waveform",        po::value<std::string>(&waveform))
        ("sensor_interval", po::value<double>(&sensor_interval))
        ("temp_limit",      po::value<double>(&temp_limit))
        ("rx_dbfs_to_dbm",  po::value<std::string>(&rx_dbfs_to_dbm_text))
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
    } catch (const std::exception& e) {
        throw std::runtime_error(str(boost::format("%s: %s") % path % e.what()));
    }

    std::cout << boost::format("[%s] Read %u preferences from %s") % NOW() % vm.size() % path << std::endl;
    return true;
}
