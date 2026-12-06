#pragma once

#include <chrono>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace nuc_display::modules {

struct PerformanceStats {
    double cpu_usage = 0.0;        // Percentage (0.0 to 100.0)
    double ram_usage_mb = 0.0;     // RSS in MB
    double gpu_freq_mhz = 0.0;     // Actual frequency
    double gpu_max_freq_mhz = 0.0; // Maximum frequency for context
    double temperature_c = 0.0;    // Temperature in Celsius
    double uptime_sec = 0.0;       // Process uptime
};

class PerformanceMonitor {
public:
    PerformanceMonitor();
    ~PerformanceMonitor() = default;

    void update();
    void log() const;

    const PerformanceStats& stats() const { return current_stats_; }

private:
    PerformanceStats current_stats_{};
    std::chrono::steady_clock::time_point start_time_;

    unsigned long long last_total_user_ = 0;
    unsigned long long last_total_user_low_ = 0;
    unsigned long long last_total_sys_ = 0;
    unsigned long long last_total_idle_ = 0;

    std::string temp_sensor_path_;
    std::string gpu_cur_freq_path_;
    bool gpu_freq_in_hz_ = false;

    void update_cpu();
    void update_ram();
    void update_gpu();
    void update_temp();
};

} // namespace nuc_display::modules
