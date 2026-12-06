#include "stock_module.hpp"
#include "core/renderer.hpp"
#include "modules/image_loader.hpp"
#include "modules/text_renderer.hpp"
#include "utils/network_utils.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <curl/curl.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <unordered_map>

namespace nuc_display::modules {

StockModule::StockModule() {}

StockModule::~StockModule() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& [symbol, tex_id] : icon_textures_) {
        if (tex_id > 0) {
            GLuint tid = tex_id;
            glDeleteTextures(1, &tid);
        }
    }
}

void StockModule::add_symbol(const std::string& symbol, const std::string& name, const std::string& currency_symbol) {
    std::lock_guard<std::mutex> lock(mutex_);
    symbols_.push_back({symbol, name, currency_symbol});
}

void StockModule::clear_symbols() {
    std::lock_guard<std::mutex> lock(mutex_);
    symbols_.clear();
    stock_data_.clear();
    current_index_ = 0;
    current_chart_index_ = 0;
}

size_t StockModule::WriteCallback(void* contents, size_t size, size_t nmemb, void* userp) {
    static_cast<std::string*>(userp)->append(static_cast<char*>(contents), size * nmemb);
    return size * nmemb;
}

std::string StockModule::sanitize_symbol_filename(const std::string& symbol) {
    if (symbol.empty() || symbol == "." || symbol.find("..") != std::string::npos) {
        return "";
    }
    for (unsigned char c : symbol) {
        if (!std::isalnum(c) && c != '.' && c != '_' && c != '^' && c != '-') {
            return "";
        }
    }
    return symbol;
}

namespace {

std::vector<float> resample_array(const std::vector<float>& input, int target_size) {
    if (input.empty()) return {};
    if (input.size() == 1) return std::vector<float>(target_size, input[0]);
    if (target_size <= 1) return {input[0]};

    std::vector<float> output(target_size);
    for (int i = 0; i < target_size; ++i) {
        float t = static_cast<float>(i) / (target_size - 1);
        float index_f = t * (input.size() - 1);
        int idx1 = static_cast<int>(index_f);
        int idx2 = std::min(idx1 + 1, static_cast<int>(input.size() - 1));
        float frac = index_f - idx1;
        output[i] = input[idx1] * (1.0f - frac) + input[idx2] * frac;
    }
    return output;
}

std::expected<StockChart, StockError> parse_chart_json(const nlohmann::json& json, const std::string& label, float& out_regular_price, bool& has_regular_price) {
    has_regular_price = false;
    if (!json.contains("chart") || !json["chart"].is_object()) return std::unexpected(StockError::ParseError);
    const auto& chart_obj = json["chart"];
    if (!chart_obj.contains("result") || !chart_obj["result"].is_array() || chart_obj["result"].empty()) {
        return std::unexpected(StockError::ParseError);
    }

    const auto& result = chart_obj["result"][0];
    if (!result.is_object() || !result.contains("meta") || !result["meta"].is_object()) {
        return std::unexpected(StockError::ParseError);
    }
    const auto& meta = result["meta"];

    if (meta.contains("regularMarketPrice") && meta["regularMarketPrice"].is_number()) {
        out_regular_price = meta["regularMarketPrice"].get<float>();
        has_regular_price = true;
    }

    if (!result.contains("indicators") || !result["indicators"].is_object() ||
        !result["indicators"].contains("quote") || !result["indicators"]["quote"].is_array() ||
        result["indicators"]["quote"].empty()) {
        return std::unexpected(StockError::ParseError);
    }
    const auto& quote0 = result["indicators"]["quote"][0];
    if (!quote0.is_object() || !quote0.contains("close") || !quote0["close"].is_array()) {
        return std::unexpected(StockError::ParseError);
    }

    std::vector<float> prices;
    for (const auto& price : quote0["close"]) {
        if (!price.is_null() && price.is_number()) {
            prices.push_back(price.get<float>());
        }
    }
    if (prices.empty()) return std::unexpected(StockError::ParseError);

    float current = has_regular_price ? out_regular_price : prices.back();
    if (!has_regular_price) {
        out_regular_price = current;
        has_regular_price = true;
    }

    float change_percent = 0.0f;
    if (label == "1D") {
        float prev_close = 0.0f;
        if (meta.contains("chartPreviousClose") && meta["chartPreviousClose"].is_number()) {
            prev_close = meta["chartPreviousClose"].get<float>();
        } else {
            prev_close = prices.front();
        }
        if (prev_close != 0.0f) {
            change_percent = ((current - prev_close) / prev_close) * 100.0f;
        }
    } else {
        float first = prices.front();
        if (first != 0.0f) {
            change_percent = ((current - first) / first) * 100.0f;
        }
    }

    return StockChart{label, change_percent, resample_array(prices, 100)};
}

std::expected<StockChart, StockError> fetch_single_range(CURL* curl, const std::string& escaped_symbol, const std::string& label, const std::string& range, const std::string& interval) {
    if (!curl) return std::unexpected(StockError::NetworkError);
    std::string readBuffer;
    std::string url = "https://query1.finance.yahoo.com/v8/finance/chart/" + escaped_symbol + "?range=" + range + "&interval=" + interval;

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, StockModule::WriteCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &readBuffer);

    CURLcode res = curl_easy_perform(curl);
    if (res != CURLE_OK) {
        return std::unexpected(StockError::NetworkError);
    }

    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    if (http_code == 429 || http_code >= 500 || http_code == 0) {
        return std::unexpected(StockError::NetworkError);
    }
    if (http_code != 200) {
        return std::unexpected(StockError::ParseError);
    }

    try {
        auto json = nlohmann::json::parse(readBuffer);
        float dummy_price = 0.0f;
        bool has_price = false;
        return parse_chart_json(json, label, dummy_price, has_price);
    } catch (...) {
        return std::unexpected(StockError::ParseError);
    }
}

} // namespace

std::expected<StockData, StockError> StockModule::fetch_stock(const StockConfig& config) {
    CURL* curl = curl_easy_init();
    if (!curl) return std::unexpected(StockError::NetworkError);

    utils::configure_curl_defaults(curl);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Mozilla/5.0");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);

    char* escaped = curl_easy_escape(curl, config.symbol.c_str(), static_cast<int>(config.symbol.length()));
    if (!escaped) {
        curl_easy_cleanup(curl);
        return std::unexpected(StockError::NetworkError);
    }
    std::string escaped_symbol(escaped);
    curl_free(escaped);

    StockData data;
    data.symbol = config.symbol;
    data.name = config.name;
    data.currency_symbol = config.currency_symbol;
    data.current_price = 0.0f;

    // Fetch 1D once to get current price AND the 1D chart
    std::string first_buffer;
    std::string url_1d = "https://query1.finance.yahoo.com/v8/finance/chart/" + escaped_symbol + "?range=1d&interval=5m";
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &first_buffer);
    curl_easy_setopt(curl, CURLOPT_URL, url_1d.c_str());

    CURLcode res = curl_easy_perform(curl);
    if (res != CURLE_OK) {
        std::cerr << "[StockModule] CURL error for " << config.symbol << " (1D): " << curl_easy_strerror(res) << "\n";
        curl_easy_cleanup(curl);
        return std::unexpected(StockError::NetworkError);
    }

    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    if (http_code == 429 || http_code >= 500 || http_code == 0) {
        std::cerr << "[StockModule] HTTP " << http_code << " for " << config.symbol << "\n";
        curl_easy_cleanup(curl);
        return std::unexpected(StockError::NetworkError);
    }
    if (http_code != 200) {
        curl_easy_cleanup(curl);
        return std::unexpected(StockError::ParseError);
    }

    try {
        auto json = nlohmann::json::parse(first_buffer);
        float reg_price = 0.0f;
        bool has_price = false;
        auto chart_1d = parse_chart_json(json, "1D", reg_price, has_price);
        if (has_price) {
            data.current_price = reg_price;
        }
        if (chart_1d) {
            data.charts.push_back(std::move(chart_1d.value()));
        } else if (!has_price) {
            curl_easy_cleanup(curl);
            return std::unexpected(StockError::ParseError);
        }
    } catch (...) {
        curl_easy_cleanup(curl);
        return std::unexpected(StockError::ParseError);
    }

    // --- Auto-Fetch company logo via Google Favicon API (best-effort) ---
    std::string safe_sym = sanitize_symbol_filename(config.symbol);
    if (!safe_sym.empty()) {
        std::string icon_path = "assets/stocks/" + safe_sym + ".png";
        std::error_code ec;
        bool need_logo = !std::filesystem::exists(icon_path, ec) ||
                         std::filesystem::file_size(icon_path, ec) < 200;
        if (need_logo) {
            static const std::map<std::string, std::string> symbol_domains = {
                {"^IXIC", "nasdaq.com"}, {"^GSPC", "spglobal.com"},
                {"^NSEI", "nseindia.com"}, {"^BSESN", "bseindia.com"},
                {"APC.F", "apple.com"}, {"MSF.F", "microsoft.com"},
                {"NVD.F", "nvidia.com"}, {"AMZ.F", "amazon.com"},
                {"FB2A.F", "meta.com"}, {"ABEA.F", "alphabet.com"},
                {"TL0.F", "tesla.com"},
                {"AAPL", "apple.com"}, {"MSFT", "microsoft.com"},
                {"NVDA", "nvidia.com"}, {"AMZN", "amazon.com"},
                {"META", "meta.com"}, {"GOOGL", "alphabet.com"},
                {"TSLA", "tesla.com"},
            };

            auto it = symbol_domains.find(config.symbol);
            if (it != symbol_domains.end()) {
                std::filesystem::create_directories("assets/stocks", ec);

                std::string favicon_url = "https://www.google.com/s2/favicons?domain=" + it->second + "&sz=128";
                std::string logo_data;

                CURL* logo_curl = curl_easy_init();
                if (logo_curl) {
                    utils::configure_curl_defaults(logo_curl);
                    curl_easy_setopt(logo_curl, CURLOPT_URL, favicon_url.c_str());
                    curl_easy_setopt(logo_curl, CURLOPT_USERAGENT, "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36");
                    curl_easy_setopt(logo_curl, CURLOPT_WRITEFUNCTION, WriteCallback);
                    curl_easy_setopt(logo_curl, CURLOPT_WRITEDATA, &logo_data);

                    CURLcode logo_res = curl_easy_perform(logo_curl);
                    long logo_http = 0;
                    curl_easy_getinfo(logo_curl, CURLINFO_RESPONSE_CODE, &logo_http);
                    curl_easy_cleanup(logo_curl);

                    if (logo_res == CURLE_OK && logo_http == 200 && logo_data.size() > 200) {
                        std::string tmp_path = icon_path + ".tmp";
                        std::ofstream out(tmp_path, std::ios::binary);
                        if (out.is_open()) {
                            out.write(logo_data.data(), static_cast<std::streamsize>(logo_data.size()));
                            out.flush();
                            bool write_ok = out.good();
                            out.close();
                            if (write_ok) {
                                std::filesystem::rename(tmp_path, icon_path, ec);
                                if (!ec) {
                                    std::cout << "[Stock] Downloaded logo for " << config.symbol << " from " << it->second << "\n";
                                } else {
                                    std::filesystem::remove(tmp_path, ec);
                                }
                            } else {
                                std::filesystem::remove(tmp_path, ec);
                            }
                        }
                    } else {
                        std::cerr << "[Stock] Logo fetch failed for " << config.symbol << " (" << it->second << ")\n";
                    }
                }
            }
        }
    }

    // Remaining timeframes (1D already parsed above)
    struct RangeSpec { const char* label; const char* range; const char* interval; };
    constexpr RangeSpec ranges[] = {
        {"5D",  "5d",  "15m"},
        {"1M",  "1mo", "1d"},
        {"3M",  "3mo", "1wk"},
        {"6M",  "6mo", "1wk"},
        {"YTD", "ytd", "1d"},
        {"1Y",  "1y",  "1d"},
    };
    for (const auto& r : ranges) {
        auto c = fetch_single_range(curl, escaped_symbol, r.label, r.range, r.interval);
        if (c) {
            data.charts.push_back(std::move(c.value()));
        } else if (c.error() == StockError::NetworkError) {
            curl_easy_cleanup(curl);
            return std::unexpected(StockError::NetworkError);
        }
    }

    curl_easy_cleanup(curl);

    if (data.charts.empty()) {
        return std::unexpected(StockError::ParseError);
    }

    return data;
}

StockUpdateStatus StockModule::update_all_data() {
    std::vector<StockConfig> symbols_copy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        symbols_copy = symbols_;
    }

    if (symbols_copy.empty()) {
        return StockUpdateStatus::Success;
    }

    // Prune symbols that are no longer configured
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stock_data_.erase(
            std::remove_if(stock_data_.begin(), stock_data_.end(), [&](const StockData& d) {
                return std::none_of(symbols_copy.begin(), symbols_copy.end(),
                                    [&](const StockConfig& c) { return c.symbol == d.symbol; });
            }),
            stock_data_.end());
        if (current_index_ >= stock_data_.size()) {
            current_index_ = 0;
        }
    }

    size_t succeeded = 0;
    for (const auto& sym : symbols_copy) {
        auto res = fetch_stock(sym);
        if (res) {
            std::lock_guard<std::mutex> lock(mutex_);
            bool still_configured = std::any_of(symbols_.begin(), symbols_.end(),
                                                [&](const StockConfig& c) { return c.symbol == sym.symbol; });
            if (!still_configured) {
                continue;
            }
            succeeded++;

            std::string active_sym;
            if (current_index_ < stock_data_.size()) {
                active_sym = stock_data_[current_index_].symbol;
            }

            // Upsert immediately so the user sees charts as soon as the first symbol completes
            auto existing = std::find_if(stock_data_.begin(), stock_data_.end(),
                                         [&](const StockData& d) { return d.symbol == sym.symbol; });
            if (existing != stock_data_.end()) {
                *existing = std::move(res.value());
            } else {
                stock_data_.push_back(std::move(res.value()));
            }

            // Keep stock_data_ aligned with current symbols_ order
            std::unordered_map<std::string, size_t> order_map;
            for (size_t i = 0; i < symbols_.size(); ++i) {
                order_map[symbols_[i].symbol] = i;
            }
            std::stable_sort(stock_data_.begin(), stock_data_.end(),
                             [&](const StockData& a, const StockData& b) {
                                 auto ia = order_map.find(a.symbol);
                                 auto ib = order_map.find(b.symbol);
                                 size_t oa = (ia != order_map.end()) ? ia->second : SIZE_MAX;
                                 size_t ob = (ib != order_map.end()) ? ib->second : SIZE_MAX;
                                 return oa < ob;
                             });

            if (!active_sym.empty()) {
                for (size_t i = 0; i < stock_data_.size(); ++i) {
                    if (stock_data_[i].symbol == active_sym) {
                        current_index_ = i;
                        break;
                    }
                }
            }
        } else if (res.error() == StockError::NetworkError) {
            std::cerr << "[StockModule] Network error fetching " << sym.symbol
                      << " — aborting remaining symbols and preserving cached data.\n";
            break;
        } else {
            std::cerr << "[StockModule] Failed to parse stock data for: " << sym.symbol << "\n";
        }
    }

    if (succeeded == symbols_copy.size()) {
        return StockUpdateStatus::Success;
    }
    if (succeeded > 0) {
        return StockUpdateStatus::Partial;
    }
    return StockUpdateStatus::Failed;
}

void StockModule::next_stock() {
    std::lock_guard<std::mutex> lock(mutex_);
    manual_mode_ = true;
    manual_start_time_ = -1.0;
    if (stock_data_.empty()) return;
    current_index_ = (current_index_ + 1) % stock_data_.size();
    current_chart_index_ = 0;
    last_switch_time_ = -1.0;
    std::cout << "[Stock] Manual: next stock -> " << stock_data_[current_index_].symbol << "\n";
}

void StockModule::prev_stock() {
    std::lock_guard<std::mutex> lock(mutex_);
    manual_mode_ = true;
    manual_start_time_ = -1.0;
    if (stock_data_.empty()) return;
    current_index_ = (current_index_ + stock_data_.size() - 1) % stock_data_.size();
    current_chart_index_ = 0;
    last_switch_time_ = -1.0;
    std::cout << "[Stock] Manual: prev stock -> " << stock_data_[current_index_].symbol << "\n";
}

void StockModule::next_chart() {
    std::lock_guard<std::mutex> lock(mutex_);
    manual_mode_ = true;
    manual_start_time_ = -1.0;
    if (stock_data_.empty()) return;
    if (current_index_ >= stock_data_.size()) current_index_ = 0;
    const auto& data = stock_data_[current_index_];
    if (!data.charts.empty()) {
        current_chart_index_ = (current_chart_index_ + 1) % data.charts.size();
    }
    last_switch_time_ = -1.0;
    std::cout << "[Stock] Manual: next chart -> " << (data.charts.empty() ? "N/A" : data.charts[current_chart_index_].label) << "\n";
}

void StockModule::prev_chart() {
    std::lock_guard<std::mutex> lock(mutex_);
    manual_mode_ = true;
    manual_start_time_ = -1.0;
    if (stock_data_.empty()) return;
    if (current_index_ >= stock_data_.size()) current_index_ = 0;
    const auto& data = stock_data_[current_index_];
    if (!data.charts.empty()) {
        current_chart_index_ = (current_chart_index_ + data.charts.size() - 1) % data.charts.size();
    }
    last_switch_time_ = -1.0;
    std::cout << "[Stock] Manual: prev chart -> " << (data.charts.empty() ? "N/A" : data.charts[current_chart_index_].label) << "\n";
}

void StockModule::render(core::Renderer& renderer, TextRenderer& text_renderer, double time_sec) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (manual_mode_) {
        if (last_switch_time_ < 0.0) last_switch_time_ = time_sec;
        if (manual_start_time_ < 0.0) manual_start_time_ = time_sec;

        if (time_sec - manual_start_time_ > manual_timeout_sec_) {
            manual_mode_ = false;
            last_switch_time_ = time_sec;
            std::cout << "[Stock] Manual mode timeout — resuming auto-cycle\n";
        }
    }

    if (renderer.width() <= 0 || renderer.height() <= 0) return;

    if (stock_data_.empty()) {
        text_renderer.set_pixel_size(0, 32);
        if (auto glyphs = text_renderer.shape_text("Waiting for stock data...")) {
            renderer.draw_text(glyphs.value(), 0.44f, 0.45f, 1.0f, 0.4f, 0.4f, 0.4f, 1.0f);
        }
        return;
    }

    if (current_index_ >= stock_data_.size()) {
        current_index_ = 0;
    }

    double display_duration_per_chart = 3.0;
    size_t active_chart_idx = 0;

    if (manual_mode_) {
        active_chart_idx = current_chart_index_;
    } else if (!stock_data_[current_index_].charts.empty()) {
        double display_duration_per_stock = display_duration_per_chart * stock_data_[current_index_].charts.size();
        if (time_sec - last_switch_time_ > display_duration_per_stock) {
            current_index_ = (current_index_ + 1) % stock_data_.size();
            last_switch_time_ = time_sec;
        }
    }

    if (current_index_ >= stock_data_.size()) {
        current_index_ = 0;
    }

    const auto& data = stock_data_[current_index_];
    if (data.charts.empty()) return;

    double local_time = std::max(0.0, time_sec - last_switch_time_);
    if (!manual_mode_) {
        active_chart_idx = static_cast<size_t>(local_time / display_duration_per_chart) % data.charts.size();
    }

    if (active_chart_idx >= data.charts.size()) {
        active_chart_idx = 0;
    }
    if (current_chart_index_ >= data.charts.size()) {
        current_chart_index_ = 0;
    }

    double chart_local_time = std::fmod(local_time, display_duration_per_chart);

    float morph_progress = std::min(1.0, chart_local_time / 0.6);
    float morph_ease = 1.0f - std::pow(1.0f - morph_progress, 3.0f);

    float alpha = 1.0f;
    float y_offset = 0.0f;
    if (active_chart_idx == 0 && chart_local_time < 0.6) {
        float entry_progress = chart_local_time / 0.6;
        float entry_ease = 1.0f - std::pow(1.0f - entry_progress, 3.0f);
        alpha = entry_ease;
        y_offset = (1.0f - entry_ease) * 0.1f;
        morph_ease = 1.0f;
    }

    size_t prev_chart_idx = (active_chart_idx + data.charts.size() - 1) % data.charts.size();
    const auto& active_chart = data.charts[active_chart_idx];
    const auto& prev_chart = data.charts[prev_chart_idx];

    float base_x = 0.44f;
    float current_y = 0.15f + y_offset;

    // --- Stock Icon / Logo ---
    float icon_size = 0.08f;
    bool has_icon = false;
    uint32_t tex_id = 0;

    std::string safe_sym = sanitize_symbol_filename(data.symbol);
    if (!safe_sym.empty()) {
        if (icon_textures_.count(data.symbol)) {
            tex_id = icon_textures_[data.symbol];
            has_icon = (tex_id > 0);
        } else if (!icon_attempted_[data.symbol]) {
            std::string path = "assets/stocks/" + safe_sym + ".png";
            std::error_code ec;
            if (std::filesystem::exists(path, ec) && std::filesystem::file_size(path, ec) > 0) {
                ImageLoader loader;
                if (loader.load(path)) {
                    tex_id = renderer.create_texture(loader.get_rgba_data().data(), loader.width(), loader.height(), loader.channels());
                    icon_textures_[data.symbol] = tex_id;
                    has_icon = (tex_id > 0);
                    std::cout << "[Stock] Successfully loaded logo for " << data.symbol << std::endl;
                } else {
                    std::cerr << "[Stock] Failed to load STB image for " << data.symbol << " at " << path << std::endl;
                    icon_attempted_[data.symbol] = true;
                    if (std::filesystem::file_size(path, ec) < 2048) {
                        std::cerr << "[Stock] File too small, deleting " << path << std::endl;
                        std::filesystem::remove(path, ec);
                    }
                }
            }
        }
    }

    float title_x = base_x;
    if (has_icon) {
        float aspect = static_cast<float>(renderer.width()) / renderer.height();
        renderer.draw_quad(tex_id, base_x, current_y - 0.06f, icon_size, icon_size * aspect, 1.0f, 1.0f, 1.0f, alpha);
        title_x += icon_size + 0.02f;
    }

    // 1. Draw Symbol
    text_renderer.set_pixel_size(0, 85);
    if (auto glyphs = text_renderer.shape_text(data.symbol)) {
        renderer.draw_text(glyphs.value(), title_x, current_y, 1.0f, 1.0f, 1.0f, 1.0f, alpha);
    }

    // Draw Name
    current_y += 0.06f;
    text_renderer.set_pixel_size(0, 32);
    if (auto glyphs = text_renderer.shape_text(data.name)) {
        renderer.draw_text(glyphs.value(), title_x, current_y, 1.0f, 0.6f, 0.6f, 0.6f, alpha);
    }

    current_y += 0.14f;

    // 2. Draw Price
    char price_buf[32];
    snprintf(price_buf, sizeof(price_buf), "%s%.2f", data.currency_symbol.c_str(), data.current_price);
    text_renderer.set_pixel_size(0, 160);
    float price_w = 0.0f;
    if (auto glyphs = text_renderer.shape_text(price_buf)) {
        for (const auto& g : glyphs.value()) price_w += g.advance / static_cast<float>(renderer.width());
        renderer.draw_text(glyphs.value(), base_x, current_y, 1.0f, 1.0f, 1.0f, 1.0f, alpha);
    }

    // 3. Draw Interpolated Change % and Timeframe Label
    float current_change = prev_chart.change_percent * (1.0f - morph_ease) + active_chart.change_percent * morph_ease;

    char change_buf[32];
    snprintf(change_buf, sizeof(change_buf), "%s%.2f%%", current_change >= 0 ? "+" : "", current_change);
    text_renderer.set_pixel_size(0, 64);

    float r = current_change >= 0 ? 0.2f : 1.0f;
    float g = current_change >= 0 ? 0.8f : 0.3f;
    float b = 0.3f;

    float change_x = base_x + price_w + 0.04f;
    if (auto glyphs = text_renderer.shape_text(change_buf)) {
        renderer.draw_text(glyphs.value(), change_x, current_y - 0.04f, 1.0f, r, g, b, alpha);
    }

    float label_alpha = alpha * (0.5f + 0.5f * (1.0f - std::abs(1.0f - 2.0f * morph_ease)));
    if (morph_ease == 1.0f) label_alpha = alpha;

    text_renderer.set_pixel_size(0, 28);
    if (auto glyphs = text_renderer.shape_text(active_chart.label + " Change")) {
        renderer.draw_text(glyphs.value(), change_x, current_y + 0.01f, 1.0f, 0.5f, 0.5f, 0.5f, label_alpha);
    }

    current_y += 0.12f;

    // 4. Draw Interpolated Sparkline and Scales
    if (active_chart.prices.size() > 2 && prev_chart.prices.size() == active_chart.prices.size()) {
        float chart_w = 0.50f;
        float chart_h = 0.40f;

        constexpr size_t MAX_CHART = 200;
        size_t n = std::min(active_chart.prices.size(), MAX_CHART);
        float interp_prices[MAX_CHART];
        for (size_t i = 0; i < n; i++) {
            interp_prices[i] = prev_chart.prices[i] * (1.0f - morph_ease) + active_chart.prices[i] * morph_ease;
        }

        float min_p = interp_prices[0], max_p = interp_prices[0];
        for (size_t i = 1; i < n; i++) {
            if (interp_prices[i] < min_p) min_p = interp_prices[i];
            if (interp_prices[i] > max_p) max_p = interp_prices[i];
        }

        float pad = (max_p - min_p) * 0.1f;
        if (pad < 0.01f) pad = 1.0f;
        min_p -= pad; max_p += pad;

        float points[MAX_CHART * 2];
        for (size_t i = 0; i < n; i++) {
            points[i * 2]     = base_x + (static_cast<float>(i) / (n - 1)) * chart_w;
            points[i * 2 + 1] = current_y + chart_h - ((interp_prices[i] - min_p) / (max_p - min_p)) * chart_h;
        }

        renderer.draw_line_strip(points, n * 2, r, g, b, alpha, 5.0f);

        text_renderer.set_pixel_size(0, 24);

        char max_buf[16]; snprintf(max_buf, sizeof(max_buf), "%.2f", max_p);
        if (auto glyphs = text_renderer.shape_text(max_buf)) {
            renderer.draw_text(glyphs.value(), base_x + chart_w + 0.01f, current_y, 1.0f, 0.6f, 0.6f, 0.6f, alpha);
        }

        char mid_buf[16]; snprintf(mid_buf, sizeof(mid_buf), "%.2f", min_p + (max_p - min_p) / 2.0f);
        if (auto glyphs = text_renderer.shape_text(mid_buf)) {
            renderer.draw_text(glyphs.value(), base_x + chart_w + 0.01f, current_y + chart_h / 2.0f, 1.0f, 0.4f, 0.4f, 0.4f, alpha);
        }

        char min_buf[16]; snprintf(min_buf, sizeof(min_buf), "%.2f", min_p);
        if (auto glyphs = text_renderer.shape_text(min_buf)) {
            renderer.draw_text(glyphs.value(), base_x + chart_w + 0.01f, current_y + chart_h - 0.02f, 1.0f, 0.6f, 0.6f, 0.6f, alpha);
        }

        if (auto glyphs = text_renderer.shape_text("Start")) {
            renderer.draw_text(glyphs.value(), base_x, current_y + chart_h + 0.04f, 1.0f, 0.5f, 0.5f, 0.5f, alpha);
        }
        if (auto glyphs = text_renderer.shape_text("Now")) {
            renderer.draw_text(glyphs.value(), base_x + chart_w - 0.05f, current_y + chart_h + 0.04f, 1.0f, 0.5f, 0.5f, 0.5f, alpha);
        }
    }
}

bool StockModule::is_empty() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stock_data_.empty();
}

bool StockModule::is_manual_mode() const {
    return manual_mode_;
}

size_t StockModule::get_current_index() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_index_;
}

void StockModule::clear_and_inject_test_data(const std::vector<StockData>& data) {
    std::lock_guard<std::mutex> lock(mutex_);
    stock_data_ = data;
    current_index_ = 0;
    current_chart_index_ = 0;
}

} // namespace nuc_display::modules
