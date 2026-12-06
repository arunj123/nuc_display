#pragma once

#include <atomic>
#include <expected>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace nuc_display::core { class Renderer; }
namespace nuc_display::modules { class TextRenderer; }

namespace nuc_display::modules {

enum class StockError {
    NetworkError,
    ParseError
};

enum class StockUpdateStatus {
    Success,
    Partial,
    Failed
};

struct StockChart {
    std::string label; // "1D", "5D", "1M", "1Y"
    float change_percent;
    std::vector<float> prices; // Resampled to e.g. 100 points
};

struct StockData {
    std::string symbol;
    std::string name;
    std::string currency_symbol;
    float current_price;
    std::vector<StockChart> charts;
};

struct StockConfig {
    std::string symbol;
    std::string name;
    std::string currency_symbol;
};

class StockModule {
public:
    StockModule();
    ~StockModule();

    StockModule(const StockModule&) = delete;
    StockModule& operator=(const StockModule&) = delete;
    StockModule(StockModule&&) = delete;
    StockModule& operator=(StockModule&&) = delete;

    void add_symbol(const std::string& symbol, const std::string& name, const std::string& currency_symbol = "$");
    void clear_symbols();

    // Blocking fetch of all configured symbols (can be run in thread pool)
    StockUpdateStatus update_all_data();

    // Renders right-side stock dashboard with timed animations
    void render(core::Renderer& renderer, TextRenderer& text_renderer, double time_sec);

    // Manual navigation (key-driven)
    void next_stock();
    void prev_stock();
    void next_chart();
    void prev_chart();

    bool is_empty() const;
    bool is_manual_mode() const;
    size_t get_current_index() const;
    void clear_and_inject_test_data(const std::vector<StockData>& data);

    static size_t WriteCallback(void* contents, size_t size, size_t nmemb, void* userp);
    static std::string sanitize_symbol_filename(const std::string& symbol);

private:
    std::expected<StockData, StockError> fetch_stock(const StockConfig& config);

    std::vector<StockConfig> symbols_;
    std::vector<StockData> stock_data_;

    size_t current_index_ = 0;
    size_t current_chart_index_ = 0;
    double last_switch_time_ = 0.0;
    std::atomic<bool> manual_mode_{false};
    double manual_start_time_ = 0.0;
    static constexpr double manual_timeout_sec_ = 15.0;

    std::map<std::string, bool> icon_attempted_;
    std::map<std::string, uint32_t> icon_textures_;

    mutable std::mutex mutex_;
};

} // namespace nuc_display::modules
