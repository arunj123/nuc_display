#pragma once

#include <expected>
#include <string>
#include <vector>

namespace nuc_display::core { class Renderer; }

namespace nuc_display::modules {

class TextRenderer;

enum class WeatherError {
    NetworkError,
    ParseError,
    InvalidData,
    IconNotFound
};

struct WeatherData {
    float temperature = 0.0f;
    float humidity = 0.0f;
    float wind_speed = 0.0f;
    float visibility = 0.0f;
    float feels_like = 0.0f;
    float uv_index = 0.0f;
    int weather_code = 0;
    std::string description;
    std::string icon_path;
    std::string city;
    std::string sunrise;
    std::string sunset;
};

class WeatherModule {
public:
    WeatherModule();
    ~WeatherModule();

    WeatherModule(const WeatherModule&) = delete;
    WeatherModule& operator=(const WeatherModule&) = delete;
    WeatherModule(WeatherModule&&) = delete;
    WeatherModule& operator=(WeatherModule&&) = delete;

    std::expected<WeatherData, WeatherError> fetch_current_weather(float lat, float lon, const std::string& location_name);

    // UI Helpers
    std::string get_weather_description(int code);
    std::string get_weather_icon_filename(int code);

    // Rendering
    void render(core::Renderer& renderer, TextRenderer& text_renderer, const WeatherData& data, double time_sec);

private:
    static size_t WriteCallback(void* contents, size_t size, size_t nmemb, void* userp);
};

} // namespace nuc_display::modules
