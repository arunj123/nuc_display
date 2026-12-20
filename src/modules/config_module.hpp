#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include "modules/stock_module.hpp" // For StockConfig

namespace nuc_display::modules {

enum class ConfigError {
    FileNotFound,
    ParseError,
    GeocodeNetworkError,
    GeocodeParseError
};

struct LocationConfig {
    std::string name;  // Display-only label (e.g. "Hasenbuck, Nürnberg")
    float lat = 0.0f;
    float lon = 0.0f;
};

struct GlobalKeysConfig {
    std::optional<uint16_t> hide_videos;
};

struct StockKeysConfig {
    std::optional<uint16_t> next_stock;
    std::optional<uint16_t> prev_stock;
    std::optional<uint16_t> next_chart;
    std::optional<uint16_t> prev_chart;
};

struct VideoKeysConfig {
    std::optional<uint16_t> next;
    std::optional<uint16_t> prev;
    std::optional<uint16_t> skip_forward;
    std::optional<uint16_t> skip_backward;
};

struct PlaylistItemConfig {
    std::string path;
    float src_x = 0.0f;
    float src_y = 0.0f;
    float src_w = 1.0f;
    float src_h = 1.0f;

    PlaylistItemConfig() = default;
    PlaylistItemConfig(const std::string& p) : path(p) {}
    PlaylistItemConfig(const char* p) : path(p) {}

    bool operator==(const std::string& other) const { return path == other; }
    bool operator==(const char* other) const { return path == other; }
};

struct VideoConfig {
    bool enabled = true;
    bool audio_enabled = false;
    std::string audio_device = "default";
    std::vector<PlaylistItemConfig> playlists;
    float x = 0.0f, y = 0.0f, w = 1.0f, h = 1.0f;

    // Key-driven start trigger: 0 = auto, >0 = key code
    uint16_t start_trigger_key = 0;
    std::string start_trigger_name = "auto";

    // Per-playlist navigation keys (all optional)
    VideoKeysConfig keys;
};

struct CameraConfig {
    bool enabled = true;
    std::string device = "";         // e.g. "/dev/video0", "" = auto-detect
    int width = 640;
    int height = 480;
    int fps = 30;
    std::string pixel_format = "MJPG"; // MJPG, YUYV, NV12
    // Destination rect (same convention as VideoConfig)
    float x = 0.0f, y = 0.0f, w = 1.0f, h = 1.0f;
    float src_x = 0.0f, src_y = 0.0f, src_w = 1.0f, src_h = 1.0f;
};

enum class LayoutType {
    Weather,
    Stocks,
    News,
    Video,
    Camera
};

struct LayoutEntry {
    LayoutType type;
    int video_index = -1;   // Only used when type == Video
    int camera_index = -1;  // Only used when type == Camera
};

struct PowerSaveConfig {
    bool enabled = false;
    std::string start_time = "23:00";
    std::string end_time = "07:00";
};

struct NewsConfig {
    bool enabled = true;
    std::vector<std::string> sources;
};

struct AppConfig {
    LocationConfig location;
    std::vector<StockConfig> stocks;
    std::vector<VideoConfig> videos;
    std::vector<CameraConfig> cameras;
    std::vector<LayoutEntry> layout;  // Draw order: first = behind, last = on top
    GlobalKeysConfig global_keys;
    StockKeysConfig stock_keys;
    PowerSaveConfig power_save;
    NewsConfig news;
};

// Virtual & composite key code encoding (fits in uint16_t alongside Linux EV_KEY 0..0x2FF):
// - Bits 0..9   (0x03FF): Base Linux KEY_* / BTN_* code (0x0001..0x02FF) or virtual scroll code (0x0301..0x0306)
// - Bits 12..15 (0xF000): Modifier bitmask (Ctrl, Shift, Alt, Meta/Win)
inline constexpr uint16_t KEY_BASE_MASK = 0x03FF;
inline constexpr uint16_t KEY_MOD_MASK  = 0xF000;
inline constexpr uint16_t KEY_MOD_CTRL  = 0x1000;
inline constexpr uint16_t KEY_MOD_SHIFT = 0x2000;
inline constexpr uint16_t KEY_MOD_ALT   = 0x4000;
inline constexpr uint16_t KEY_MOD_META  = 0x8000;

inline constexpr uint16_t KEY_VIRTUAL_SCROLL_UP        = 0x0301;
inline constexpr uint16_t KEY_VIRTUAL_SCROLL_DOWN      = 0x0302;
inline constexpr uint16_t KEY_VIRTUAL_SCROLL_UP_FAST   = 0x0303;
inline constexpr uint16_t KEY_VIRTUAL_SCROLL_DOWN_FAST = 0x0304;
inline constexpr uint16_t KEY_VIRTUAL_SCROLL_LEFT      = 0x0305;
inline constexpr uint16_t KEY_VIRTUAL_SCROLL_RIGHT     = 0x0306;

// Key name to Linux/composite KEY_* code mapping
uint16_t key_name_to_code(const std::string& name);
std::string key_code_to_name(uint16_t code);
bool is_valid_key_name(const std::string& name);

struct GeocodeResult {
    float lat = 0.0f;
    float lon = 0.0f;
    std::string resolved_name;
};

class ConfigModule {
public:
    ConfigModule();
    ~ConfigModule();

    ConfigModule(const ConfigModule&) = delete;
    ConfigModule& operator=(const ConfigModule&) = delete;
    ConfigModule(ConfigModule&&) = delete;
    ConfigModule& operator=(ConfigModule&&) = delete;

    std::expected<AppConfig, ConfigError> load_or_create_config(const std::string& filepath);

    // Uses Open-Meteo Geocoding API
    std::expected<GeocodeResult, ConfigError> geocode_address(const std::string& address);

    // Save to disk atomically
    void save_config(const AppConfig& config, const std::string& filepath);

private:
    static size_t WriteCallback(void* contents, size_t size, size_t nmemb, void* userp);
};

} // namespace nuc_display::modules
