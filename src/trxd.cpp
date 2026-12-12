// trxd: the transceiver daemon. main() only gathers the configuration and runs a
// transceiver; the work is in transceiver.cpp.

#include "common.hpp"
#include "config.hpp"
#include "transceiver.hpp"
#include "version.hpp"
#include <uhd/version.hpp>
#include <uhd/utils/safe_main.hpp>
#include <boost/format.hpp>
#include <boost/program_options.hpp>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>

// following benchmark_rate.cpp, using the same namespace for consistency
namespace po = boost::program_options;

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

    // setup the program options. verbose and args have no default_value(): an option
    // that is not on the command line then leaves its member alone in po::notify(), so
    // the value from pref.conf or the environment stays.
    // clang-format off
    po::options_description desc("options");
    desc.add_options()
        ("help", "Show this help message and exit.")
        ("version", "Show the version and exit.")
        ("pref", po::value<std::string>(&pref_file)->default_value(pref_file), "Preference file.")
        ("verbose", po::value<int>(&cfg.verbose), "Verbose output (0-2). Overrides the preference file.")
        ("args", po::value<std::string>(&cfg.args), "USRP device args. Overrides UHD_CUSTOM_ENV_ARGS and the preference file.")
        ("duration", po::value<double>(&duration)->default_value(duration), "Duration of the test in seconds.")
        ("no-tx", "Do not transmit: run RX and the trigger only.")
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

    // Order of precedence, lowest first: the defaults in config, the preference
    // file, UHD_CUSTOM_ENV_ARGS (args only), the command line. The command line was
    // stored above but not yet notified, so its --pref is taken from vm here, and its
    // other values are written over the file's by notify() below.
    pref_file = vm["pref"].as<std::string>();
    if (!cfg.read(pref_file)) {
        std::cout << boost::format("[%s] No preference file %s, using the defaults") % NOW() % pref_file << std::endl;
    }

    // get environmental variable for USRP device args
    const char* env_args = std::getenv("UHD_CUSTOM_ENV_ARGS");
    if (env_args) {
        cfg.args = std::string(env_args);
    }

    po::notify(vm);
    if (vm.count("no-tx")) {
        cfg.tx_enable = false;
    }

    transceiver trx(cfg);
    trx.setup();
    trx.start();

    // Install the handlers only now: until the device is open, the default behavior
    // (end at once) is fine, since there is nothing to release yet.
    std::signal(SIGINT, sig_handler);
    std::signal(SIGTERM, sig_handler);
    std::cout << boost::format("[%s] Running for %.1f s, press Ctrl-C to stop early") % NOW() % duration << std::endl;

    // Wait in short steps so that a signal takes effect quickly
    const auto t_end = std::chrono::steady_clock::now() + std::chrono::duration<double>(duration);
    while (!stop_signal_called && std::chrono::steady_clock::now() < t_end) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (stop_signal_called) {
        std::cout << boost::format("[%s] Signal received, stopping") % NOW() << std::endl;
    }

    trx.stop();

    // finished
    std::cout << std::endl << "Done!" << std::endl << std::endl;

    return EXIT_SUCCESS;
}

#pragma endregion
