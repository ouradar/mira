// trxd: the transceiver daemon. main() only gathers the configuration and runs a
// transceiver; the work is in transceiver.cpp and the files next to it (trigger.cpp,
// transmitter.cpp, receiver.cpp, monitor.cpp).

#include "common.hpp"
#include "config.hpp"
#include "transceiver.hpp"
#include "version.hpp"
#include <uhd/version.hpp>
#include <uhd/utils/safe_main.hpp>
#include <uhd/exception.hpp>
#include <uhd/utils/log.hpp>
#include <boost/format.hpp>
#include <boost/program_options.hpp>
#include <atomic>
#include <chrono>
#include <csignal>
#include <functional>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>

// following benchmark_rate.cpp, using the same namespace for consistency
namespace po = boost::program_options;

// UHD 4.11 declares add_logger() in log_add_impl.hpp but does not install that header
// (its CMakeLists lists only log_add.hpp, which includes it; fixed on master). libuhd
// exports the function, so declare it here until the header is installed.
#if __has_include(<uhd/utils/log_add_impl.hpp>)
#include <uhd/utils/log_add_impl.hpp>
#else
namespace uhd {
namespace log {
using log_fn_t = std::function<void(const uhd::log::detail::logging_info&)>;
UHD_API void add_logger(const std::string& key, log_fn_t logger_fn);
}  // namespace log
}  // namespace uhd
#endif

#pragma region LOGGING

// UHD's log messages that carry no information for trxd, dropped by uhd_logger()
static const char* const muted_uhd_messages[] = {
    // RFNoC passes property values between connected blocks; a streamer's tick rate has
    // no value yet when it is connected, so the radio is offered 0, and skips it. Benign.
    "Attempting to set tick rate to 0",
};

// Replaces UHD's console logger with one that prints the same lines, minus the muted
// messages. UHD's logging only filters by level, so it cannot drop one message itself.
// Messages reach every logger whose level they pass (the global level, UHD_LOG_LEVEL,
// decides what is made at all); UHD calls the loggers from its own logging thread. The
// fast-path codes (U, L, S, O) are printed on their own path and are not affected.
static void install_uhd_logger() {
    try {
        uhd::log::set_console_level(uhd::log::off);
    } catch (const uhd::key_error&) {
        // No console logger (UHD_LOG_CONSOLE_DISABLE): nothing to replace
        return;
    }
    uhd::log::add_logger("trxd", [](const uhd::log::detail::logging_info& info) {
        // UHD's console default: info and above
        if (info.verbosity < uhd::log::info) {
            return;
        }
        for (const char* muted : muted_uhd_messages) {
            if (info.message.find(muted) != std::string::npos) {
                return;
            }
        }
        static const char* const names[] = {"TRACE", "DEBUG", "INFO", "WARNING", "ERROR", "FATAL"};
        const int level                  = int(info.verbosity);
        const char* name                 = (level >= 0 && level < 6) ? names[level] : "LOG";
        std::cerr << "[" << name << "] [" << info.component << "] " << info.message << std::endl;
    });
}

#pragma endregion

#pragma region SIGNALS

static std::atomic<bool> stop_signal_called{false};

static void sig_handler(int) { stop_signal_called = true; }

#pragma endregion

#pragma region MAIN

// main
int UHD_SAFE_MAIN(int argc, char* argv[]) {
    const std::string help_text =
        "usage: trxd [OPTIONS]\n"
        "  This program is transceiver relay to the USRP device.\n";

    // The radar parameters, with their hard-coded defaults (see config)
    config cfg;

    double duration       = 42.0;
    std::string pref_file = "pref.conf";

    // setup the program options. verbose, args, prf and waveform have no default_value(): an option
    // that is not on the command line then leaves its member alone in po::notify(), so
    // the value from pref.conf stays.
    // clang-format off
    po::options_description desc("options");
    desc.add_options()
        ("help", "Show this help message and exit.")
        ("version", "Show the version and exit.")
        ("verbose", po::value<int>(&cfg.verbose), "Verbose output (0-2). Overrides the preference file.")
        ("pref", po::value<std::string>(&pref_file)->default_value(pref_file), "Preference file.")
        ("args", po::value<std::string>(&cfg.args), "Extra USRP device args, after the ones from the preference file (a key given here wins), e.g. addr=192.168.10.2.")
        ("prf", po::value<double>(&cfg.prf), "Pulse repetition frequency in Hz. Overrides the preference file.")
        ("waveform", po::value<std::string>(&cfg.waveform), "Transmit waveform (lfm or rect). Overrides the preference file.")
        ("duration", po::value<double>(&duration)->default_value(duration), "Duration of the test in seconds.")
        ("no-tx", "Do not transmit: run RX only (no trigger either).")
    ;
    // clang-format on
    po::variables_map vm;
    po::store(po::parse_command_line(argc, argv, desc), vm);

    // print the help message
    if (vm.count("help")) {
        std::cout << help_text << std::endl;
        std::cout << desc << std::endl;
        return EXIT_SUCCESS;
    }

    // print the version, with the UHD version it was built against: the host UHD, MPM
    // and FPGA on the N310 must all match
    if (vm.count("version")) {
        std::cout << boost::format("trxd %s (UHD %s)") % TRXD_VERSION % uhd::get_version_string() << std::endl;
        return EXIT_SUCCESS;
    }

    // Order of precedence, lowest first: the defaults in config, the preference file,
    // the command line. The command line was stored above but not yet notified, so its
    // --pref is taken from vm here, and its other values are written over the file's by
    // notify() below.
    pref_file = vm["pref"].as<std::string>();
    if (!cfg.read(pref_file)) {
        // A file named on the command line must exist: a mistyped name would otherwise transmit
        // with the defaults. Only the implicit pref.conf may be missing.
        if (!vm["pref"].defaulted()) {
            std::cerr << boost::format("[%s] ERROR: cannot open the preference file %s") % NOW() % pref_file
                      << std::endl;
            return EXIT_FAILURE;
        }
        std::cout << boost::format("[%s] No preference file %s, using the defaults") % NOW() % pref_file << std::endl;
    }

    po::notify(vm);
    if (vm.count("no-tx")) {
        cfg.tx_enable = false;
    }

    // Check the configuration before opening the device
    cfg.validate();

    // Before the first UHD call that logs: opening the device
    install_uhd_logger();

    transceiver trx(cfg);
    trx.setup();
    trx.start();

    // Install the handlers only now: until the device is open, the default behavior
    // (end at once) is fine, since there is nothing to release yet.
    std::signal(SIGINT, sig_handler);
    std::signal(SIGTERM, sig_handler);
    std::cout << boost::format("[%s] Running for %.1f s, press Ctrl-C to stop early") % NOW() % duration << std::endl;

    // Wait in short steps so that a signal, or a worker that failed, takes effect quickly
    const auto t_end = std::chrono::steady_clock::now() + std::chrono::duration<double>(duration);
    while (!stop_signal_called && !trx.failed() && std::chrono::steady_clock::now() < t_end) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (stop_signal_called) {
        std::cout << boost::format("[%s] Signal received, stopping") % NOW() << std::endl;
    }

    trx.stop();

    // Checked after stop(), so a failure while stopping counts too
    if (trx.failed()) {
        std::cerr << boost::format("[%s] ERROR: stopped because a worker failed (see above)") % NOW() << std::endl;
        return EXIT_FAILURE;
    }

    // finished
    std::cout << std::endl << "Done!" << std::endl << std::endl;

    return EXIT_SUCCESS;
}

#pragma endregion
