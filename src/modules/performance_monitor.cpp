#include "modules/performance_monitor.hpp"

#include <filesystem>
#include <iomanip>
#include <sstream>
#include <unistd.h>

namespace nuc_display::modules {

namespace {

std::string find_cpu_temp_path() {
#ifdef PLATFORM_RPI
    return "/sys/class/thermal/thermal_zone0/temp";
#else
    std::error_code ec;
    const std::string hwmon_dir = "/sys/class/hwmon";
    if (std::filesystem::exists(hwmon_dir, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(hwmon_dir, ec)) {
            std::ifstream name_file(entry.path() / "name");
            std::string name;
            if (name_file >> name) {
                if (name == "coretemp" || name == "x86_pkg_temp" || name == "k10temp" || name == "zenpower" || name == "acpitz") {
                    auto candidate = entry.path() / "temp1_input";
                    if (std::filesystem::exists(candidate, ec)) {
                        return candidate.string();
                    }
                }
            }
        }
    }
    if (std::filesystem::exists("/sys/class/hwmon/hwmon2/temp1_input", ec)) {
        return "/sys/class/hwmon/hwmon2/temp1_input";
    }
    return "/sys/class/thermal/thermal_zone0/temp";
#endif
}

} // namespace

PerformanceMonitor::PerformanceMonitor() {
    this->start_time_ = std::chrono::steady_clock::now();
    this->current_stats_ = {};

    FILE* file = fopen("/proc/stat", "r");
    if (file) {
        if (fscanf(file, "cpu %llu %llu %llu %llu",
                   &last_total_user_, &last_total_user_low_, &last_total_sys_, &last_total_idle_) != 4) {
            last_total_user_ = last_total_user_low_ = last_total_sys_ = last_total_idle_ = 0;
        }
        fclose(file);
    }

    temp_sensor_path_ = find_cpu_temp_path();

#ifdef PLATFORM_RPI
    gpu_cur_freq_path_ = "/sys/devices/platform/soc/20c00000.v3d/devfreq/20c00000.v3d/cur_freq";
    gpu_freq_in_hz_ = true;
    std::ifstream max_freq_file("/sys/devices/platform/soc/20c00000.v3d/devfreq/20c00000.v3d/max_freq");
    if (max_freq_file) {
        double hz = 0.0;
        if (max_freq_file >> hz) {
            this->current_stats_.gpu_max_freq_mhz = hz / 1000000.0;
        }
    } else {
        this->current_stats_.gpu_max_freq_mhz = 300.0;
    }
#else
    std::error_code ec;
    const char* i915_candidates[][2] = {
        {"/sys/class/drm/card1/gt_max_freq_mhz", "/sys/class/drm/card1/gt_act_freq_mhz"},
        {"/sys/class/drm/card0/gt_max_freq_mhz", "/sys/class/drm/card0/gt_act_freq_mhz"},
    };
    const char* xe_candidates[][2] = {
        {"/sys/class/drm/card1/device/tile0/gt0/freq0/rp0_freq", "/sys/class/drm/card1/device/tile0/gt0/freq0/act_freq"},
        {"/sys/class/drm/card0/device/tile0/gt0/freq0/rp0_freq", "/sys/class/drm/card0/device/tile0/gt0/freq0/act_freq"},
    };

    for (const auto& pair : i915_candidates) {
        if (std::filesystem::exists(pair[0], ec)) {
            std::ifstream f(pair[0]);
            f >> this->current_stats_.gpu_max_freq_mhz;
            gpu_cur_freq_path_ = pair[1];
            gpu_freq_in_hz_ = false;
            break;
        }
    }
    if (gpu_cur_freq_path_.empty()) {
        for (const auto& pair : xe_candidates) {
            if (std::filesystem::exists(pair[0], ec)) {
                std::ifstream f(pair[0]);
                f >> this->current_stats_.gpu_max_freq_mhz;
                gpu_cur_freq_path_ = pair[1];
                gpu_freq_in_hz_ = false;
                break;
            }
        }
    }
#endif
}

void PerformanceMonitor::update() {
    this->update_cpu();
    this->update_ram();
    this->update_gpu();
    this->update_temp();

    auto now = std::chrono::steady_clock::now();
    this->current_stats_.uptime_sec = std::chrono::duration<double>(now - start_time_).count();
}

void PerformanceMonitor::update_cpu() {
    unsigned long long user = 0, user_low = 0, sys = 0, idle = 0;
    FILE* file = fopen("/proc/stat", "r");
    if (!file) return;

    if (fscanf(file, "cpu %llu %llu %llu %llu", &user, &user_low, &sys, &idle) != 4) {
        fclose(file);
        return;
    }
    fclose(file);

    unsigned long long total = (user - last_total_user_) + (user_low - last_total_user_low_) + (sys - last_total_sys_);
    unsigned long long period = total + (idle - last_total_idle_);

    if (period > 0) {
        this->current_stats_.cpu_usage = (total * 100.0) / period;
    }

    last_total_user_ = user;
    last_total_user_low_ = user_low;
    last_total_sys_ = sys;
    last_total_idle_ = idle;
}

void PerformanceMonitor::update_ram() {
    std::ifstream statm("/proc/self/statm");
    unsigned long size = 0, rss = 0;
    if (statm >> size >> rss) {
        long page_size_kb = sysconf(_SC_PAGESIZE) / 1024;
        this->current_stats_.ram_usage_mb = (rss * page_size_kb) / 1024.0;
    }
}

void PerformanceMonitor::update_gpu() {
    if (gpu_cur_freq_path_.empty()) return;
    std::ifstream freq_file(gpu_cur_freq_path_);
    if (freq_file) {
        double val = 0.0;
        if (freq_file >> val) {
            this->current_stats_.gpu_freq_mhz = gpu_freq_in_hz_ ? (val / 1000000.0) : val;
        }
    }
}

void PerformanceMonitor::update_temp() {
    if (temp_sensor_path_.empty()) return;
    std::ifstream temp_file(temp_sensor_path_);
    if (temp_file) {
        double temp_milli = 0.0;
        if (temp_file >> temp_milli) {
            this->current_stats_.temperature_c = temp_milli / 1000.0;
        }
    }
}

void PerformanceMonitor::log() const {
    std::cout << "[Perf] "
              << std::fixed << std::setprecision(1)
              << "CPU: " << current_stats_.cpu_usage << "% | "
              << "RAM: " << current_stats_.ram_usage_mb << " MB | "
              << "GPU: " << static_cast<int>(current_stats_.gpu_freq_mhz) << "/" << static_cast<int>(current_stats_.gpu_max_freq_mhz) << " MHz | "
              << "Temp: " << current_stats_.temperature_c << "°C | "
              << "Uptime: " << static_cast<int>(current_stats_.uptime_sec) << "s"
              << std::endl;
}

} // namespace nuc_display::modules
