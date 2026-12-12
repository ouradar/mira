#pragma once

// Helpers shared by every source file of trxd: the [%s] log prefix.

#include <boost/format.hpp>
#include <chrono>
#include <string>

using start_time_type = std::chrono::time_point<std::chrono::steady_clock>;

inline auto time_delta(const start_time_type& ref_time) { return std::chrono::steady_clock::now() - ref_time; }

inline std::string time_delta_str(const start_time_type& ref_time) {
    const auto delta        = time_delta(ref_time);
    const auto hours        = std::chrono::duration_cast<std::chrono::hours>(delta);
    const auto minutes      = std::chrono::duration_cast<std::chrono::minutes>(delta - hours);
    const auto seconds      = std::chrono::duration_cast<std::chrono::seconds>(delta - hours - minutes);
    const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(delta - hours - minutes - seconds);

    return str(boost::format("%02d:%02d:%02d.%03d") % hours.count() % minutes.count() % seconds.count() %
               (milliseconds.count()));
}

// Host time at program start, for the [%s] log prefix. One for the whole process, so
// log times keep counting across restarts of the workers. An inline variable (C++17)
// is a single object shared by every source file that includes this header.
inline const start_time_type start_time = std::chrono::steady_clock::now();

#define NOW() (time_delta_str(start_time))
