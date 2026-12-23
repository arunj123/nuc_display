#include <gtest/gtest.h>
#include <gmock/gmock.h>
#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include "modules/image_loader.hpp"
#include "modules/text_renderer.hpp"

// Global test environment: ensures curl is initialized before any module tests
class CurlEnvironment : public ::testing::Environment {
public:
    void SetUp() override { curl_global_init(CURL_GLOBAL_ALL); }
    void TearDown() override { curl_global_cleanup(); }
};
static auto* const curl_env = ::testing::AddGlobalTestEnvironment(new CurlEnvironment);

using namespace nuc_display::modules;

#include <fstream>

TEST(ImageLoaderTest, UnsupportedFormat) {
    std::ofstream out("dummy.txt");
    out << "Not an image";
    out.close();

    ImageLoader loader;
    auto result = loader.load("dummy.txt");
    EXPECT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), MediaError::UnsupportedFormat);
    
    std::remove("dummy.txt");
}

TEST(ImageLoaderTest, FileNotFound) {
    ImageLoader loader;
    auto result = loader.load("nonexistent_image.jpg");
    EXPECT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), MediaError::FileNotFound);
}

TEST(TextRendererTest, Initialization) {
    // This might fail if FreeType isn't available in the environment,
    // but the constructor should at least run.
    TextRenderer renderer;
}

TEST(TextRendererTest, ShapeEmptyText) {
    TextRenderer renderer;
    // Note: This requires a font to be loaded to actually work.
    // So we just check that it handles missing font gracefully.
    auto result = renderer.shape_text("Hello");
    EXPECT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), MediaError::InternalError);
}

#include "modules/weather_module.hpp"

TEST(WeatherModuleTest, DescriptionAndIconMapping) {
    WeatherModule module;
    EXPECT_EQ(module.get_weather_description(0), "Clear sky");
    EXPECT_EQ(module.get_weather_icon_filename(0), "assets/weather/clear.png");
    
    // Check Storms
    EXPECT_EQ(module.get_weather_description(95), "Thunderstorm: Slight or moderate");
    EXPECT_EQ(module.get_weather_icon_filename(95), "assets/weather/storm.png");
    
    // Check Rain
    EXPECT_EQ(module.get_weather_description(65), "Rain: Slight, moderate and heavy intensity");
    EXPECT_EQ(module.get_weather_icon_filename(65), "assets/weather/rain.png");
    
    // Check Snow
    EXPECT_EQ(module.get_weather_description(71), "Snow fall: Slight, moderate, and heavy intensity");
    EXPECT_EQ(module.get_weather_icon_filename(71), "assets/weather/snow.png");

    EXPECT_EQ(module.get_weather_description(999), "Unknown");
    EXPECT_EQ(module.get_weather_icon_filename(999), "assets/weather/unknown.png");
}

TEST(WeatherModuleTest, NullValueHandlingInJson) {
    // Simulated JSON string with null values for uv_index, visibility, and apparent_temperature
    std::string mock_json = R"({
        "current": {
            "temperature_2m": 22.5,
            "relative_humidity_2m": 55.0,
            "weather_code": 1,
            "wind_speed_10m": 12.3,
            "visibility": null,
            "apparent_temperature": null,
            "uv_index": null
        },
        "daily": {
            "sunrise": [null],
            "sunset": ["2026-07-26T21:05"]
        }
    })";

    auto json = nlohmann::json::parse(mock_json);
    EXPECT_TRUE(json.contains("current"));
    EXPECT_FALSE(json["current"].is_null());

    auto current = json["current"];
    EXPECT_TRUE(current["uv_index"].is_null());
    EXPECT_TRUE(current["visibility"].is_null());
}

#include "modules/stock_module.hpp"

TEST(StockModuleTest, InvalidSymbolHandled) {
    StockModule module;
    // Test that fetching/parsing an invalid symbol gracefully fails and doesn't crash
    module.add_symbol("INVALID_SYMBOL_ABC_123", "Invalid");
    module.update_all_data();
    
    // Check that we don't have crash and state is still valid
    SUCCEED();
}

#include "modules/config_module.hpp"
#include <nlohmann/json.hpp>

class ConfigModuleTest : public ::testing::Test {
protected:
    void SetUp() override {
        test_file_ = "test_config_" + std::to_string(std::rand()) + ".json";
    }

    void TearDown() override {
        std::remove(test_file_.c_str());
    }

    std::string test_file_;
};

TEST_F(ConfigModuleTest, CreateDefaultWhenFileMissing) {
    ConfigModule config;
    auto result = config.load_or_create_config(test_file_);
    ASSERT_TRUE(result.has_value());
    
    // Video config defaults Check
    ASSERT_FALSE(result->videos.empty());
    EXPECT_TRUE(result->videos[0].enabled);
    EXPECT_FALSE(result->videos[0].audio_enabled);
    EXPECT_EQ(result->videos[0].playlists[0], "tests/sample.mp4");
    EXPECT_FLOAT_EQ(result->videos[0].x, 0.70f);
}

TEST_F(ConfigModuleTest, ParseValidConfig) {
    nlohmann::json j = {
        {"location", {{"name", "London"}, {"lat", 51.5}, {"lon", -0.1}}},
        {"stocks", {{{"symbol", "AAPL"}, {"name", "Apple"}, {"currency_symbol", "$"}},
                    {{"symbol", "GOOG"}, {"name", "Alphabet"}, {"currency_symbol", "$"}}}},
        {"video", {
            {"enabled", false},
            {"audio_enabled", true},
            {"playlists", {"custom_video1.mp4", "custom_video2.mp4"}},
            {"x", 0.1f}, {"y", 0.2f}, {"w", 0.3f}, {"h", 0.4f}
        }}
    };
    std::ofstream out(test_file_);
    out << j.dump();
    out.close();

    ConfigModule config;
    auto result = config.load_or_create_config(test_file_);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->location.name, "London");
    EXPECT_EQ(result->stocks.size(), 2);
    ASSERT_FALSE(result->videos.empty());
    EXPECT_FALSE(result->videos[0].enabled);
    EXPECT_TRUE(result->videos[0].audio_enabled);
    EXPECT_EQ(result->videos[0].playlists.size(), 2);
    EXPECT_EQ(result->videos[0].playlists[0], "custom_video1.mp4");
    EXPECT_EQ(result->videos[0].playlists[1], "custom_video2.mp4");
    EXPECT_FLOAT_EQ(result->videos[0].x, 0.1f);
}

TEST_F(ConfigModuleTest, ParsePlaylistWithCrops) {
    nlohmann::json j = {
        {"location", {{"name", "Munich"}, {"lat", 48.1}, {"lon", 11.5}}},
        {"video", {
            {"playlists", {
                {{"path", "video1.mp4"}, {"src_x", 0.1f}, {"src_y", 0.2f}, {"src_w", 0.7f}, {"src_h", 0.8f}},
                "video2_compatibility.mp4"
            }}
        }}
    };
    std::ofstream out(test_file_);
    out << j.dump();
    out.close();

    ConfigModule config;
    auto result = config.load_or_create_config(test_file_);
    ASSERT_TRUE(result.has_value());
    ASSERT_FALSE(result->videos.empty());
    const auto& playlists = result->videos[0].playlists;
    ASSERT_EQ(playlists.size(), 2);
    
    // First playlist item (object format)
    EXPECT_EQ(playlists[0].path, "video1.mp4");
    EXPECT_FLOAT_EQ(playlists[0].src_x, 0.1f);
    EXPECT_FLOAT_EQ(playlists[0].src_y, 0.2f);
    EXPECT_FLOAT_EQ(playlists[0].src_w, 0.7f);
    EXPECT_FLOAT_EQ(playlists[0].src_h, 0.8f);

    // Second playlist item (string fallback compatibility format)
    EXPECT_EQ(playlists[1].path, "video2_compatibility.mp4");
    EXPECT_FLOAT_EQ(playlists[1].src_x, 0.0f);
    EXPECT_FLOAT_EQ(playlists[1].src_y, 0.0f);
    EXPECT_FLOAT_EQ(playlists[1].src_w, 1.0f);
    EXPECT_FLOAT_EQ(playlists[1].src_h, 1.0f);
}

TEST_F(ConfigModuleTest, HandleCorruptedJson) {
    std::ofstream out(test_file_);
    out << "{ invalid_json: ";
    out.close();

    ConfigModule config;
    auto result = config.load_or_create_config(test_file_);
    EXPECT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ConfigError::ParseError);
}

TEST_F(ConfigModuleTest, HandleMissingVideoNode) {
    nlohmann::json j = {
        {"location", {{"name", "London"}, {"lat", 51.5}, {"lon", -0.1}}},
        {"stocks", nlohmann::json::array()}
    };
    std::ofstream out(test_file_);
    out << j.dump();
    out.close();

    ConfigModule config;
    auto result = config.load_or_create_config(test_file_);
    ASSERT_TRUE(result.has_value());
    // Should fallback to default video config and save
    ASSERT_FALSE(result->videos.empty());
    EXPECT_TRUE(result->videos[0].enabled);
    EXPECT_EQ(result->videos[0].playlists[0], "tests/sample.mp4");
}

#include "modules/config_validator.hpp"

TEST(ConfigValidatorTest, ValidConfigPasses) {
    AppConfig config;
    config.location = {"Test", 0.0f, 0.0f};
    config.stocks.push_back({"AAPL", "Apple", "$"});
    config.global_keys.hide_videos = 35; // KEY_H
    
    VideoConfig v1;
    v1.enabled = true;
    v1.playlists = {"file.mp4"};
    v1.start_trigger_key = 16; // KEY_Q
    v1.keys.next = 106; // KEY_RIGHT
    config.videos.push_back(v1);

    auto errors = ConfigValidator::validate(config);
    EXPECT_TRUE(errors.empty());
}

TEST(ConfigValidatorTest, DuplicateKeyDetected) {
    AppConfig config;
    config.location = {"Test", 0.0f, 0.0f};
    config.stocks.push_back({"AAPL", "Apple", "$"});
    config.global_keys.hide_videos = 35; // KEY_H
    
    VideoConfig v1;
    v1.enabled = true;
    v1.playlists = {"file.mp4"};
    v1.start_trigger_key = 35; // Duplicate with global_keys!
    config.videos.push_back(v1);

    auto errors = ConfigValidator::validate(config);
    ASSERT_EQ(errors.size(), 1);
    EXPECT_NE(errors[0].find("Duplicate key binding"), std::string::npos);
}

TEST(ConfigValidatorTest, MissingPlaylist) {
    AppConfig config;
    config.location = {"Test", 0.0f, 0.0f};
    config.stocks.push_back({"AAPL", "Apple", "$"});
    
    VideoConfig v1;
    v1.enabled = true;
    v1.playlists.clear(); // Empty playlist!
    config.videos.push_back(v1);

    auto errors = ConfigValidator::validate(config);
    ASSERT_EQ(errors.size(), 1);
    EXPECT_NE(errors[0].find("has no playlists"), std::string::npos);
}

TEST(ConfigValidatorTest, OutOfRangeCoordinates) {
    AppConfig config;
    config.location = {"Test", 0.0f, 0.0f};
    config.stocks.push_back({"AAPL", "Apple", "$"});
    
    VideoConfig v1;
    v1.enabled = true;
    v1.playlists = {"file.mp4"};
    v1.x = 1.5f; // Invalid!
    config.videos.push_back(v1);

    auto errors = ConfigValidator::validate(config);
    ASSERT_EQ(errors.size(), 1);
    EXPECT_NE(errors[0].find("out of range"), std::string::npos);
}

// --- Stock Key Binding Tests ---

TEST_F(ConfigModuleTest, ParseStockKeys) {
    nlohmann::json j = {
        {"location", {{"name", "London"}, {"lat", 51.5}, {"lon", -0.1}}},
        {"stocks", {{{"symbol", "AAPL"}, {"name", "Apple"}, {"currency_symbol", "$"}}}},
        {"stock_keys", {
            {"next_stock", "dot"},
            {"prev_stock", "comma"},
            {"next_chart", "equal"},
            {"prev_chart", "minus"}
        }},
        {"videos", nlohmann::json::array()}
    };
    std::ofstream out(test_file_);
    out << j.dump();
    out.close();

    ConfigModule config;
    auto result = config.load_or_create_config(test_file_);
    ASSERT_TRUE(result.has_value());
    EXPECT_TRUE(result->stock_keys.next_stock.has_value());
    EXPECT_TRUE(result->stock_keys.prev_stock.has_value());
    EXPECT_TRUE(result->stock_keys.next_chart.has_value());
    EXPECT_TRUE(result->stock_keys.prev_chart.has_value());
    // All four keys should be distinct
    EXPECT_NE(*result->stock_keys.next_stock, *result->stock_keys.prev_stock);
    EXPECT_NE(*result->stock_keys.next_chart, *result->stock_keys.prev_chart);
}

TEST_F(ConfigModuleTest, ParsePowerSaveConfig) {
    nlohmann::json j = {
        {"location", {{"name", "London"}, {"lat", 51.5}, {"lon", -0.1}}},
        {"stocks", nlohmann::json::array()},
        {"videos", nlohmann::json::array()},
        {"power_save", {
            {"enabled", true},
            {"start_time", "22:15"},
            {"end_time", "06:45"}
        }}
    };
    std::ofstream out(test_file_);
    out << j.dump();
    out.close();

    ConfigModule config;
    auto result = config.load_or_create_config(test_file_);
    ASSERT_TRUE(result.has_value());
    EXPECT_TRUE(result->power_save.enabled);
    EXPECT_EQ(result->power_save.start_time, "22:15");
    EXPECT_EQ(result->power_save.end_time, "06:45");
}


TEST(ConfigValidatorTest, StockKeyDuplicateWithGlobal) {
    AppConfig config;
    config.location = {"Test", 0.0f, 0.0f};
    config.stocks.push_back({"AAPL", "Apple", "$"});
    config.global_keys.hide_videos = 47; // KEY_V
    config.stock_keys.next_stock = 47;   // Duplicate with global!

    auto errors = ConfigValidator::validate(config);
    ASSERT_GE(errors.size(), 1u);
    EXPECT_NE(errors[0].find("Duplicate key binding"), std::string::npos);
}

TEST(ConfigValidatorTest, StockKeyDuplicateAmongStockKeys) {
    AppConfig config;
    config.location = {"Test", 0.0f, 0.0f};
    config.stocks.push_back({"AAPL", "Apple", "$"});
    config.stock_keys.next_stock = 52;  // KEY_DOT
    config.stock_keys.prev_stock = 52;  // Same as next_stock!

    auto errors = ConfigValidator::validate(config);
    ASSERT_GE(errors.size(), 1u);
    EXPECT_NE(errors[0].find("Duplicate key binding"), std::string::npos);
}

TEST(ConfigValidatorTest, PowerSaveInvalidTime) {
    AppConfig config;
    config.location = {"Test", 0.0f, 0.0f};
    config.stocks.push_back({"AAPL", "Apple", "$"});
    config.power_save.enabled = true;
    config.power_save.start_time = "25:00";
    config.power_save.end_time = "07:99";

    auto errors = ConfigValidator::validate(config);
    ASSERT_GE(errors.size(), 2u);
    EXPECT_NE(errors[0].find("contains invalid time"), std::string::npos);
    EXPECT_NE(errors[1].find("contains invalid time"), std::string::npos);

    config.power_save.start_time = "23:0";
    errors = ConfigValidator::validate(config);
    ASSERT_GE(errors.size(), 1u);
    EXPECT_NE(errors[0].find("must be in 'HH:MM' format"), std::string::npos);
}

TEST(StockModuleTest, ManualCyclingLogic) {
    StockModule module;
    
    std::vector<StockData> test_data;
    test_data.push_back({"AAPL", "Apple", "$", 150.0f, {}});
    test_data.push_back({"GOOG", "Alphabet", "$", 2800.0f, {}});
    module.clear_and_inject_test_data(test_data);

    EXPECT_FALSE(module.is_manual_mode());
    EXPECT_EQ(module.get_current_index(), 0u);

    module.next_stock();
    EXPECT_TRUE(module.is_manual_mode());
    EXPECT_EQ(module.get_current_index(), 1u);
    
    module.next_chart();
    EXPECT_TRUE(module.is_manual_mode());
    
    module.prev_stock();
    EXPECT_EQ(module.get_current_index(), 0u);
}

TEST(StockModuleTest, ManualModeAutoReset) {
    StockModule module;
    // We don't need stock_data to be non-empty now since we moved the logic to the top of render().
    
    nuc_display::core::Renderer renderer;
    nuc_display::modules::TextRenderer text_renderer;

    module.next_stock();
    EXPECT_TRUE(module.is_manual_mode());
    
    // Render at t=0 (Initializes manual_start_time_)
    module.render(renderer, text_renderer, 0.0);
    EXPECT_TRUE(module.is_manual_mode());
    
    // Render at t=10 (Within 15s timeout)
    module.render(renderer, text_renderer, 10.0);
    EXPECT_TRUE(module.is_manual_mode());
    
    // Render at t=16 (Exceeds 15s timeout)
    module.render(renderer, text_renderer, 16.0);
    
    EXPECT_FALSE(module.is_manual_mode());
}

TEST_F(ConfigModuleTest, ParseLayoutOrder) {
    nlohmann::json j = {
        {"location", {{"name", "London"}, {"lat", 51.5}, {"lon", -0.1}}},
        {"stocks", nlohmann::json::array()},
        {"videos", nlohmann::json::array()},
        {"layout", {
            {{"type", "stocks"}},
            {{"type", "video"}, {"video_index", 2}},
            {{"type", "weather"}},
            {{"type", "news"}},
            {{"type", "video"}, {"video_index", 0}}
        }}
    };
    std::ofstream out(test_file_);
    out << j.dump();
    out.close();

    ConfigModule config;
    auto result = config.load_or_create_config(test_file_);
    ASSERT_TRUE(result.has_value());
    ASSERT_EQ(result->layout.size(), 5);
    EXPECT_EQ(result->layout[0].type, LayoutType::Stocks);
    EXPECT_EQ(result->layout[1].type, LayoutType::Video);
    EXPECT_EQ(result->layout[1].video_index, 2);
    EXPECT_EQ(result->layout[2].type, LayoutType::Weather);
    EXPECT_EQ(result->layout[3].type, LayoutType::News);
    EXPECT_EQ(result->layout[4].type, LayoutType::Video);
    EXPECT_EQ(result->layout[4].video_index, 0);
}

TEST_F(ConfigModuleTest, DefaultLayoutWhenMissing) {
    nlohmann::json j = {
        {"location", {{"name", "London"}, {"lat", 51.5}, {"lon", -0.1}}},
        {"stocks", nlohmann::json::array()},
        {"videos", {
            {{"enabled", true}, {"playlists", {"a.mp4"}}},
            {{"enabled", true}, {"playlists", {"b.mp4"}}}
        }}
    };
    std::ofstream out(test_file_);
    out << j.dump();
    out.close();

    ConfigModule config;
    auto result = config.load_or_create_config(test_file_);
    ASSERT_TRUE(result.has_value());
    // Default: weather, stocks, news, then one entry per video
    ASSERT_EQ(result->layout.size(), 5);
    EXPECT_EQ(result->layout[0].type, LayoutType::Weather);
    EXPECT_EQ(result->layout[1].type, LayoutType::Stocks);
    EXPECT_EQ(result->layout[2].type, LayoutType::News);
    EXPECT_EQ(result->layout[3].type, LayoutType::Video);
    EXPECT_EQ(result->layout[3].video_index, 0);
    EXPECT_EQ(result->layout[4].type, LayoutType::Video);
    EXPECT_EQ(result->layout[4].video_index, 1);
}
#include "modules/news_module.hpp"
#include "stubs_alsa.hpp" // Contains CurlMockState

using namespace nuc_display::tests::mock;

TEST(NewsModuleTest, UserAgentAndFallback) {
    g_curl_mock.reset();
    
    // Mock Google News failure
    g_curl_mock.mock_errors["https://news.google.com/rss/search?q=stock+market&hl=en-US&gl=US&ceid=US:en"] = CURLE_COULDNT_CONNECT;
    
    std::vector<std::string> urls = {
        "https://news.google.com/rss/search?q=stock+market&hl=en-US&gl=US&ceid=US:en",
        "http://feeds.bbci.co.uk/news/rss.xml"
    };
    NewsModule module;
    module.update_headlines(urls);
    
    // Verify it set the User-Agent
    EXPECT_FALSE(g_curl_mock.last_user_agent.empty());
    EXPECT_THAT(g_curl_mock.last_user_agent, ::testing::HasSubstr("Mozilla/5.0"));
    
    // Verify it requested Google News first
    ASSERT_GE(g_curl_mock.requested_urls.size(), 2u);
    EXPECT_EQ(g_curl_mock.requested_urls[0], "https://news.google.com/rss/search?q=stock+market&hl=en-US&gl=US&ceid=US:en");
    
    // Verify it fell back to BBC News
    EXPECT_EQ(g_curl_mock.requested_urls[1], "http://feeds.bbci.co.uk/news/rss.xml");
}

TEST(NewsModuleTest, MalformedAndEmptyRSS) {
    g_curl_mock.reset();
    
    // Google News returns malformed XML
    g_curl_mock.mock_responses["https://news.google.com/rss/search?q=stock+market&hl=en-US&gl=US&ceid=US:en"] = "<rss><item><title>Broken CDATA";
    // BBC returns empty string
    g_curl_mock.mock_responses["http://feeds.bbci.co.uk/news/rss.xml"] = "";
    
    std::vector<std::string> urls = {
        "https://news.google.com/rss/search?q=stock+market&hl=en-US&gl=US&ceid=US:en",
        "http://feeds.bbci.co.uk/news/rss.xml"
    };
    NewsModule module;
    module.update_headlines(urls);
    
    // Verify both were requested
    EXPECT_EQ(g_curl_mock.requested_urls.size(), 2u);
    // Note: Since everything failed, it shouldn't have any items
    // But we are mainly testing for lack of crashes here.
    SUCCEED();
}

#include "modules/http_server_module.hpp"
#include "modules/input_module.hpp"
#include <thread>
#include <chrono>

#include <sys/socket.h>
#include <arpa/inet.h>
#include <unistd.h>

// Perform HTTP request using raw socket to bypass global Curl link-time stubs
static std::string socket_http_request(const std::string& method, int port, const std::string& path, const std::string& body = "", const std::vector<std::string>& extra_headers = {}, long* response_code = nullptr) {
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return "";
    
    struct sockaddr_in serv_addr;
    memset(&serv_addr, 0, sizeof(serv_addr));
    serv_addr.sin_family = AF_INET;
    serv_addr.sin_port = htons(port);
    
    if (inet_pton(AF_INET, "127.0.0.1", &serv_addr.sin_addr) <= 0) {
        close(sock);
        return "";
    }
    
    if (connect(sock, (struct sockaddr*)&serv_addr, sizeof(serv_addr)) < 0) {
        close(sock);
        return "";
    }
    
    // Construct HTTP/1.1 request
    std::stringstream req;
    req << method << " " << path << " HTTP/1.1\r\n"
        << "Host: 127.0.0.1:" << port << "\r\n"
        << "Connection: close\r\n";
        
    for (const auto& h : extra_headers) {
        req << h << "\r\n";
    }
    
    if (!body.empty()) {
        req << "Content-Length: " << body.length() << "\r\n";
    }
    req << "\r\n" << body;
    
    std::string request_str = req.str();
    send(sock, request_str.c_str(), request_str.length(), 0);
    
    // Read raw HTTP response
    std::string response;
    char buffer[4096];
    int n;
    while ((n = recv(sock, buffer, sizeof(buffer) - 1, 0)) > 0) {
        buffer[n] = '\0';
        response.append(buffer, n);
    }
    close(sock);
    
    // Parse HTTP response code and split body
    size_t header_end = response.find("\r\n\r\n");
    if (header_end == std::string::npos) return "";
    
    std::string headers = response.substr(0, header_end);
    std::string resp_body = response.substr(header_end + 4);
    
    if (response_code) {
        size_t status_pos = headers.find("HTTP/1.1 ");
        if (status_pos != std::string::npos) {
            *response_code = std::stol(headers.substr(status_pos + 9, 3));
        }
    }
    
    return resp_body;
}

TEST(HttpServerModuleTest, BasicVerification) {
    InputModule input;
    std::atomic<bool> reload_flag{false};
    
    // Start server on a non-conflicting port
    HttpServerModule server(&input, "config.json", reload_flag, 9999);
    
    EXPECT_EQ(server.get_port(), 9999);
    EXPECT_FALSE(server.get_ip_address().empty());
    EXPECT_THAT(server.get_web_address(), ::testing::HasSubstr("9999"));
    
    // Check QR code image generation
    EXPECT_TRUE(server.has_qr_code_updates());
    auto qr = server.get_qr_code_image();
    EXPECT_GT(qr.size, 0);
    EXPECT_EQ(qr.rgba_pixels.size(), static_cast<size_t>(qr.size * qr.size * 4));
    EXPECT_FALSE(server.has_qr_code_updates());
}

TEST(HttpServerModuleTest, MediaManagementAPI) {
    InputModule input;
    std::atomic<bool> reload_flag{false};
    
    // Start server on a non-conflicting port
    HttpServerModule server(&input, "config.json", reload_flag, 9991);
    server.start();
    
    // Give the server a small moment to spin up the listening thread
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    
    // Clean up test file if it exists prior
    std::remove("assets/media/test_upload.txt");
    
    // 1. GET /api/media (should contain listing or be empty)
    long code = 0;
    std::string res = socket_http_request("GET", 9991, "/api/media", "", {}, &code);
    EXPECT_EQ(code, 200);
    nlohmann::json files = nlohmann::json::parse(res);
    EXPECT_TRUE(files.is_array());
    
    // 2. POST /api/upload
    std::vector<std::string> headers = {
        "X-Filename: test_upload.txt",
        "Content-Type: application/octet-stream"
    };
    std::string content = "This is a test media asset file content.";
    res = socket_http_request("POST", 9991, "/api/upload", content, headers, &code);
    EXPECT_EQ(code, 200);
    nlohmann::json upload_res = nlohmann::json::parse(res);
    EXPECT_EQ(upload_res["status"], "ok");
    
    // Check that file was written to disk
    std::ifstream in("assets/media/test_upload.txt");
    ASSERT_TRUE(in.is_open());
    std::string file_content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    EXPECT_EQ(file_content, content);
    in.close();
    
    // 3. GET /api/media (should now contain test_upload.txt)
    res = socket_http_request("GET", 9991, "/api/media", "", {}, &code);
    EXPECT_EQ(code, 200);
    files = nlohmann::json::parse(res);
    bool found = false;
    for (const auto& f : files) {
        if (f["name"] == "test_upload.txt") {
            found = true;
            EXPECT_EQ(f["size"], content.length());
        }
    }
    EXPECT_TRUE(found);
    
    // 4. GET /api/media/download?file=test_upload.txt
    res = socket_http_request("GET", 9991, "/api/media/download?file=test_upload.txt", "", {}, &code);
    EXPECT_EQ(code, 200);
    EXPECT_EQ(res, content);
    
    // 5. POST /api/media/delete
    nlohmann::json del_body;
    del_body["file"] = "test_upload.txt";
    res = socket_http_request("POST", 9991, "/api/media/delete", del_body.dump(), {"Content-Type: application/json"}, &code);
    EXPECT_EQ(code, 200);
    nlohmann::json del_res = nlohmann::json::parse(res);
    EXPECT_EQ(del_res["status"], "ok");
    
    // Check that file was deleted from disk
    std::ifstream in2("assets/media/test_upload.txt");
    EXPECT_FALSE(in2.is_open());
    
    server.stop();
}

TEST(HttpServerModuleTest, VideoTriggerAPI) {
    InputModule input;
    std::atomic<bool> reload_flag{false};
    
    HttpServerModule server(&input, "config.json", reload_flag, 9992);
    server.start();
    
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    
    // Test 1: Successful video trigger index
    long code = 0;
    nlohmann::json trigger_body;
    trigger_body["video_index"] = 0;
    std::string res = socket_http_request("POST", 9992, "/api/video/trigger", trigger_body.dump(), {"Content-Type: application/json"}, &code);
    EXPECT_EQ(code, 200);
    nlohmann::json trigger_res = nlohmann::json::parse(res);
    EXPECT_EQ(trigger_res["status"], "ok");
    
    // Check pop_video_trigger returns 0
    auto pop_res = server.pop_video_trigger();
    ASSERT_TRUE(pop_res.has_value());
    EXPECT_EQ(pop_res.value(), 0);
    
    // Check subsequent pop returns empty
    EXPECT_FALSE(server.pop_video_trigger().has_value());

    // Test 2: Trigger out-of-bounds video index
    trigger_body["video_index"] = 999;
    res = socket_http_request("POST", 9992, "/api/video/trigger", trigger_body.dump(), {"Content-Type: application/json"}, &code);
    EXPECT_EQ(code, 400);
    nlohmann::json err_res = nlohmann::json::parse(res);
    EXPECT_TRUE(err_res.contains("error"));
    
    server.stop();
}

#include "utils/time_utils.hpp"
#include <iomanip>
#include <sstream>

namespace {

static std::string weather_test_url(float lat, float lon) {
    std::stringstream ss;
    ss << std::fixed << std::setprecision(6)
       << "https://api.open-meteo.com/v1/forecast?latitude=" << lat
       << "&longitude=" << lon
       << "&current=temperature_2m,relative_humidity_2m,weather_code,wind_speed_10m,visibility,apparent_temperature,uv_index"
       << "&daily=sunrise,sunset&timezone=auto";
    return ss.str();
}

static std::string stock_1d_url(const std::string& symbol) {
    return "https://query1.finance.yahoo.com/v8/finance/chart/" + symbol + "?range=1d&interval=5m";
}

static std::string make_yahoo_chart_json(double price, double p1, double p2, double prev_close) {
    nlohmann::json j = {
        {"chart", {
            {"result", {{
                {"meta", {
                    {"regularMarketPrice", price},
                    {"chartPreviousClose", prev_close}
                }},
                {"indicators", {
                    {"quote", {{
                        {"close", {p1, p2}}
                    }}}
                }}
            }}}
        }}
    };
    return j.dump();
}

static std::string socket_http_request_with_headers(
    const std::string& method, int port, const std::string& path,
    const std::string& body, const std::vector<std::string>& extra_headers,
    long* response_code, std::string* raw_headers_out) {
    int sock = -1;
    struct sockaddr_in serv_addr{};
    serv_addr.sin_family = AF_INET;
    serv_addr.sin_port = htons(static_cast<uint16_t>(port));
    inet_pton(AF_INET, "127.0.0.1", &serv_addr.sin_addr);

    for (int attempt = 0; attempt < 25; ++attempt) {
        sock = socket(AF_INET, SOCK_STREAM, 0);
        if (sock < 0) return "";
        if (connect(sock, reinterpret_cast<struct sockaddr*>(&serv_addr), sizeof(serv_addr)) == 0) {
            break;
        }
        close(sock);
        sock = -1;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (sock < 0) return "";

    std::stringstream req;
    req << method << " " << path << " HTTP/1.1\r\n"
        << "Host: 127.0.0.1:" << port << "\r\n"
        << "Connection: close\r\n";
    for (const auto& h : extra_headers) {
        req << h << "\r\n";
    }
    if (!body.empty()) {
        req << "Content-Length: " << body.length() << "\r\n";
    }
    req << "\r\n" << body;

    std::string req_str = req.str();
    send(sock, req_str.data(), req_str.size(), 0);

    std::string response;
    char buffer[4096];
    ssize_t n = 0;
    while ((n = recv(sock, buffer, sizeof(buffer), 0)) > 0) {
        response.append(buffer, static_cast<size_t>(n));
    }
    close(sock);

    size_t header_end = response.find("\r\n\r\n");
    if (header_end == std::string::npos) return "";

    std::string headers = response.substr(0, header_end);
    std::string resp_body = response.substr(header_end + 4);
    if (raw_headers_out) *raw_headers_out = headers;
    if (response_code) {
        size_t status_pos = headers.find("HTTP/1.1 ");
        if (status_pos != std::string::npos && status_pos + 12 <= headers.size()) {
            *response_code = std::stol(headers.substr(status_pos + 9, 3));
        }
    }
    return resp_body;
}

} // namespace

TEST(TimeUtilsTest, ParseAndPowerSaveRange) {
    using namespace nuc_display::utils;
    EXPECT_EQ(parse_time_to_minutes("00:00"), 0);
    EXPECT_EQ(parse_time_to_minutes("23:59"), 23 * 60 + 59);
    EXPECT_EQ(parse_time_to_minutes("25:00"), -1);
    EXPECT_EQ(parse_time_to_minutes("12:ab"), -1);
    EXPECT_EQ(parse_time_to_minutes("9:00"), -1);

    EXPECT_FALSE(is_in_power_save_range(600, 600, 600));
    EXPECT_TRUE(is_in_power_save_range(650, 600, 700));
    EXPECT_FALSE(is_in_power_save_range(700, 600, 700));
    EXPECT_TRUE(is_in_power_save_range(1410, 23 * 60, 7 * 60));
    EXPECT_TRUE(is_in_power_save_range(60, 23 * 60, 7 * 60));
    EXPECT_FALSE(is_in_power_save_range(720, 23 * 60, 7 * 60));

    EXPECT_EQ(format_uptime(45.0), "45s");
    EXPECT_EQ(format_uptime(125.0), "2m 5s");
    EXPECT_EQ(format_uptime(7260.0), "2h 1m");
    EXPECT_EQ(format_uptime(90000.0), "1d 1h");
}

TEST(WeatherModuleTest, FetchCurrentWeatherSuccessAndErrors) {
    g_curl_mock.reset();
    WeatherModule module;
    const float lat = 49.42f;
    const float lon = 11.08f;
    const std::string url = weather_test_url(lat, lon);

    g_curl_mock.mock_responses[url] = R"({
        "current": {
            "temperature_2m": 18.5,
            "relative_humidity_2m": 62.0,
            "weather_code": 66,
            "wind_speed_10m": 14.0,
            "visibility": null,
            "apparent_temperature": null,
            "uv_index": null
        },
        "daily": {
            "sunrise": ["2026-06-01T05:12"],
            "sunset": ["2026-06-01T21:18"]
        }
    })";

    auto ok = module.fetch_current_weather(lat, lon, "Nurnberg");
    ASSERT_TRUE(ok.has_value());
    EXPECT_FLOAT_EQ(ok->temperature, 18.5f);
    EXPECT_EQ(ok->city, "Nurnberg");
    EXPECT_EQ(ok->sunrise, "05:12");
    EXPECT_EQ(ok->sunset, "21:18");
    EXPECT_EQ(ok->icon_path, "assets/weather/rain.png");

    // HTTP 500 -> NetworkError
    g_curl_mock.mock_http_codes[url] = 500;
    auto err500 = module.fetch_current_weather(lat, lon, "Nurnberg");
    ASSERT_FALSE(err500.has_value());
    EXPECT_EQ(err500.error(), WeatherError::NetworkError);

    // Missing temperature_2m -> ParseError
    g_curl_mock.mock_http_codes[url] = 200;
    g_curl_mock.mock_responses[url] = R"({"current": {"relative_humidity_2m": 50.0}})";
    auto err_inv = module.fetch_current_weather(lat, lon, "Nurnberg");
    ASSERT_FALSE(err_inv.has_value());
    EXPECT_EQ(err_inv.error(), WeatherError::ParseError);

    // Extended WMO icon mappings
    EXPECT_EQ(module.get_weather_icon_filename(56), "assets/weather/drizzle.png");
    EXPECT_EQ(module.get_weather_icon_filename(77), "assets/weather/snow.png");
    EXPECT_EQ(module.get_weather_icon_filename(80), "assets/weather/rain.png");
    EXPECT_EQ(module.get_weather_icon_filename(85), "assets/weather/snow.png");
}

TEST(StockModuleTest, WifiOutagePreservesCacheAndRecovers) {
    g_curl_mock.reset();
    StockModule module;
    module.add_symbol("AAPL", "Apple", "$");
    module.add_symbol("MSFT", "Microsoft", "$");

    const std::string aapl_url = stock_1d_url("AAPL");
    const std::string msft_url = stock_1d_url("MSFT");

    g_curl_mock.mock_responses[aapl_url] = make_yahoo_chart_json(180.0, 178.0, 180.0, 175.0);
    g_curl_mock.mock_responses[msft_url] = make_yahoo_chart_json(420.0, 415.0, 420.0, 410.0);

    // 1. Healthy initial fetch populates cache
    EXPECT_EQ(module.update_all_data(), StockUpdateStatus::Success);
    EXPECT_FALSE(module.is_empty());

    // 2. Full WiFi outage must return Failed while keeping cached data intact
    g_curl_mock.mock_errors[aapl_url] = CURLE_COULDNT_RESOLVE_HOST;
    EXPECT_EQ(module.update_all_data(), StockUpdateStatus::Failed);
    EXPECT_FALSE(module.is_empty());

    // 3. Partial recovery (AAPL back, MSFT timed out) -> Partial + preserves data
    g_curl_mock.mock_errors.erase(aapl_url);
    g_curl_mock.mock_errors[msft_url] = CURLE_OPERATION_TIMEDOUT;
    EXPECT_EQ(module.update_all_data(), StockUpdateStatus::Partial);
    EXPECT_FALSE(module.is_empty());

    // 4. Full recovery -> Success
    g_curl_mock.mock_errors.erase(msft_url);
    EXPECT_EQ(module.update_all_data(), StockUpdateStatus::Success);
    EXPECT_FALSE(module.is_empty());

    // Symbol sanitization & prev_chart()
    EXPECT_EQ(StockModule::sanitize_symbol_filename("../etc"), "");
    EXPECT_EQ(StockModule::sanitize_symbol_filename("a/b"), "");
    EXPECT_EQ(StockModule::sanitize_symbol_filename("^GSPC"), "^GSPC");
    EXPECT_EQ(StockModule::sanitize_symbol_filename("BRK.B"), "BRK.B");

    module.prev_chart();
    EXPECT_TRUE(module.is_manual_mode());
}

TEST(NewsModuleTest, MultiFeedEntitiesOutageAndRecovery) {
    g_curl_mock.reset();
    NewsModule module;
    const std::string u1 = "https://example.com/rss1.xml";
    const std::string u2 = "https://example.com/rss2.xml";

    g_curl_mock.mock_responses[u1] =
        "<rss><channel><item><title><![CDATA[Tech &amp; Markets: Apple&#39;s Q1 &#x2019;26]]></title></item></channel></rss>";
    g_curl_mock.mock_responses[u2] =
        "<rss><channel><item><title>Fed Holds Rates Steady</title></item></channel></rss>";

    ASSERT_TRUE(module.update_headlines({u1, u2}));
    EXPECT_FALSE(module.is_empty());

    // Outage must return false and preserve cached headlines
    g_curl_mock.mock_errors[u1] = CURLE_COULDNT_CONNECT;
    g_curl_mock.mock_errors[u2] = CURLE_COULDNT_CONNECT;
    EXPECT_FALSE(module.update_headlines({u1, u2}));
    EXPECT_FALSE(module.is_empty());

    // Recovery returns true
    g_curl_mock.mock_errors.clear();
    EXPECT_TRUE(module.update_headlines({u1, u2}));
}

TEST_F(ConfigModuleTest, SaveConfigPreservesLayoutAndFields) {
    AppConfig cfg;
    cfg.location = {"Berlin", 52.52f, 13.405f};
    cfg.stocks.push_back({"SAP.DE", "SAP SE", "€"});
    VideoConfig v;
    v.enabled = true;
    v.playlists = {PlaylistItemConfig("assets/media/a.mp4")};
    cfg.videos.push_back(v);
    CameraConfig c;
    c.enabled = true;
    c.device = "/dev/video0";
    cfg.cameras.push_back(c);
    cfg.layout = {
        {LayoutType::Weather, -1, -1},
        {LayoutType::Video, 0, -1},
        {LayoutType::Camera, -1, 0},
        {LayoutType::Stocks, -1, -1}
    };

    ConfigModule mod;
    mod.save_config(cfg, test_file_);

    auto loaded = mod.load_or_create_config(test_file_);
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->location.name, "Berlin");
    ASSERT_EQ(loaded->layout.size(), 4u);
    EXPECT_EQ(loaded->layout[1].type, LayoutType::Video);
    EXPECT_EQ(loaded->layout[1].video_index, 0);
    EXPECT_EQ(loaded->layout[2].type, LayoutType::Camera);
    EXPECT_EQ(loaded->layout[2].camera_index, 0);
}

TEST(ConfigValidatorTest, SharedTriggerAndExtendedBoundsValidation) {
    AppConfig config;
    config.location = {"Test", 0.0f, 0.0f};
    config.stocks.push_back({"AAPL", "Apple", "$"});

    VideoConfig v1;
    v1.enabled = true;
    v1.playlists = {"a.mp4"};
    v1.start_trigger_key = 25; // KEY_P shared trigger
    VideoConfig v2 = v1;
    config.videos.push_back(v1);
    config.videos.push_back(v2);

    // Sharing start_trigger between videos is valid
    EXPECT_TRUE(ConfigValidator::validate(config).empty());

    // Conflicting start_trigger with navigation key is invalid
    config.stock_keys.next_stock = 25;
    EXPECT_FALSE(ConfigValidator::validate(config).empty());
    config.stock_keys.next_stock = std::nullopt;

    // x + w > 1.0 rejected
    config.videos[0].x = 0.6f;
    config.videos[0].w = 0.6f;
    EXPECT_FALSE(ConfigValidator::validate(config).empty());
    config.videos[0].x = 0.0f;
    config.videos[0].w = 0.5f;

    // Power save invalid strings
    config.power_save.enabled = true;
    config.power_save.start_time = "25:99";
    config.power_save.end_time = "12:ab";
    EXPECT_GE(ConfigValidator::validate(config).size(), 2u);
    config.power_save.enabled = false;

    // Out of bounds layout indices
    config.layout.push_back({LayoutType::Video, 5, -1});
    config.layout.push_back({LayoutType::Camera, -1, 2});
    EXPECT_GE(ConfigValidator::validate(config).size(), 2u);
}

TEST(HttpServerModuleTest, SecurityRangeAndAtomicConfigRollback) {
    InputModule input;
    std::atomic<bool> reload_flag{false};

    std::string tmp_cfg = "/tmp/test_http_cfg_" + std::to_string(getpid()) + ".json";
    {
        std::ofstream out(tmp_cfg);
        out << R"({"location":{"name":"ValidCity","lat":10.0,"lon":20.0},"stocks":[{"symbol":"AAPL","name":"Apple","currency_symbol":"$"}],"videos":[]})";
    }

    const int port = 19991;
    HttpServerModule server(&input, tmp_cfg, reload_flag, port, 1280, 720);
    server.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    long code = 0;
    std::string headers;

    // 1. /api/display returns configured display resolution
    std::string disp = socket_http_request_with_headers("GET", port, "/api/display", "", {}, &code, &headers);
    EXPECT_EQ(code, 200);
    auto disp_json = nlohmann::json::parse(disp);
    EXPECT_EQ(disp_json["width"], 1280);
    EXPECT_EQ(disp_json["height"], 720);

    // 2. Path traversal blocked with 403
    socket_http_request_with_headers("GET", port, "/api/media/download?file=../../etc/passwd", "", {}, &code, &headers);
    EXPECT_EQ(code, 403);

    // 3. Case-insensitive upload headers + Range 206 partial content
    const std::string upload_name = "range_test_payload.txt";
    const std::string upload_path = "assets/media/" + upload_name;
    std::remove(upload_path.c_str());

    const std::string payload = "0123456789ABCDEFGHIJ";
    socket_http_request_with_headers(
        "POST", port, "/api/upload", payload,
        {"x-filename: " + upload_name}, &code, &headers);
    EXPECT_EQ(code, 200);

    std::string slice = socket_http_request_with_headers(
        "GET", port, "/api/media/download?file=" + upload_name, "",
        {"range: bytes=0-9"}, &code, &headers);
    EXPECT_EQ(code, 206);
    EXPECT_EQ(slice, "0123456789");
    EXPECT_THAT(headers, ::testing::HasSubstr("Content-Range: bytes 0-9/20"));
    std::remove(upload_path.c_str());

    // 4. Atomic POST /api/config rollback on validation failure
    std::string bad_cfg = R"({"location":{"name":"BadCity","lat":999.0,"lon":0.0},"stocks":[]})";
    socket_http_request_with_headers(
        "POST", port, "/api/config", bad_cfg,
        {"content-type: application/json"}, &code, &headers);
    EXPECT_EQ(code, 400);
    EXPECT_FALSE(reload_flag.load());

    std::ifstream verify_in(tmp_cfg);
    std::string on_disk((std::istreambuf_iterator<char>(verify_in)), std::istreambuf_iterator<char>());
    EXPECT_THAT(on_disk, ::testing::HasSubstr("ValidCity"));

    server.stop();
    std::remove(tmp_cfg.c_str());
}

TEST(ImageLoaderTest, CorruptJpegReturnsDecodeErrorSafely) {
    const std::string bad_jpg = "/tmp/corrupt_test_" + std::to_string(getpid()) + ".jpg";
    {
        std::ofstream out(bad_jpg, std::ios::binary);
        const unsigned char bytes[] = {0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0xDE, 0xAD, 0xBE, 0xEF};
        out.write(reinterpret_cast<const char*>(bytes), sizeof(bytes));
    }

    ImageLoader loader;
    auto res = loader.load(bad_jpg);
    EXPECT_FALSE(res.has_value());
    EXPECT_EQ(res.error(), MediaError::DecodeFailed);
    std::remove(bad_jpg.c_str());
}

TEST_F(ConfigModuleTest, ExtendedRemoteKeysAndShortcutsRoundTrip) {
    const std::vector<std::string> remote_keys = {
        // Camera & Media (Consumer Control)
        "volume_up", "volume_down", "mute", "play_pause",
        "next_track", "prev_track", "browser_back", "browser_forward",
        // Scrolling & Mouse (Wheel & Clicks)
        "scroll_up", "scroll_down", "scroll_up_fast", "scroll_down_fast",
        "scroll_left", "scroll_right", "mouse_left", "mouse_right", "mouse_middle",
        // Navigation & Presentation Keys
        "space", "enter", "esc", "tab", "backspace",
        "up", "down", "left", "right", "pageup", "pagedown",
        "home", "end", "f5", "f", "print_screen",
        // Keyboard Shortcuts (Ctrl / Alt / Win)
        "ctrl+c", "ctrl+v", "ctrl+x", "ctrl+z", "ctrl+y",
        "ctrl+a", "ctrl+s", "ctrl+f", "ctrl+equal", "ctrl+minus", "ctrl+0",
        "ctrl+t", "ctrl+w", "ctrl+shift+t", "ctrl+tab", "ctrl+shift+tab",
        "alt+tab", "win+d", "win+l", "win+shift+s"
    };

    std::set<uint16_t> seen_codes;
    for (const auto& k : remote_keys) {
        EXPECT_TRUE(is_valid_key_name(k)) << "Key should be valid: " << k;
        uint16_t code = key_name_to_code(k);
        EXPECT_GT(code, 0u) << "Key should resolve to non-zero code: " << k;
        EXPECT_TRUE(seen_codes.insert(code).second) << "Duplicate code for canonical key: " << k;
        EXPECT_EQ(key_code_to_name(code), k) << "Canonical round-trip mismatch for: " << k;
    }

    // Verify ergonomic aliases & case-insensitivity
    EXPECT_EQ(key_name_to_code("Ctrl + C"), key_name_to_code("ctrl+c"));
    EXPECT_EQ(key_name_to_code("ctrl++"), key_name_to_code("ctrl+equal"));
    EXPECT_EQ(key_name_to_code("ctrl+plus"), key_name_to_code("ctrl+equal"));
    EXPECT_EQ(key_name_to_code("ctrl+-"), key_name_to_code("ctrl+minus"));
    EXPECT_EQ(key_name_to_code("meta+d"), key_name_to_code("win+d"));
    EXPECT_EQ(key_name_to_code("super+shift+s"), key_name_to_code("win+shift+s"));
    EXPECT_EQ(key_name_to_code("playpause"), key_name_to_code("play_pause"));
    EXPECT_EQ(key_name_to_code("printscreen"), key_name_to_code("print_screen"));

    // Verify save_config -> load_or_create_config round-trip for media & stock bindings
    AppConfig cfg;
    cfg.location = {"Munich", 48.137f, 11.576f};
    cfg.stocks.push_back({"AAPL", "Apple", "$"});
    cfg.global_keys.hide_videos = key_name_to_code("win+d");
    cfg.stock_keys.next_stock = key_name_to_code("scroll_down");
    cfg.stock_keys.prev_stock = key_name_to_code("scroll_up");
    cfg.stock_keys.next_chart = key_name_to_code("ctrl+tab");
    cfg.stock_keys.prev_chart = key_name_to_code("ctrl+shift+tab");

    VideoConfig v;
    v.enabled = true;
    v.playlists = {PlaylistItemConfig("tests/sample_no_audio.mp4")};
    v.start_trigger_name = "play_pause";
    v.start_trigger_key = key_name_to_code("play_pause");
    v.keys.next = key_name_to_code("next_track");
    v.keys.prev = key_name_to_code("prev_track");
    v.keys.skip_forward = key_name_to_code("browser_forward");
    v.keys.skip_backward = key_name_to_code("browser_back");
    cfg.videos.push_back(v);

    EXPECT_TRUE(ConfigValidator::validate(cfg).empty());

    ConfigModule mod;
    mod.save_config(cfg, test_file_);
    auto loaded = mod.load_or_create_config(test_file_);
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->global_keys.hide_videos, key_name_to_code("win+d"));
    EXPECT_EQ(loaded->stock_keys.next_stock, key_name_to_code("scroll_down"));
    EXPECT_EQ(loaded->stock_keys.prev_stock, key_name_to_code("scroll_up"));
    EXPECT_EQ(loaded->stock_keys.next_chart, key_name_to_code("ctrl+tab"));
    EXPECT_EQ(loaded->stock_keys.prev_chart, key_name_to_code("ctrl+shift+tab"));
    ASSERT_EQ(loaded->videos.size(), 1u);
    EXPECT_EQ(loaded->videos[0].start_trigger_name, "play_pause");
    EXPECT_EQ(loaded->videos[0].start_trigger_key, key_name_to_code("play_pause"));
    EXPECT_EQ(loaded->videos[0].keys.next, key_name_to_code("next_track"));
    EXPECT_EQ(loaded->videos[0].keys.prev, key_name_to_code("prev_track"));
    EXPECT_EQ(loaded->videos[0].keys.skip_forward, key_name_to_code("browser_forward"));
    EXPECT_EQ(loaded->videos[0].keys.skip_backward, key_name_to_code("browser_back"));

    // Duplicate detection on extended keys
    loaded->videos[0].keys.next = key_name_to_code("scroll_down");
    auto errs = ConfigValidator::validate(*loaded);
    ASSERT_FALSE(errs.empty());
    EXPECT_THAT(errs[0], ::testing::HasSubstr("scroll_down"));
}

TEST(InputModuleTest, ConsumerMouseScrollAndShortcutEventDecoding) {
    InputModule input;

    auto make_ev = [](uint16_t type, uint16_t code, int32_t value) {
        struct input_event ev{};
        ev.type = type;
        ev.code = code;
        ev.value = value;
        return ev;
    };

    // 1. Consumer Control & Mouse Clicks
    input.process_raw_event(10, make_ev(EV_KEY, KEY_PLAYPAUSE, 1));
    input.process_raw_event(10, make_ev(EV_KEY, KEY_PLAYPAUSE, 0));
    input.process_raw_event(11, make_ev(EV_KEY, BTN_LEFT, 1));
    input.process_raw_event(11, make_ev(EV_KEY, KEY_PRINT, 1)); // AC Print normalizes to print_screen

    auto e1 = input.pop_event();
    ASSERT_TRUE(e1.has_value());
    EXPECT_EQ(e1->code, key_name_to_code("play_pause"));
    EXPECT_EQ(e1->value, 1);

    auto e2 = input.pop_event();
    ASSERT_TRUE(e2.has_value());
    EXPECT_EQ(e2->code, key_name_to_code("play_pause"));
    EXPECT_EQ(e2->value, 0);

    auto e3 = input.pop_event();
    ASSERT_TRUE(e3.has_value());
    EXPECT_EQ(e3->code, key_name_to_code("mouse_left"));
    EXPECT_EQ(e3->value, 1);

    auto e4 = input.pop_event();
    ASSERT_TRUE(e4.has_value());
    EXPECT_EQ(e4->code, key_name_to_code("print_screen"));
    EXPECT_EQ(e4->value, 1);

    // 2. Scroll wheel (standard, fast, horizontal) + ignore pointer motion & hi-res duplicates
    input.process_raw_event(11, make_ev(EV_REL, REL_X, 15));
    input.process_raw_event(11, make_ev(EV_REL, REL_Y, -8));
    input.process_raw_event(11, make_ev(EV_REL, REL_WHEEL, 1));
    input.process_raw_event(11, make_ev(EV_REL, REL_WHEEL_HI_RES, 120));
    input.process_raw_event(11, make_ev(EV_REL, REL_WHEEL, -1));
    input.process_raw_event(11, make_ev(EV_REL, REL_WHEEL, 3));
    input.process_raw_event(11, make_ev(EV_REL, REL_WHEEL, -3));
    input.process_raw_event(11, make_ev(EV_REL, REL_HWHEEL, -1));
    input.process_raw_event(11, make_ev(EV_REL, REL_HWHEEL_HI_RES, -120));
    input.process_raw_event(11, make_ev(EV_REL, REL_HWHEEL, 1));

    const std::vector<std::string> expected_scrolls = {
        "scroll_up", "scroll_down", "scroll_up_fast", "scroll_down_fast", "scroll_left", "scroll_right"
    };
    for (const auto& name : expected_scrolls) {
        auto sev = input.pop_event();
        ASSERT_TRUE(sev.has_value()) << "Missing scroll event: " << name;
        EXPECT_EQ(sev->code, key_name_to_code(name));
        EXPECT_EQ(sev->value, 1);
    }
    EXPECT_FALSE(input.pop_event().has_value());

    // 3. Keyboard Shortcuts & per-device modifier isolation
    // Device 20 holds Left Ctrl -> presses V (ctrl+v), while Device 21 presses plain V (v)
    input.process_raw_event(20, make_ev(EV_KEY, KEY_LEFTCTRL, 1));
    input.process_raw_event(21, make_ev(EV_KEY, KEY_V, 1));
    input.process_raw_event(20, make_ev(EV_KEY, KEY_V, 1));
    input.process_raw_event(20, make_ev(EV_KEY, KEY_KPPLUS, 1)); // Ctrl + Numpad+ -> ctrl+equal
    input.process_raw_event(20, make_ev(EV_KEY, KEY_LEFTSHIFT, 1));
    input.process_raw_event(20, make_ev(EV_KEY, KEY_TAB, 1));    // Ctrl + Shift + Tab
    input.process_raw_event(20, make_ev(EV_KEY, KEY_LEFTCTRL, 0));
    input.process_raw_event(20, make_ev(EV_KEY, KEY_LEFTMETA, 1));
    input.process_raw_event(20, make_ev(EV_KEY, KEY_S, 1));      // Win + Shift + S

    // Disconnect Device 20 while Win+Shift still held -> state cleared cleanly
    input.clear_device_state(20);
    input.process_raw_event(20, make_ev(EV_KEY, KEY_S, 1));      // Plain 's' after reconnect

    const std::vector<std::string> expected_shortcuts = {
        "v", "ctrl+v", "ctrl+equal", "ctrl+shift+tab", "win+shift+s", "s"
    };
    for (const auto& name : expected_shortcuts) {
        auto kev = input.pop_event();
        ASSERT_TRUE(kev.has_value()) << "Missing key event: " << name;
        EXPECT_EQ(kev->code, key_name_to_code(name)) << "Expected " << name;
        EXPECT_EQ(kev->value, 1);
    }
    EXPECT_FALSE(input.pop_event().has_value());
}

TEST(HttpServerModuleTest, ControlEndpointSupportsExtendedKeysAndWebOptgroups) {
    InputModule input;
    std::atomic<bool> reload_flag{false};

    const int port = 19993;
    HttpServerModule server(&input, "config.json", reload_flag, port);
    server.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    long code = 0;
    std::string html = socket_http_request("GET", port, "/", "", {}, &code);
    EXPECT_EQ(code, 200);
    EXPECT_THAT(html, ::testing::HasSubstr("Camera & Media (Consumer Control)"));
    EXPECT_THAT(html, ::testing::HasSubstr("Scrolling & Mouse (Wheel & Clicks)"));
    EXPECT_THAT(html, ::testing::HasSubstr("Navigation & Presentation Keys"));
    EXPECT_THAT(html, ::testing::HasSubstr("Keyboard Shortcuts (Ctrl / Alt / Win)"));

    for (const char* key : {"play_pause", "scroll_up_fast", "mouse_middle", "ctrl+shift+tab", "win+shift+s"}) {
        nlohmann::json body = {{"key", key}};
        std::string res = socket_http_request("POST", port, "/api/control", body.dump(), {"Content-Type: application/json"}, &code);
        EXPECT_EQ(code, 200) << "Failed /api/control for key: " << key;
        auto ev = input.pop_event();
        ASSERT_TRUE(ev.has_value());
        EXPECT_EQ(ev->code, key_name_to_code(key));
        EXPECT_EQ(ev->value, 1);
    }

    server.stop();
}

TEST(InputModuleTest, SynDroppedClearsStuckModifiersForPlayPause) {
    InputModule input;
    auto make_ev = [](uint16_t type, uint16_t code, int32_t value) {
        struct input_event ev{};
        ev.type = type;
        ev.code = code;
        ev.value = value;
        return ev;
    };

    // Hold Ctrl, then simulate kernel SYN_DROPPED (missing key release)
    input.process_raw_event(42, make_ev(EV_KEY, KEY_LEFTCTRL, 1));
    input.process_raw_event(42, make_ev(EV_SYN, SYN_DROPPED, 0));
    input.process_raw_event(42, make_ev(EV_KEY, KEY_PLAYPAUSE, 1));

    auto ev = input.pop_event();
    ASSERT_TRUE(ev.has_value());
    EXPECT_EQ(ev->code, key_name_to_code("play_pause"));
    EXPECT_EQ(ev->value, 1);
}

TEST(HttpServerModuleTest, StatusEndpointReturnsLiveTelemetrySnapshot) {
    InputModule input;
    std::atomic<bool> reload_flag{false};
    const int port = 19994;
    HttpServerModule server(&input, "config.json", reload_flag, port, 1920, 1080);

    SystemStatusSnapshot snap;
    snap.display_width = 1920;
    snap.display_height = 1080;
    snap.headless = true;
    snap.videos_hidden = false;
    snap.uptime_sec = 42.5;
    snap.cpu_usage = 12.3;
    snap.ram_usage_mb = 256.0;
    snap.weather_online = true;
    snap.has_weather_data = true;
    snap.weather_temp_c = 18.5;
    snap.weather_summary = "Clear";
    VideoStatusInfo vs;
    vs.index = 0;
    vs.enabled = true;
    vs.started = true;
    vs.loaded = true;
    vs.paused = false;
    vs.playlist_count = 2;
    vs.current_pos_sec = 10.0;
    vs.duration_sec = 60.0;
    snap.videos.push_back(vs);
    server.update_status(snap);

    server.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    long code = 0;
    std::string body = socket_http_request("GET", port, "/api/status", "", {}, &code);
    EXPECT_EQ(code, 200);
    auto j = nlohmann::json::parse(body);
    EXPECT_TRUE(j["online"].get<bool>());
    EXPECT_EQ(j["display"]["width"].get<int>(), 1920);
    EXPECT_TRUE(j["display"]["headless"].get<bool>());
    EXPECT_NEAR(j["performance"]["cpu_usage"].get<double>(), 12.3, 0.01);
    EXPECT_TRUE(j["services"]["has_weather_data"].get<bool>());
    ASSERT_EQ(j["videos"].size(), 1u);
    EXPECT_TRUE(j["videos"][0]["started"].get<bool>());
    EXPECT_NEAR(j["videos"][0]["duration_sec"].get<double>(), 60.0, 0.01);

    server.stop();
}

int main(int argc, char **argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

