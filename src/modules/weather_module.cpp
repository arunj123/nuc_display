#include "weather_module.hpp"
#include "core/renderer.hpp"
#include "modules/text_renderer.hpp"
#include "utils/network_utils.hpp"
#include "utils/time_utils.hpp"

#include <chrono>
#include <cmath>
#include <curl/curl.h>
#include <iomanip>
#include <iostream>
#include <nlohmann/json.hpp>
#include <sstream>

namespace nuc_display::modules {

static std::vector<std::string> wrap_text(const std::string& text, size_t max_chars) {
    std::vector<std::string> lines;
    std::istringstream words(text);
    std::string word, current_line;
    while (words >> word) {
        if (current_line.length() + word.length() + 1 > max_chars && !current_line.empty()) {
            lines.push_back(current_line);
            current_line = word;
        } else {
            if (!current_line.empty()) current_line += " ";
            current_line += word;
        }
    }
    if (!current_line.empty()) lines.push_back(current_line);
    return lines;
}

template <typename T>
static T safe_get(const nlohmann::json& j, const std::string& key, T default_val) {
    if (j.contains(key) && !j[key].is_null()) {
        try {
            return j[key].get<T>();
        } catch (...) {
            return default_val;
        }
    }
    return default_val;
}

WeatherModule::WeatherModule() {}

WeatherModule::~WeatherModule() {}

size_t WeatherModule::WriteCallback(void* contents, size_t size, size_t nmemb, void* userp) {
    static_cast<std::string*>(userp)->append(static_cast<char*>(contents), size * nmemb);
    return size * nmemb;
}

std::expected<WeatherData, WeatherError> WeatherModule::fetch_current_weather(float lat, float lon, const std::string& location_name) {
    CURL* curl = curl_easy_init();
    if (!curl) return std::unexpected(WeatherError::NetworkError);

    std::string readBuffer;

    std::stringstream url;
    url << std::fixed << std::setprecision(6);
    url << "https://api.open-meteo.com/v1/forecast?latitude=" << lat
        << "&longitude=" << lon
        << "&current=temperature_2m,relative_humidity_2m,weather_code,wind_speed_10m,visibility,apparent_temperature,uv_index"
        << "&daily=sunrise,sunset&timezone=auto";

    utils::configure_curl_defaults(curl);
    curl_easy_setopt(curl, CURLOPT_URL, url.str().c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &readBuffer);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36");

    CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK) {
        std::cerr << "[WeatherModule] CURL Error: " << curl_easy_strerror(res) << "\n";
        return std::unexpected(WeatherError::NetworkError);
    }

    if (http_code != 200) {
        std::cerr << "[WeatherModule] HTTP error " << http_code << "\n";
        return std::unexpected(WeatherError::NetworkError);
    }

    try {
        auto json = nlohmann::json::parse(readBuffer);
        if (!json.contains("current") || !json["current"].is_object()) {
            return std::unexpected(WeatherError::ParseError);
        }
        const auto& current = json["current"];
        if (!current.contains("temperature_2m") || !current["temperature_2m"].is_number()) {
            return std::unexpected(WeatherError::ParseError);
        }

        const auto daily = (json.contains("daily") && json["daily"].is_object())
                               ? json["daily"]
                               : nlohmann::json::object();

        WeatherData data;
        data.temperature = current["temperature_2m"].get<float>();
        data.humidity    = safe_get<float>(current, "relative_humidity_2m", 0.0f);
        data.wind_speed  = safe_get<float>(current, "wind_speed_10m", 0.0f);
        data.visibility  = safe_get<float>(current, "visibility", 0.0f);
        data.feels_like  = safe_get<float>(current, "apparent_temperature", data.temperature);
        data.uv_index    = safe_get<float>(current, "uv_index", 0.0f);
        data.weather_code = safe_get<int>(current, "weather_code", 0);
        data.description = get_weather_description(data.weather_code);
        data.icon_path   = get_weather_icon_filename(data.weather_code);
        data.city        = location_name;

        if (daily.contains("sunrise") && daily["sunrise"].is_array() &&
            !daily["sunrise"].empty() && daily["sunrise"][0].is_string()) {
            std::string sr = daily["sunrise"][0].get<std::string>();
            if (sr.length() >= 5) data.sunrise = sr.substr(sr.length() - 5);
        }
        if (daily.contains("sunset") && daily["sunset"].is_array() &&
            !daily["sunset"].empty() && daily["sunset"][0].is_string()) {
            std::string ss = daily["sunset"][0].get<std::string>();
            if (ss.length() >= 5) data.sunset = ss.substr(ss.length() - 5);
        }

        return data;
    } catch (const nlohmann::json::exception& e) {
        std::cerr << "[WeatherModule] JSON Parse Error: " << e.what() << "\n";
        return std::unexpected(WeatherError::ParseError);
    }
}

std::string WeatherModule::get_weather_description(int code) {
    switch (code) {
        case 0:  return "Clear sky";
        case 1:  case 2: case 3: return "Mainly clear, partly cloudy, and overcast";
        case 45: case 48: return "Fog and depositing rime fog";
        case 51: case 53: case 55: return "Drizzle: Light, moderate, and dense intensity";
        case 56: case 57: return "Freezing Drizzle: Light and heavy intensity";
        case 61: case 63: case 65: return "Rain: Slight, moderate and heavy intensity";
        case 66: case 67: return "Freezing Rain: Light and heavy intensity";
        case 71: case 73: case 75: return "Snow fall: Slight, moderate, and heavy intensity";
        case 77: return "Snow grains";
        case 80: case 81: case 82: return "Rain showers: Slight, moderate, and violent";
        case 85: case 86: return "Snow showers slight and heavy";
        case 95: return "Thunderstorm: Slight or moderate";
        case 96: case 99: return "Thunderstorm with slight and heavy hail";
        default: return "Unknown";
    }
}

std::string WeatherModule::get_weather_icon_filename(int code) {
    switch (code) {
        case 0:  return "assets/weather/clear.png";
        case 1:  case 2: case 3: return "assets/weather/cloudy.png";
        case 45: case 48: return "assets/weather/fog.png";
        case 51: case 53: case 55: case 56: case 57: return "assets/weather/drizzle.png";
        case 61: case 63: case 65: case 66: case 67:
        case 80: case 81: case 82: return "assets/weather/rain.png";
        case 71: case 73: case 75: case 77:
        case 85: case 86: return "assets/weather/snow.png";
        case 95: case 96: case 99: return "assets/weather/storm.png";
        default: return "assets/weather/unknown.png";
    }
}

void WeatherModule::render(core::Renderer& renderer, TextRenderer& text_renderer, const WeatherData& data, double time_sec) {
    if (renderer.width() <= 0 || renderer.height() <= 0) return;

    float lx = 0.03f;
    float left_col_right = 0.39f;
    float left_w = left_col_right - lx;
    float sep_x = 0.405f;
    float aspect = static_cast<float>(renderer.width()) / renderer.height();

    // --- Draw Vertical Separator Line ---
    float sep_pts[] = { sep_x, 0.03f, sep_x, 0.97f };
    renderer.draw_line_strip(sep_pts, 4, 0.2f, 0.2f, 0.25f, 0.6f, 1.0f);

    // =========================================================
    // ROW 1: Time (left) & Temperature (right)
    // =========================================================
    auto now = std::chrono::system_clock::now();
    std::time_t now_c = std::chrono::system_clock::to_time_t(now);
    struct tm parts = utils::local_time_safe(now_c);

    char time_buf[8];
    snprintf(time_buf, sizeof(time_buf), "%02d:%02d", parts.tm_hour, parts.tm_min);
    text_renderer.set_pixel_size(0, 95);
    if (auto glyphs = text_renderer.shape_text(time_buf)) {
        renderer.draw_text(glyphs.value(), lx, 0.11f, 1.0f);
    }

    char temp_buf[24];
    snprintf(temp_buf, sizeof(temp_buf), "%.1f\xC2\xB0" "C", data.temperature);
    float temp_w = 0.0f;
    if (auto glyphs = text_renderer.shape_text(temp_buf)) {
        for (const auto& g : glyphs.value()) temp_w += g.advance / static_cast<float>(renderer.width());
        float temp_x = left_col_right - temp_w - 0.02f;
        renderer.draw_text(glyphs.value(), temp_x, 0.11f, 1.0f);
    }

    // =========================================================
    // ROW 2: Date & City (centered)
    // =========================================================
    char date_buf[160];
    char day_abbr[16], month_abbr[16];
    strftime(day_abbr, sizeof(day_abbr), "%a", &parts);
    strftime(month_abbr, sizeof(month_abbr), "%b", &parts);
    std::string uptime_str = utils::format_uptime(time_sec);
    snprintf(date_buf, sizeof(date_buf), "%s, %s %d | %s | Up: %s",
             day_abbr, month_abbr, parts.tm_mday, data.city.c_str(), uptime_str.c_str());
    text_renderer.set_pixel_size(0, 24);
    if (auto glyphs = text_renderer.shape_text(date_buf)) {
        float date_w = 0.0f;
        for (const auto& g : glyphs.value()) date_w += g.advance / static_cast<float>(renderer.width());
        float date_x = lx + (left_w - date_w) / 2.0f;
        renderer.draw_text(glyphs.value(), date_x, 0.16f, 1.0f, 0.6f, 0.6f, 0.6f, 1.0f);
    }

    // =========================================================
    // ROW 3: Weather Icon
    // =========================================================
    float icon_h = 0.40f;
    float icon_w = icon_h / aspect;
    float icon_x = lx + (left_w - icon_w) / 2.0f;

    bool is_night = false;
    int now_m = parts.tm_hour * 60 + parts.tm_min;
    int rise_m = utils::parse_time_to_minutes(data.sunrise);
    int set_m = utils::parse_time_to_minutes(data.sunset);
    if (rise_m >= 0 && set_m >= 0) {
        if (now_m < rise_m || now_m > set_m) is_night = true;
    }

    float shader_time = static_cast<float>(std::fmod(time_sec, 3600.0));
    renderer.draw_animated_weather(data.weather_code, icon_x, 0.17f, icon_w, icon_h, shader_time, is_night, data.wind_speed);

    // =========================================================
    // ROW 4: Description, Warnings, Tip
    // =========================================================
    float text_y = 0.58f;
    text_renderer.set_pixel_size(0, 26);
    auto desc_lines = wrap_text(data.description, 52);
    for (const auto& line : desc_lines) {
        if (auto glyphs = text_renderer.shape_text(line)) {
            renderer.draw_text(glyphs.value(), lx, text_y, 1.0f);
        }
        text_y += 0.035f;
    }

    text_renderer.set_pixel_size(0, 20);
    if (data.temperature < 3.0f && data.weather_code >= 51 && data.weather_code <= 86) {
        if (auto glyphs = text_renderer.shape_text("WARNING: Glatteis / Ice possible!")) {
            renderer.draw_text(glyphs.value(), lx, text_y, 1.0f, 1.0f, 0.4f, 0.2f, 1.0f);
            text_y += 0.030f;
        }
    } else if (data.uv_index >= 6.0f) {
        char uv_warn[64];
        snprintf(uv_warn, sizeof(uv_warn), "WARNING: High UV Index (%.1f)!", data.uv_index);
        if (auto glyphs = text_renderer.shape_text(uv_warn)) {
            renderer.draw_text(glyphs.value(), lx, text_y, 1.0f, 1.0f, 0.6f, 0.2f, 1.0f);
            text_y += 0.030f;
        }
    } else if (data.weather_code >= 95) {
        if (auto glyphs = text_renderer.shape_text("WARNING: Heavy Thunderstorms!")) {
            renderer.draw_text(glyphs.value(), lx, text_y, 1.0f, 0.8f, 0.3f, 0.8f, 1.0f);
            text_y += 0.030f;
        }
    }

    std::string recommendation = "Enjoy the weather!";
    switch (data.weather_code) {
        case 0: case 1: case 2:
            if (data.temperature < 15.0f) {
                recommendation = "Clear but chilly! Wear a jacket.";
            } else {
                recommendation = "Great day! Wear sunglasses.";
            }
            break;
        case 3: case 45: case 48: recommendation = "A bit gloomy. Light jacket."; break;
        case 51: case 53: case 55: case 56: case 57: recommendation = "Drizzling. Bring a light coat."; break;
        case 61: case 63: case 65: case 66: case 67: recommendation = "Raining! Don't forget your umbrella."; break;
        case 71: case 73: case 75: case 77: case 85: case 86: recommendation = "Snowing! Warm jacket & gloves."; break;
        case 80: case 81: case 82: recommendation = "Showers. Keep an umbrella handy."; break;
        case 95: case 96: case 99: recommendation = "Thunderstorms. Stay indoors."; break;
    }

    if (auto glyphs = text_renderer.shape_text("Tip: " + recommendation)) {
        renderer.draw_text(glyphs.value(), lx, text_y, 1.0f, 0.4f, 0.8f, 1.0f, 1.0f);
    }
    text_y += 0.045f;

    // =========================================================
    // ROW 5: Weather Metrics Grid
    // =========================================================
    text_renderer.set_pixel_size(0, 18);
    float col_1_x = lx;
    float col_2_x = lx + 0.20f;

    char wind_buf[32]; snprintf(wind_buf, sizeof(wind_buf), "Wind: %.1f km/h", data.wind_speed);
    if (auto glyphs = text_renderer.shape_text(wind_buf)) {
        renderer.draw_text(glyphs.value(), col_1_x, text_y, 1.0f, 0.5f, 0.5f, 0.5f, 1.0f);
    }
    char hum_buf[32]; snprintf(hum_buf, sizeof(hum_buf), "Humidity: %d%%", static_cast<int>(data.humidity));
    if (auto glyphs = text_renderer.shape_text(hum_buf)) {
        renderer.draw_text(glyphs.value(), col_2_x, text_y, 1.0f, 0.5f, 0.5f, 0.5f, 1.0f);
    }
    text_y += 0.03f;

    char vis_buf[32]; snprintf(vis_buf, sizeof(vis_buf), "Vis: %.1f km", data.visibility / 1000.0f);
    if (auto glyphs = text_renderer.shape_text(vis_buf)) {
        renderer.draw_text(glyphs.value(), col_1_x, text_y, 1.0f, 0.5f, 0.5f, 0.5f, 1.0f);
    }
    char app_buf[32]; snprintf(app_buf, sizeof(app_buf), "Feels: %.1f\xC2\xB0" "C", data.feels_like);
    if (auto glyphs = text_renderer.shape_text(app_buf)) {
        renderer.draw_text(glyphs.value(), col_2_x, text_y, 1.0f, 0.5f, 0.5f, 0.5f, 1.0f);
    }
    text_y += 0.03f;

    char uv_buf[32]; snprintf(uv_buf, sizeof(uv_buf), "UV Index: %.1f", data.uv_index);
    if (auto glyphs = text_renderer.shape_text(uv_buf)) {
        renderer.draw_text(glyphs.value(), col_1_x, text_y, 1.0f, 0.5f, 0.5f, 0.5f, 1.0f);
    }
    char sun_buf[64];
    snprintf(sun_buf, sizeof(sun_buf), "Rise %s | Set %s",
             data.sunrise.empty() ? "--:--" : data.sunrise.c_str(),
             data.sunset.empty() ? "--:--" : data.sunset.c_str());
    if (auto glyphs = text_renderer.shape_text(sun_buf)) {
        renderer.draw_text(glyphs.value(), col_2_x, text_y, 1.0f, 0.9f, 0.7f, 0.3f, 1.0f);
    }
}

} // namespace nuc_display::modules
