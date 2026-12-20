#include "config_module.hpp"
#include "utils/network_utils.hpp"

#include <curl/curl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <linux/input-event-codes.h>
#include <nlohmann/json.hpp>

namespace nuc_display::modules {

namespace {

template <typename T>
T safe_json_val(const nlohmann::json& j, const std::string& key, T default_val) {
    if (j.is_object() && j.contains(key) && !j[key].is_null()) {
        try {
            return j[key].get<T>();
        } catch (...) {
            return default_val;
        }
    }
    return default_val;
}

} // namespace

void to_json(nlohmann::json& j, const PlaylistItemConfig& p) {
    j = nlohmann::json{
        {"path", p.path},
        {"src_x", p.src_x},
        {"src_y", p.src_y},
        {"src_w", p.src_w},
        {"src_h", p.src_h}
    };
}

void from_json(const nlohmann::json& j, PlaylistItemConfig& p) {
    if (j.is_string()) {
        p.path = j.get<std::string>();
        p.src_x = 0.0f;
        p.src_y = 0.0f;
        p.src_w = 1.0f;
        p.src_h = 1.0f;
    } else if (j.is_object()) {
        p.path = safe_json_val<std::string>(j, "path", "");
        p.src_x = safe_json_val<float>(j, "src_x", 0.0f);
        p.src_y = safe_json_val<float>(j, "src_y", 0.0f);
        p.src_w = safe_json_val<float>(j, "src_w", 1.0f);
        p.src_h = safe_json_val<float>(j, "src_h", 1.0f);
    }
}

// --- Key Name <-> Code Mapping ---

namespace {

struct CanonicalKeyEntry {
    const char* name;
    uint16_t code;
};

constexpr CanonicalKeyEntry kCanonicalKeys[] = {
    // Letters
    {"a", KEY_A}, {"b", KEY_B}, {"c", KEY_C}, {"d", KEY_D}, {"e", KEY_E},
    {"f", KEY_F}, {"g", KEY_G}, {"h", KEY_H}, {"i", KEY_I}, {"j", KEY_J},
    {"k", KEY_K}, {"l", KEY_L}, {"m", KEY_M}, {"n", KEY_N}, {"o", KEY_O},
    {"p", KEY_P}, {"q", KEY_Q}, {"r", KEY_R}, {"s", KEY_S}, {"t", KEY_T},
    {"u", KEY_U}, {"v", KEY_V}, {"w", KEY_W}, {"x", KEY_X}, {"y", KEY_Y},
    {"z", KEY_Z},
    // Numbers
    {"0", KEY_0}, {"1", KEY_1}, {"2", KEY_2}, {"3", KEY_3}, {"4", KEY_4},
    {"5", KEY_5}, {"6", KEY_6}, {"7", KEY_7}, {"8", KEY_8}, {"9", KEY_9},
    // Navigation & Presentation
    {"up", KEY_UP}, {"down", KEY_DOWN}, {"left", KEY_LEFT}, {"right", KEY_RIGHT},
    {"space", KEY_SPACE}, {"enter", KEY_ENTER}, {"tab", KEY_TAB},
    {"esc", KEY_ESC}, {"backspace", KEY_BACKSPACE},
    {"home", KEY_HOME}, {"end", KEY_END},
    {"pageup", KEY_PAGEUP}, {"pagedown", KEY_PAGEDOWN},
    {"print_screen", KEY_SYSRQ},
    // Function keys
    {"f1", KEY_F1}, {"f2", KEY_F2}, {"f3", KEY_F3}, {"f4", KEY_F4},
    {"f5", KEY_F5}, {"f6", KEY_F6}, {"f7", KEY_F7}, {"f8", KEY_F8},
    {"f9", KEY_F9}, {"f10", KEY_F10}, {"f11", KEY_F11}, {"f12", KEY_F12},
    // Punctuation
    {"minus", KEY_MINUS}, {"equal", KEY_EQUAL},
    {"comma", KEY_COMMA}, {"dot", KEY_DOT}, {"slash", KEY_SLASH},
    // Camera & Media (Consumer Control)
    {"volume_up", KEY_VOLUMEUP},
    {"volume_down", KEY_VOLUMEDOWN},
    {"mute", KEY_MUTE},
    {"play_pause", KEY_PLAYPAUSE},
    {"next_track", KEY_NEXTSONG},
    {"prev_track", KEY_PREVIOUSSONG},
    {"browser_back", KEY_BACK},
    {"browser_forward", KEY_FORWARD},
    // Scrolling & Mouse (Wheel & Clicks)
    {"scroll_up", KEY_VIRTUAL_SCROLL_UP},
    {"scroll_down", KEY_VIRTUAL_SCROLL_DOWN},
    {"scroll_up_fast", KEY_VIRTUAL_SCROLL_UP_FAST},
    {"scroll_down_fast", KEY_VIRTUAL_SCROLL_DOWN_FAST},
    {"scroll_left", KEY_VIRTUAL_SCROLL_LEFT},
    {"scroll_right", KEY_VIRTUAL_SCROLL_RIGHT},
    {"mouse_left", BTN_LEFT},
    {"mouse_right", BTN_RIGHT},
    {"mouse_middle", BTN_MIDDLE},
    // Keyboard Shortcuts (Ctrl / Alt / Win)
    {"ctrl+c", static_cast<uint16_t>(KEY_MOD_CTRL | KEY_C)},
    {"ctrl+v", static_cast<uint16_t>(KEY_MOD_CTRL | KEY_V)},
    {"ctrl+x", static_cast<uint16_t>(KEY_MOD_CTRL | KEY_X)},
    {"ctrl+z", static_cast<uint16_t>(KEY_MOD_CTRL | KEY_Z)},
    {"ctrl+y", static_cast<uint16_t>(KEY_MOD_CTRL | KEY_Y)},
    {"ctrl+a", static_cast<uint16_t>(KEY_MOD_CTRL | KEY_A)},
    {"ctrl+s", static_cast<uint16_t>(KEY_MOD_CTRL | KEY_S)},
    {"ctrl+f", static_cast<uint16_t>(KEY_MOD_CTRL | KEY_F)},
    {"ctrl+equal", static_cast<uint16_t>(KEY_MOD_CTRL | KEY_EQUAL)},
    {"ctrl+minus", static_cast<uint16_t>(KEY_MOD_CTRL | KEY_MINUS)},
    {"ctrl+0", static_cast<uint16_t>(KEY_MOD_CTRL | KEY_0)},
    {"ctrl+t", static_cast<uint16_t>(KEY_MOD_CTRL | KEY_T)},
    {"ctrl+w", static_cast<uint16_t>(KEY_MOD_CTRL | KEY_W)},
    {"ctrl+shift+t", static_cast<uint16_t>(KEY_MOD_CTRL | KEY_MOD_SHIFT | KEY_T)},
    {"ctrl+tab", static_cast<uint16_t>(KEY_MOD_CTRL | KEY_TAB)},
    {"ctrl+shift+tab", static_cast<uint16_t>(KEY_MOD_CTRL | KEY_MOD_SHIFT | KEY_TAB)},
    {"alt+tab", static_cast<uint16_t>(KEY_MOD_ALT | KEY_TAB)},
    {"win+d", static_cast<uint16_t>(KEY_MOD_META | KEY_D)},
    {"win+l", static_cast<uint16_t>(KEY_MOD_META | KEY_L)},
    {"win+shift+s", static_cast<uint16_t>(KEY_MOD_META | KEY_MOD_SHIFT | KEY_S)},
};

std::string normalize_key_token(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char ch : raw) {
        if (ch == ' ' || ch == '\t') continue;
        if (ch >= 'A' && ch <= 'Z') {
            out.push_back(static_cast<char>(ch - 'A' + 'a'));
        } else {
            out.push_back(static_cast<char>(ch));
        }
    }
    return out;
}

const std::unordered_map<std::string, uint16_t>& get_key_name_lookup() {
    static const std::unordered_map<std::string, uint16_t> map = []() {
        std::unordered_map<std::string, uint16_t> m;
        for (const auto& entry : kCanonicalKeys) {
            m.emplace(entry.name, entry.code);
        }
        // Ergonomic aliases for hand-edited config.json / API clients
        m.emplace("escape", KEY_ESC);
        m.emplace("spacebar", KEY_SPACE);
        m.emplace("page_up", KEY_PAGEUP);
        m.emplace("page_down", KEY_PAGEDOWN);
        m.emplace("printscreen", KEY_SYSRQ);
        m.emplace("sysrq", KEY_SYSRQ);
        m.emplace("volumeup", KEY_VOLUMEUP);
        m.emplace("volumedown", KEY_VOLUMEDOWN);
        m.emplace("playpause", KEY_PLAYPAUSE);
        m.emplace("nextsong", KEY_NEXTSONG);
        m.emplace("previoussong", KEY_PREVIOUSSONG);
        m.emplace("prevsong", KEY_PREVIOUSSONG);
        m.emplace("previous_track", KEY_PREVIOUSSONG);
        m.emplace("back", KEY_BACK);
        m.emplace("forward", KEY_FORWARD);
        m.emplace("mouse_left_click", BTN_LEFT);
        m.emplace("mouse_right_click", BTN_RIGHT);
        m.emplace("mouse_middle_click", BTN_MIDDLE);
        m.emplace("ctrl+plus", static_cast<uint16_t>(KEY_MOD_CTRL | KEY_EQUAL));
        m.emplace("ctrl++", static_cast<uint16_t>(KEY_MOD_CTRL | KEY_EQUAL));
        m.emplace("ctrl+-", static_cast<uint16_t>(KEY_MOD_CTRL | KEY_MINUS));
        m.emplace("meta+d", static_cast<uint16_t>(KEY_MOD_META | KEY_D));
        m.emplace("super+d", static_cast<uint16_t>(KEY_MOD_META | KEY_D));
        m.emplace("meta+l", static_cast<uint16_t>(KEY_MOD_META | KEY_L));
        m.emplace("super+l", static_cast<uint16_t>(KEY_MOD_META | KEY_L));
        m.emplace("meta+shift+s", static_cast<uint16_t>(KEY_MOD_META | KEY_MOD_SHIFT | KEY_S));
        m.emplace("super+shift+s", static_cast<uint16_t>(KEY_MOD_META | KEY_MOD_SHIFT | KEY_S));
        return m;
    }();
    return map;
}

const std::unordered_map<uint16_t, std::string>& get_code_to_name_lookup() {
    static const std::unordered_map<uint16_t, std::string> rev = []() {
        std::unordered_map<uint16_t, std::string> r;
        for (const auto& entry : kCanonicalKeys) {
            r.emplace(entry.code, entry.name);
        }
        return r;
    }();
    return rev;
}

} // namespace

uint16_t key_name_to_code(const std::string& name) {
    if (name.empty()) return 0;
    const auto& map = get_key_name_lookup();
    auto it = map.find(normalize_key_token(name));
    return (it != map.end()) ? it->second : 0;
}

std::string key_code_to_name(uint16_t code) {
    const auto& rev = get_code_to_name_lookup();
    auto it = rev.find(code);
    return (it != rev.end()) ? it->second : "unknown";
}

bool is_valid_key_name(const std::string& name) {
    if (name.empty()) return false;
    return get_key_name_lookup().count(normalize_key_token(name)) > 0;
}

// --- ConfigModule ---

ConfigModule::ConfigModule() {}

ConfigModule::~ConfigModule() {}

size_t ConfigModule::WriteCallback(void* contents, size_t size, size_t nmemb, void* userp) {
    static_cast<std::string*>(userp)->append(static_cast<char*>(contents), size * nmemb);
    return size * nmemb;
}

std::expected<GeocodeResult, ConfigError> ConfigModule::geocode_address(const std::string& address) {
    CURL* curl = curl_easy_init();
    if (!curl) return std::unexpected(ConfigError::GeocodeNetworkError);

    std::string readBuffer;
    char* encoded_addr = curl_easy_escape(curl, address.c_str(), static_cast<int>(address.length()));
    if (!encoded_addr) {
        curl_easy_cleanup(curl);
        return std::unexpected(ConfigError::GeocodeNetworkError);
    }
    std::string url = "https://geocoding-api.open-meteo.com/v1/search?name=" + std::string(encoded_addr) + "&count=1&language=en&format=json";
    curl_free(encoded_addr);

    utils::configure_curl_defaults(curl);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Mozilla/5.0");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &readBuffer);

    std::cout << "Geocoding address: " << address << "...\n";
    CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK || http_code != 200) {
        if (res != CURLE_OK) {
            std::cerr << "Geocode CURL Error: " << curl_easy_strerror(res) << "\n";
        } else {
            std::cerr << "Geocode HTTP Error: " << http_code << "\n";
        }
        return std::unexpected(ConfigError::GeocodeNetworkError);
    }

    try {
        auto json = nlohmann::json::parse(readBuffer);
        if (json.contains("results") && json["results"].is_array() && !json["results"].empty()) {
            const auto& first = json["results"][0];
            if (!first.is_object() ||
                !first.contains("latitude") || !first["latitude"].is_number() ||
                !first.contains("longitude") || !first["longitude"].is_number()) {
                return std::unexpected(ConfigError::GeocodeParseError);
            }

            GeocodeResult result;
            result.lat = first["latitude"].get<float>();
            result.lon = first["longitude"].get<float>();

            std::string name = safe_json_val<std::string>(first, "name", "");
            std::string admin;
            if (first.contains("admin4") && first["admin4"].is_string()) admin = first["admin4"].get<std::string>();
            else if (first.contains("admin3") && first["admin3"].is_string()) admin = first["admin3"].get<std::string>();
            else if (first.contains("admin2") && first["admin2"].is_string()) admin = first["admin2"].get<std::string>();

            if (!admin.empty() && admin != name) {
                result.resolved_name = name + ", " + admin;
            } else {
                result.resolved_name = name;
            }

            std::cout << "Resolved to " << result.resolved_name << " (Lat: " << result.lat << ", Lon: " << result.lon << ")\n";
            return result;
        } else {
            std::cerr << "Geocode returned no results for: " << address << "\n";
            return std::unexpected(ConfigError::GeocodeParseError);
        }
    } catch (const std::exception& e) {
        std::cerr << "Geocode JSON Parse Error: " << e.what() << "\n";
        return std::unexpected(ConfigError::GeocodeParseError);
    }
}

void ConfigModule::save_config(const AppConfig& config, const std::string& filepath) {
    nlohmann::json j;

    j["location"]["name"] = config.location.name;
    j["location"]["lat"] = config.location.lat;
    j["location"]["lon"] = config.location.lon;

    // Global keys
    nlohmann::json gk = nlohmann::json::object();
    if (config.global_keys.hide_videos) {
        gk["hide_videos"] = key_code_to_name(*config.global_keys.hide_videos);
    }
    j["global_keys"] = gk;

    // Stock keys
    nlohmann::json sk = nlohmann::json::object();
    if (config.stock_keys.next_stock) sk["next_stock"] = key_code_to_name(*config.stock_keys.next_stock);
    if (config.stock_keys.prev_stock) sk["prev_stock"] = key_code_to_name(*config.stock_keys.prev_stock);
    if (config.stock_keys.next_chart) sk["next_chart"] = key_code_to_name(*config.stock_keys.next_chart);
    if (config.stock_keys.prev_chart) sk["prev_chart"] = key_code_to_name(*config.stock_keys.prev_chart);
    if (!sk.empty()) j["stock_keys"] = sk;

    nlohmann::json stocks = nlohmann::json::array();
    for (const auto& s : config.stocks) {
        nlohmann::json sj;
        sj["symbol"] = s.symbol;
        sj["name"] = s.name;
        sj["currency_symbol"] = s.currency_symbol;
        stocks.push_back(sj);
    }
    j["stocks"] = stocks;

    nlohmann::json videos = nlohmann::json::array();
    for (const auto& v : config.videos) {
        nlohmann::json vj;
        vj["enabled"] = v.enabled;
        vj["audio_enabled"] = v.audio_enabled;
        vj["audio_device"] = v.audio_device;
        vj["playlists"] = v.playlists;
        vj["x"] = v.x;
        vj["y"] = v.y;
        vj["w"] = v.w;
        vj["h"] = v.h;
        vj["start_trigger"] = v.start_trigger_name;

        nlohmann::json keys_j = nlohmann::json::object();
        if (v.keys.next) keys_j["next"] = key_code_to_name(*v.keys.next);
        if (v.keys.prev) keys_j["prev"] = key_code_to_name(*v.keys.prev);
        if (v.keys.skip_forward) keys_j["skip_forward"] = key_code_to_name(*v.keys.skip_forward);
        if (v.keys.skip_backward) keys_j["skip_backward"] = key_code_to_name(*v.keys.skip_backward);
        if (!keys_j.empty()) vj["keys"] = keys_j;

        videos.push_back(vj);
    }
    j["videos"] = videos;

    // Cameras
    nlohmann::json cameras = nlohmann::json::array();
    for (const auto& c : config.cameras) {
        nlohmann::json cj;
        cj["enabled"] = c.enabled;
        cj["device"] = c.device;
        cj["width"] = c.width;
        cj["height"] = c.height;
        cj["fps"] = c.fps;
        cj["pixel_format"] = c.pixel_format;
        cj["x"] = c.x; cj["y"] = c.y; cj["w"] = c.w; cj["h"] = c.h;
        cj["src_x"] = c.src_x; cj["src_y"] = c.src_y; cj["src_w"] = c.src_w; cj["src_h"] = c.src_h;
        cameras.push_back(cj);
    }
    j["cameras"] = cameras;

    // Layout
    nlohmann::json layout_arr = nlohmann::json::array();
    for (const auto& entry : config.layout) {
        nlohmann::json lj;
        switch (entry.type) {
            case LayoutType::Weather: lj["type"] = "weather"; break;
            case LayoutType::Stocks:  lj["type"] = "stocks"; break;
            case LayoutType::News:    lj["type"] = "news"; break;
            case LayoutType::Video:
                lj["type"] = "video";
                lj["video_index"] = entry.video_index;
                break;
            case LayoutType::Camera:
                lj["type"] = "camera";
                lj["camera_index"] = entry.camera_index;
                break;
        }
        layout_arr.push_back(lj);
    }
    j["layout"] = layout_arr;

    nlohmann::json ps;
    ps["enabled"] = config.power_save.enabled;
    ps["start_time"] = config.power_save.start_time;
    ps["end_time"] = config.power_save.end_time;
    j["power_save"] = ps;

    nlohmann::json ns;
    ns["enabled"] = config.news.enabled;
    ns["sources"] = config.news.sources;
    j["news"] = ns;

    std::string tmp_path = filepath + ".tmp";
    std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
    if (out.is_open()) {
        out << j.dump(4);
        out.flush();
        bool ok = out.good();
        out.close();
        if (ok) {
            std::error_code ec;
            std::filesystem::rename(tmp_path, filepath, ec);
            if (ec) {
                std::cerr << "[Config] Failed to atomically replace " << filepath << ": " << ec.message() << "\n";
                std::filesystem::remove(tmp_path, ec);
            }
        } else {
            std::error_code ec;
            std::filesystem::remove(tmp_path, ec);
        }
    }
}

std::expected<AppConfig, ConfigError> ConfigModule::load_or_create_config(const std::string& filepath) {
    AppConfig config;
    bool needs_save = false;

    std::ifstream in(filepath);
    if (!in.is_open()) {
        std::cout << "Config not found at " << filepath << ". Generating default config.\n";
        config.location.name = "Hasenbuck, Nürnberg";
        config.location.lat = 49.4248f;
        config.location.lon = 11.0897f;

        config.stocks = {
            {"^IXIC", "NASDAQ", "$"},
            {"^GSPC", "S&P 500", "$"},
            {"^NSEI", "NIFTY 50", "₹"},
            {"^BSESN", "BSE SENSEX", "₹"},
            {"APC.F", "Apple", "€"},
            {"MSF.F", "Microsoft", "€"},
            {"NVD.F", "Nvidia", "€"},
            {"AMZ.F", "Amazon", "€"},
            {"FB2A.F", "Meta", "€"},
            {"ABEA.F", "Alphabet", "€"},
            {"TL0.F", "Tesla", "€"}
        };

        VideoConfig v;
        v.enabled = true;
        v.audio_enabled = false;
        v.audio_device = "default";
        v.playlists = {"tests/sample.mp4"};
        v.x = 0.70f; v.y = 0.03f; v.w = 0.25f; v.h = 0.20f;
        config.videos.push_back(v);

        config.global_keys.hide_videos = key_name_to_code("v");

        config.layout = {
            {LayoutType::Weather, -1, -1},
            {LayoutType::Stocks, -1, -1},
            {LayoutType::News, -1, -1},
            {LayoutType::Video, 0, -1}
        };

        config.power_save.enabled = true;
        config.power_save.start_time = "23:00";
        config.power_save.end_time = "07:00";

        config.news.enabled = true;
        config.news.sources = {
            "https://news.google.com/rss/search?q=stock+market&hl=en-US&gl=US&ceid=US:en",
            "http://feeds.bbci.co.uk/news/rss.xml"
        };

        needs_save = true;
    } else {
        try {
            nlohmann::json j;
            in >> j;

            if (j.contains("location") && j["location"].is_object()) {
                const auto& loc = j["location"];
                config.location.name = safe_json_val<std::string>(loc, "name", "Hasenbuck, Nürnberg");
                config.location.lat = safe_json_val<float>(loc, "lat", 49.4248f);
                config.location.lon = safe_json_val<float>(loc, "lon", 11.0897f);
            } else {
                config.location.name = "Hasenbuck, Nürnberg";
                config.location.lat = 49.4248f;
                config.location.lon = 11.0897f;
            }

            if (j.contains("stocks") && j["stocks"].is_array()) {
                for (const auto& item : j["stocks"]) {
                    if (!item.is_object()) continue;
                    StockConfig s;
                    s.symbol = safe_json_val<std::string>(item, "symbol", "");
                    s.name = safe_json_val<std::string>(item, "name", "");
                    s.currency_symbol = safe_json_val<std::string>(item, "currency_symbol", "$");
                    if (!s.symbol.empty()) {
                        config.stocks.push_back(s);
                    }
                }
            } else {
                needs_save = true;
            }

            if (j.contains("power_save") && j["power_save"].is_object()) {
                const auto& ps = j["power_save"];
                config.power_save.enabled = safe_json_val<bool>(ps, "enabled", false);
                config.power_save.start_time = safe_json_val<std::string>(ps, "start_time", "23:00");
                config.power_save.end_time = safe_json_val<std::string>(ps, "end_time", "07:00");
            }

            if (j.contains("news") && j["news"].is_object()) {
                const auto& ns = j["news"];
                config.news.enabled = safe_json_val<bool>(ns, "enabled", true);
                if (ns.contains("sources") && ns["sources"].is_array()) {
                    for (const auto& item : ns["sources"]) {
                        if (item.is_string()) {
                            config.news.sources.push_back(item.get<std::string>());
                        }
                    }
                }
            } else {
                config.news.enabled = true;
                config.news.sources = {
                    "https://news.google.com/rss/search?q=stock+market&hl=en-US&gl=US&ceid=US:en",
                    "http://feeds.bbci.co.uk/news/rss.xml"
                };
                needs_save = true;
            }

            if (j.contains("global_keys") && j["global_keys"].is_object()) {
                const auto& gk = j["global_keys"];
                if (gk.contains("hide_videos") && gk["hide_videos"].is_string()) {
                    std::string key_name = gk["hide_videos"].get<std::string>();
                    if (!key_name.empty()) {
                        uint16_t code = key_name_to_code(key_name);
                        if (code > 0) {
                            config.global_keys.hide_videos = code;
                        } else {
                            std::cerr << "[Config] Warning: Unknown key name '" << key_name << "' for hide_videos.\n";
                        }
                    }
                }
            }

            auto parse_optional_key = [](const nlohmann::json& parent, const std::string& field, const std::string& ctx) -> std::optional<uint16_t> {
                if (parent.contains(field) && parent[field].is_string()) {
                    std::string name = parent[field].get<std::string>();
                    if (name.empty()) return std::nullopt;
                    uint16_t code = key_name_to_code(name);
                    if (code > 0) return code;
                    std::cerr << "[Config] Warning: Unknown key name '" << name << "' for " << ctx << ".\n";
                }
                return std::nullopt;
            };

            if (j.contains("stock_keys") && j["stock_keys"].is_object()) {
                const auto& sk = j["stock_keys"];
                config.stock_keys.next_stock = parse_optional_key(sk, "next_stock", "stock_keys.next_stock");
                config.stock_keys.prev_stock = parse_optional_key(sk, "prev_stock", "stock_keys.prev_stock");
                config.stock_keys.next_chart = parse_optional_key(sk, "next_chart", "stock_keys.next_chart");
                config.stock_keys.prev_chart = parse_optional_key(sk, "prev_chart", "stock_keys.prev_chart");
            }

            auto parse_video = [&parse_optional_key](const nlohmann::json& video_json) {
                VideoConfig v;
                v.enabled = safe_json_val<bool>(video_json, "enabled", true);
                v.audio_enabled = safe_json_val<bool>(video_json, "audio_enabled", false);
                v.audio_device = safe_json_val<std::string>(video_json, "audio_device", "default");

                if (video_json.contains("playlists") && video_json["playlists"].is_array()) {
                    for (const auto& item : video_json["playlists"]) {
                        PlaylistItemConfig p = item;
                        v.playlists.push_back(p);
                    }
                }

                v.x = safe_json_val<float>(video_json, "x", 0.0f);
                v.y = safe_json_val<float>(video_json, "y", 0.0f);
                v.w = safe_json_val<float>(video_json, "w", 1.0f);
                v.h = safe_json_val<float>(video_json, "h", 1.0f);

                v.start_trigger_name = safe_json_val<std::string>(video_json, "start_trigger", "auto");
                if (v.start_trigger_name.empty() || normalize_key_token(v.start_trigger_name) == "auto") {
                    v.start_trigger_name = "auto";
                }
                if (v.start_trigger_name != "auto") {
                    uint16_t code = key_name_to_code(v.start_trigger_name);
                    if (code > 0) {
                        v.start_trigger_key = code;
                        v.start_trigger_name = key_code_to_name(code);
                    } else {
                        std::cerr << "[Config] Warning: Unknown start_trigger key '" << v.start_trigger_name << "'. Defaulting to auto.\n";
                        v.start_trigger_name = "auto";
                        v.start_trigger_key = 0;
                    }
                }

                if (video_json.contains("keys") && video_json["keys"].is_object()) {
                    const auto& keys_json = video_json["keys"];
                    v.keys.next = parse_optional_key(keys_json, "next", "keys.next");
                    v.keys.prev = parse_optional_key(keys_json, "prev", "keys.prev");
                    v.keys.skip_forward = parse_optional_key(keys_json, "skip_forward", "keys.skip_forward");
                    v.keys.skip_backward = parse_optional_key(keys_json, "skip_backward", "keys.skip_backward");
                }

                return v;
            };

            if (j.contains("videos") && j["videos"].is_array()) {
                for (const auto& v_json : j["videos"]) {
                    if (v_json.is_object()) config.videos.push_back(parse_video(v_json));
                }
            } else if (j.contains("video") && j["video"].is_object()) {
                config.videos.push_back(parse_video(j["video"]));
            } else {
                VideoConfig v;
                v.enabled = true;
                v.audio_enabled = false;
                v.playlists = {"tests/sample.mp4"};
                v.x = 0.70f; v.y = 0.03f; v.w = 0.25f; v.h = 0.20f;
                config.videos.push_back(v);
                needs_save = true;
            }

            if (j.contains("cameras") && j["cameras"].is_array()) {
                for (const auto& c_json : j["cameras"]) {
                    if (!c_json.is_object()) continue;
                    CameraConfig cam;
                    cam.enabled = safe_json_val<bool>(c_json, "enabled", true);
                    cam.device = safe_json_val<std::string>(c_json, "device", "");
                    cam.width = safe_json_val<int>(c_json, "width", 640);
                    cam.height = safe_json_val<int>(c_json, "height", 480);
                    cam.fps = safe_json_val<int>(c_json, "fps", 30);
                    cam.pixel_format = safe_json_val<std::string>(c_json, "pixel_format", "MJPG");
                    cam.x = safe_json_val<float>(c_json, "x", 0.0f);
                    cam.y = safe_json_val<float>(c_json, "y", 0.0f);
                    cam.w = safe_json_val<float>(c_json, "w", 1.0f);
                    cam.h = safe_json_val<float>(c_json, "h", 1.0f);
                    cam.src_x = safe_json_val<float>(c_json, "src_x", 0.0f);
                    cam.src_y = safe_json_val<float>(c_json, "src_y", 0.0f);
                    cam.src_w = safe_json_val<float>(c_json, "src_w", 1.0f);
                    cam.src_h = safe_json_val<float>(c_json, "src_h", 1.0f);
                    config.cameras.push_back(cam);
                }
            }

            if (j.contains("layout") && j["layout"].is_array()) {
                for (const auto& entry : j["layout"]) {
                    if (!entry.is_object() || !entry.contains("type") || !entry["type"].is_string()) continue;
                    std::string type_str = entry["type"].get<std::string>();
                    LayoutEntry le;
                    if (type_str == "weather") {
                        le.type = LayoutType::Weather;
                    } else if (type_str == "stocks") {
                        le.type = LayoutType::Stocks;
                    } else if (type_str == "news") {
                        le.type = LayoutType::News;
                    } else if (type_str == "video") {
                        le.type = LayoutType::Video;
                        le.video_index = safe_json_val<int>(entry, "video_index", 0);
                    } else if (type_str == "camera") {
                        le.type = LayoutType::Camera;
                        le.camera_index = safe_json_val<int>(entry, "camera_index", 0);
                    } else {
                        std::cerr << "[Config] Warning: Unknown layout type '" << type_str << "'. Skipping.\n";
                        continue;
                    }
                    config.layout.push_back(le);
                }
            }

            if (config.layout.empty()) {
                config.layout.push_back({LayoutType::Weather, -1, -1});
                config.layout.push_back({LayoutType::Stocks, -1, -1});
                config.layout.push_back({LayoutType::News, -1, -1});
                for (int i = 0; i < static_cast<int>(config.videos.size()); ++i) {
                    config.layout.push_back({LayoutType::Video, i, -1});
                }
                for (int i = 0; i < static_cast<int>(config.cameras.size()); ++i) {
                    config.layout.push_back({LayoutType::Camera, -1, i});
                }
            }
        } catch (const nlohmann::json::parse_error& e) {
            std::cerr << "Config Parse Error: " << e.what() << "\n";
            return std::unexpected(ConfigError::ParseError);
        } catch (const std::exception& e) {
            std::cerr << "Config Parse Error: " << e.what() << "\n";
            return std::unexpected(ConfigError::ParseError);
        }
    }

    if (needs_save) {
        save_config(config, filepath);
    }

    return config;
}

} // namespace nuc_display::modules
