#pragma once

#include <algorithm>
#include <cctype>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <string>

namespace nuc_display::utils {

inline std::string format_uptime(double seconds_double) {
    long long total_seconds = static_cast<long long>(std::max(0.0, seconds_double));
    long long days = total_seconds / 86400;
    long long hours = (total_seconds % 86400) / 3600;
    long long minutes = (total_seconds % 3600) / 60;
    long long seconds = total_seconds % 60;

    std::stringstream ss;
    if (days > 0) {
        ss << days << "d " << hours << "h";
    } else if (hours > 0) {
        ss << hours << "h " << minutes << "m";
    } else if (minutes > 0) {
        ss << minutes << "m " << seconds << "s";
    } else {
        ss << seconds << "s";
    }
    return ss.str();
}

inline int parse_time_to_minutes(const std::string& time_str) {
    if (time_str.length() != 5 || time_str[2] != ':') return -1;
    if (!std::isdigit(static_cast<unsigned char>(time_str[0])) ||
        !std::isdigit(static_cast<unsigned char>(time_str[1])) ||
        !std::isdigit(static_cast<unsigned char>(time_str[3])) ||
        !std::isdigit(static_cast<unsigned char>(time_str[4]))) {
        return -1;
    }
    int h = (time_str[0] - '0') * 10 + (time_str[1] - '0');
    int m = (time_str[3] - '0') * 10 + (time_str[4] - '0');
    if (h < 0 || h > 23 || m < 0 || m > 59) return -1;
    return h * 60 + m;
}

inline bool is_in_power_save_range(int current_min, int start_min, int end_min) {
    if (start_min == end_min) {
        return false;
    }
    if (start_min < end_min) {
        return current_min >= start_min && current_min < end_min;
    }
    return current_min >= start_min || current_min < end_min;
}

inline struct tm local_time_safe(std::time_t t) {
    struct tm out{};
    localtime_r(&t, &out);
    return out;
}

} // namespace nuc_display::utils
