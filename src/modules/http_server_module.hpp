#pragma once

#include <string>
#include <vector>
#include <thread>
#include <atomic>
#include <mutex>
#include <optional>

namespace nuc_display::modules {

class InputModule;

struct QrCodeImage {
    std::vector<uint8_t> rgba_pixels;
    int size = 0;
};

struct VideoStatusInfo {
    int index = 0;
    bool enabled = false;
    bool started = false;
    bool loaded = false;
    bool paused = false;
    bool audio_enabled = false;
    int playlist_index = 0;
    int playlist_count = 0;
    double current_pos_sec = 0.0;
    double duration_sec = 0.0;
};

struct CameraStatusInfo {
    int index = 0;
    bool enabled = false;
    bool open = false;
    std::string device_name;
    std::string device_path;
};

struct SystemStatusSnapshot {
    int display_width = 1920;
    int display_height = 1080;
    bool headless = false;
    bool screen_blanked = false;
    bool videos_hidden = false;
    double uptime_sec = 0.0;

    double cpu_usage = 0.0;
    double ram_usage_mb = 0.0;
    double gpu_freq_mhz = 0.0;
    double gpu_max_freq_mhz = 0.0;
    double temperature_c = 0.0;

    bool weather_online = true;
    bool stock_online = true;
    bool news_online = true;
    bool news_enabled = true;
    std::string weather_summary;
    double weather_temp_c = 0.0;
    bool has_weather_data = false;

    std::vector<VideoStatusInfo> videos;
    std::vector<CameraStatusInfo> cameras;
    std::vector<std::string> config_errors;
};

class HttpServerModule {
public:
    HttpServerModule(InputModule* input_module, const std::string& config_path, std::atomic<bool>& reload_flag,
                     int port = 8080, int display_w = 1920, int display_h = 1080);
    ~HttpServerModule();

    HttpServerModule(const HttpServerModule&) = delete;
    HttpServerModule& operator=(const HttpServerModule&) = delete;
    HttpServerModule(HttpServerModule&&) = delete;
    HttpServerModule& operator=(HttpServerModule&&) = delete;

    void start();
    void stop();

    std::string get_web_address() const;
    std::string get_ip_address() const;
    int get_port() const;

    bool has_qr_code_updates() const { return qr_code_updated_.load(); }
    QrCodeImage get_qr_code_image(); // Clears update flag

    std::optional<int> pop_video_trigger();
    void push_video_trigger(int index);

    void update_status(const SystemStatusSnapshot& snapshot);

private:
    void listen_loop();
    void generate_qr_code(const std::string& text);
    std::string get_local_ip() const;
    std::string build_status_json() const;

    InputModule* input_module_;
    std::string config_path_;
    std::atomic<bool>& reload_flag_;
    std::atomic<int> port_;
    int display_w_ = 1920;
    int display_h_ = 1080;
    std::string ip_address_;
    std::string web_address_;

    std::atomic<int> server_fd_{-1};
    std::mutex fd_mutex_;
    std::thread thread_;
    std::atomic<bool> running_{false};

    std::atomic<bool> qr_code_updated_{false};
    std::mutex qr_mutex_;
    mutable std::mutex ip_mutex_;
    QrCodeImage qr_image_;

    std::mutex trigger_mutex_;
    std::vector<int> pending_triggers_;

    mutable std::mutex status_mutex_;
    SystemStatusSnapshot status_snapshot_;
};

} // namespace nuc_display::modules
