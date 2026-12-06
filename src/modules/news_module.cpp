#include "news_module.hpp"
#include "text_renderer.hpp"
#include "../core/renderer.hpp"
#include "utils/network_utils.hpp"

#include <algorithm>
#include <cmath>
#include <curl/curl.h>
#include <iostream>
#include <sstream>

namespace nuc_display::modules {

namespace {

std::string extract_source_from_url(const std::string& url) {
    if (url.find("news.google.com") != std::string::npos) return "Google News";
    if (url.find("bbc.co.uk") != std::string::npos || url.find("bbc.com") != std::string::npos) return "BBC News";

    size_t scheme_pos = url.find("://");
    size_t start = (scheme_pos != std::string::npos) ? (scheme_pos + 3) : 0;
    size_t end = url.find('/', start);
    std::string host = (end == std::string::npos) ? url.substr(start) : url.substr(start, end - start);
    if (host.rfind("www.", 0) == 0) host = host.substr(4);
    if (host.rfind("feeds.", 0) == 0) host = host.substr(6);
    return host.empty() ? "RSS Feed" : host;
}

void append_utf8(std::string& out, uint32_t cp) {
    if (cp == 0 || cp > 0x10FFFF) return;
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

std::string decode_html_entities(const std::string& raw) {
    std::string clean;
    clean.reserve(raw.size());
    for (size_t i = 0; i < raw.length(); ++i) {
        if (raw[i] == '&') {
            auto semi = raw.find(';', i);
            if (semi != std::string::npos && semi - i <= 12) {
                std::string entity = raw.substr(i, semi - i + 1);
                if (entity == "&amp;") clean += '&';
                else if (entity == "&lt;") clean += '<';
                else if (entity == "&gt;") clean += '>';
                else if (entity == "&apos;" || entity == "&#39;") clean += '\'';
                else if (entity == "&quot;") clean += '"';
                else if (entity == "&nbsp;") clean += ' ';
                else if (entity == "&mdash;") clean += "\xE2\x80\x94";
                else if (entity == "&ndash;") clean += "\xE2\x80\x93";
                else if (entity == "&rsquo;") clean += "\xE2\x80\x99";
                else if (entity == "&lsquo;") clean += "\xE2\x80\x98";
                else if (entity == "&rdquo;") clean += "\xE2\x80\x9D";
                else if (entity == "&ldquo;") clean += "\xE2\x80\x9C";
                else if (entity == "&hellip;") clean += "\xE2\x80\xA6";
                else if (entity.size() > 3 && entity[1] == '#') {
                    try {
                        uint32_t cp = 0;
                        if (entity[2] == 'x' || entity[2] == 'X') {
                            cp = std::stoul(entity.substr(3, entity.size() - 4), nullptr, 16);
                        } else {
                            cp = std::stoul(entity.substr(2, entity.size() - 3), nullptr, 10);
                        }
                        if (cp >= 32 && cp <= 0x10FFFF) {
                            append_utf8(clean, cp);
                        }
                    } catch (...) {
                        clean += entity;
                    }
                } else {
                    clean += entity;
                }
                i = semi;
                continue;
            }
        }
        clean += raw[i];
    }
    return clean;
}

std::string strip_cdata(std::string s) {
    if (s.find("<![CDATA[") == 0) {
        auto cdata_end = s.find("]]>");
        if (cdata_end != std::string::npos && cdata_end >= 9) {
            return s.substr(9, cdata_end - 9);
        }
    }
    return s;
}

} // namespace

NewsModule::NewsModule() {}

NewsModule::~NewsModule() {}

size_t NewsModule::WriteCallback(void* contents, size_t size, size_t nmemb, void* userp) {
    static_cast<std::string*>(userp)->append(static_cast<char*>(contents), size * nmemb);
    return size * nmemb;
}

bool NewsModule::update_headlines(const std::vector<std::string>& urls) {
    if (urls.empty()) {
        std::lock_guard<std::mutex> lock(mutex_);
        headlines_.clear();
        cache_.index = -1;
        cache_.lines.clear();
        return true;
    }

    constexpr size_t MAX_PER_FEED = 10;
    constexpr size_t MAX_TOTAL = 25;
    std::vector<NewsItem> all_items;
    std::string fallback_user_agent = "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";

    for (const auto& url : urls) {
        if (all_items.size() >= MAX_TOTAL) break;

        CURL* curl = curl_easy_init();
        if (!curl) continue;

        std::string readBuffer;
        utils::configure_curl_defaults(curl);
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &readBuffer);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, fallback_user_agent.c_str());

        CURLcode res = curl_easy_perform(curl);
        long http_code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        curl_easy_cleanup(curl);

        if (res != CURLE_OK) {
            std::cerr << "[NewsModule] CURL error for " << url << ": " << curl_easy_strerror(res) << "\n";
            continue;
        }

        if (http_code != 200) {
            std::cerr << "[NewsModule] HTTP error " << http_code << " for " << url << "\n";
            continue;
        }

        if (readBuffer.empty()) {
            std::cerr << "[NewsModule] Received empty response from " << url << "\n";
            continue;
        }

        size_t feed_count = 0;
        std::string::size_type pos = 0;
        while ((pos = readBuffer.find("<item", pos)) != std::string::npos) {
            if (pos + 5 >= readBuffer.size() ||
                (readBuffer[pos + 5] != '>' && !std::isspace(static_cast<unsigned char>(readBuffer[pos + 5])))) {
                pos += 5;
                continue;
            }
            auto open_end = readBuffer.find('>', pos);
            if (open_end == std::string::npos) break;

            auto end_pos = readBuffer.find("</item>", open_end);
            if (end_pos == std::string::npos) break;

            std::string item_block = readBuffer.substr(open_end + 1, end_pos - (open_end + 1));
            NewsItem item;

            auto title_start = item_block.find("<title>");
            if (title_start != std::string::npos) {
                title_start += 7;
                auto title_end = item_block.find("</title>", title_start);
                if (title_end != std::string::npos && title_end >= title_start) {
                    std::string raw_title = strip_cdata(item_block.substr(title_start, title_end - title_start));
                    item.title = decode_html_entities(raw_title);
                }
            }

            auto src_start = item_block.find("<source");
            if (src_start != std::string::npos) {
                auto tag_end = item_block.find(">", src_start);
                auto src_end = item_block.find("</source>", src_start);
                if (tag_end != std::string::npos && src_end != std::string::npos && tag_end < src_end) {
                    std::string raw_src = strip_cdata(item_block.substr(tag_end + 1, src_end - tag_end - 1));
                    item.source = decode_html_entities(raw_src);
                }
            }
            if (item.source.empty()) {
                item.source = extract_source_from_url(url);
            }

            if (!item.title.empty()) {
                all_items.push_back(std::move(item));
                feed_count++;
            }
            pos = end_pos + 7;
            if (feed_count >= MAX_PER_FEED || all_items.size() >= MAX_TOTAL) break;
        }
    }

    if (!all_items.empty()) {
        std::lock_guard<std::mutex> lock(mutex_);
        headlines_ = std::move(all_items);
        cache_.index = -1;
        cache_.lines.clear();
        std::cout << "[NewsModule] Successfully fetched " << headlines_.size() << " headlines across configured feeds.\n";
        return true;
    }

    std::cerr << "[NewsModule] Failed to fetch headlines from all sources.\n";
    return false;
}

static std::vector<std::string> wrap_news_text(const std::string& text, size_t max_chars) {
    std::vector<std::string> lines;
    std::istringstream words(text);
    std::string word;
    std::string current_line;

    while (words >> word) {
        if (current_line.empty()) {
            current_line = word;
        } else if (current_line.length() + 1 + word.length() <= max_chars) {
            current_line += " " + word;
        } else {
            lines.push_back(current_line);
            current_line = word;
        }
    }
    if (!current_line.empty()) {
        lines.push_back(current_line);
    }
    return lines;
}

void NewsModule::render(core::Renderer& renderer, TextRenderer& text_renderer,
                        float x, float y, float w, float h, double time_sec) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (headlines_.empty()) return;
    if (renderer.width() <= 0 || renderer.height() <= 0) return;

    text_renderer.set_pixel_size(0, 22);
    if (auto glyphs = text_renderer.shape_text("Headlines")) {
        renderer.draw_text(glyphs.value(), x, y, 1.0f, 0.5f, 0.5f, 0.5f, 1.0f);
    }

    const double cycle_duration = 12.0;
    int headline_idx = static_cast<int>(time_sec / cycle_duration) % static_cast<int>(headlines_.size());
    double phase_time = std::fmod(time_sec, cycle_duration);

    const auto& item = headlines_[headline_idx];
    float line_height = 0.035f;

    if (cache_.index != headline_idx) {
        std::string prefix = "- ";
        std::string full_text = prefix + item.title + " (" + item.source + ")";
        auto lines = wrap_news_text(full_text, 54);

        cache_.lines.clear();
        text_renderer.set_pixel_size(0, 24);
        for (const auto& line : lines) {
            if (auto glyphs_opt = text_renderer.shape_text(line)) {
                cache_.lines.push_back(std::move(glyphs_opt.value()));
            }
        }
        cache_.block_h = cache_.lines.size() * line_height;
        cache_.index = headline_idx;
    }

    float block_h = cache_.block_h;
    float center_y_base = y + (h - block_h) * 0.5f + 0.02f;
    float current_y = center_y_base;
    float alpha = 1.0f;

    if (block_h > h - 0.03f) {
        float max_scroll = block_h - (h - 0.05f);
        if (phase_time > 2.0 && phase_time <= 11.0) {
            float scroll_progress = static_cast<float>((phase_time - 2.0) / 9.0);
            current_y = y + 0.02f - (scroll_progress * max_scroll);
        } else if (phase_time > 11.0) {
            current_y = y + 0.02f - max_scroll;
        } else {
            current_y = y + 0.02f;
        }

        if (phase_time < 1.0) {
            float t = static_cast<float>(phase_time);
            t = 1.0f - std::pow(1.0f - t, 3.0f);
            current_y = (y + 0.02f) + (1.0f - t) * (h * 0.4f);
            alpha = t;
        } else if (phase_time > 11.0) {
            float t = static_cast<float>(phase_time - 11.0);
            t = t * t * t;
            current_y = (y + 0.02f - max_scroll) - t * (h * 0.4f);
            alpha = 1.0f - t;
        }
    } else {
        if (phase_time < 1.0) {
            float t = static_cast<float>(phase_time);
            t = 1.0f - std::pow(1.0f - t, 3.0f);
            current_y = center_y_base + (1.0f - t) * (h * 0.4f);
            alpha = t;
        } else if (phase_time > 11.0) {
            float t = static_cast<float>(phase_time - 11.0);
            t = t * t * t;
            current_y = center_y_base - t * (h * 0.4f);
            alpha = 1.0f - t;
        }
    }

    glEnable(GL_SCISSOR_TEST);
    int vp_x = static_cast<int>(x * renderer.width());
    int vp_y = static_cast<int>((1.0f - (y + h)) * renderer.height());
    int vp_w = std::max(0, static_cast<int>(w * renderer.width()));
    int vp_h = std::max(0, static_cast<int>((h - 0.02f) * renderer.height()));
    glScissor(vp_x, vp_y, vp_w, vp_h);

    float draw_y = current_y;
    for (const auto& glyph_line : cache_.lines) {
        renderer.draw_text(glyph_line, x, draw_y, 1.0f, 0.8f, 0.8f, 0.8f, alpha);
        draw_y += line_height;
    }

    glDisable(GL_SCISSOR_TEST);
}

bool NewsModule::is_empty() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return headlines_.empty();
}

} // namespace nuc_display::modules
