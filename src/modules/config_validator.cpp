#include "modules/config_validator.hpp"
#include "utils/time_utils.hpp"

#include <cctype>
#include <set>
#include <sstream>

namespace nuc_display::modules {

std::vector<std::string> ConfigValidator::validate(const AppConfig& config) {
    std::vector<std::string> errors;

    // 1. Location validation
    if (config.location.lat < -90.0f || config.location.lat > 90.0f) {
        errors.push_back("location.lat out of range [-90, 90]: " + std::to_string(config.location.lat));
    }
    if (config.location.lon < -180.0f || config.location.lon > 180.0f) {
        errors.push_back("location.lon out of range [-180, 180]: " + std::to_string(config.location.lon));
    }

    // 2. Stock validation
    if (config.stocks.empty()) {
        errors.push_back("No stock symbols configured.");
    }

    // 3. Key uniqueness check
    // Note: Multiple videos may intentionally share the same start_trigger key (grouped toggle),
    // but a start_trigger cannot collide with any global, stock, or video navigation key.
    std::set<uint16_t> used_non_trigger_keys;
    auto check_non_trigger_key = [&](uint16_t code, const std::string& context) {
        if (code == 0) return;
        if (!used_non_trigger_keys.insert(code).second) {
            errors.push_back("Duplicate key binding: '" + key_code_to_name(code) + "' (code " + std::to_string(code) + ") in " + context);
        }
    };

    if (config.global_keys.hide_videos) {
        check_non_trigger_key(*config.global_keys.hide_videos, "global_keys.hide_videos");
    }

    if (config.stock_keys.next_stock) check_non_trigger_key(*config.stock_keys.next_stock, "stock_keys.next_stock");
    if (config.stock_keys.prev_stock) check_non_trigger_key(*config.stock_keys.prev_stock, "stock_keys.prev_stock");
    if (config.stock_keys.next_chart) check_non_trigger_key(*config.stock_keys.next_chart, "stock_keys.next_chart");
    if (config.stock_keys.prev_chart) check_non_trigger_key(*config.stock_keys.prev_chart, "stock_keys.prev_chart");

    for (size_t i = 0; i < config.videos.size(); ++i) {
        const auto& v = config.videos[i];
        std::string ctx = "videos[" + std::to_string(i) + "]";
        if (v.keys.next) check_non_trigger_key(*v.keys.next, ctx + ".keys.next");
        if (v.keys.prev) check_non_trigger_key(*v.keys.prev, ctx + ".keys.prev");
        if (v.keys.skip_forward) check_non_trigger_key(*v.keys.skip_forward, ctx + ".keys.skip_forward");
        if (v.keys.skip_backward) check_non_trigger_key(*v.keys.skip_backward, ctx + ".keys.skip_backward");
    }

    // Helper for validating normalized rectangles [0..1]
    auto validate_rect = [&](const std::string& prefix, const std::string& field_prefix,
                             float x, float y, float w, float h) {
        auto in_01 = [](float val) { return val >= 0.0f && val <= 1.0f; };
        if (!in_01(x)) errors.push_back(prefix + "." + field_prefix + "x out of range [0.0, 1.0]: " + std::to_string(x));
        if (!in_01(y)) errors.push_back(prefix + "." + field_prefix + "y out of range [0.0, 1.0]: " + std::to_string(y));
        if (!in_01(w) || w <= 0.0f) {
            errors.push_back(prefix + "." + field_prefix + "w out of range (0.0, 1.0]: " + std::to_string(w));
        }
        if (!in_01(h) || h <= 0.0f) {
            errors.push_back(prefix + "." + field_prefix + "h out of range (0.0, 1.0]: " + std::to_string(h));
        }
        if (in_01(x) && in_01(w) && w > 0.0f && (x + w) > 1.001f) {
            errors.push_back(prefix + "." + field_prefix + "x + w exceeds 1.0");
        }
        if (in_01(y) && in_01(h) && h > 0.0f && (y + h) > 1.001f) {
            errors.push_back(prefix + "." + field_prefix + "y + h exceeds 1.0");
        }
    };

    // 4. Per-video validation
    for (size_t i = 0; i < config.videos.size(); ++i) {
        const auto& v = config.videos[i];
        std::string ctx = "videos[" + std::to_string(i) + "]";

        if (v.enabled && v.playlists.empty()) {
            errors.push_back(ctx + ": enabled but has no playlists.");
        }

        validate_rect(ctx, "", v.x, v.y, v.w, v.h);

        for (size_t p_idx = 0; p_idx < v.playlists.size(); ++p_idx) {
            const auto& p = v.playlists[p_idx];
            std::string p_ctx = ctx + ".playlists[" + std::to_string(p_idx) + "]";
            validate_rect(p_ctx, "src_", p.src_x, p.src_y, p.src_w, p.src_h);
        }

        if (v.start_trigger_key > 0 && used_non_trigger_keys.count(v.start_trigger_key) > 0) {
            errors.push_back("Duplicate key binding: '" + key_code_to_name(v.start_trigger_key) + "' (code " + std::to_string(v.start_trigger_key) + ") in " + ctx + ".start_trigger");
        }
    }

    // 5. Camera validation
    for (size_t i = 0; i < config.cameras.size(); ++i) {
        const auto& c = config.cameras[i];
        std::string ctx = "cameras[" + std::to_string(i) + "]";
        if (c.width <= 0) errors.push_back(ctx + ".width must be > 0");
        if (c.height <= 0) errors.push_back(ctx + ".height must be > 0");
        if (c.fps <= 0) errors.push_back(ctx + ".fps must be > 0");
        validate_rect(ctx, "", c.x, c.y, c.w, c.h);
        validate_rect(ctx, "src_", c.src_x, c.src_y, c.src_w, c.src_h);
    }

    // 6. Layout validation
    for (size_t i = 0; i < config.layout.size(); ++i) {
        const auto& l = config.layout[i];
        if (l.type == LayoutType::Video &&
            (l.video_index < 0 || l.video_index >= static_cast<int>(config.videos.size()))) {
            errors.push_back("layout[" + std::to_string(i) + "].video_index out of bounds: " + std::to_string(l.video_index));
        }
        if (l.type == LayoutType::Camera &&
            (l.camera_index < 0 || l.camera_index >= static_cast<int>(config.cameras.size()))) {
            errors.push_back("layout[" + std::to_string(i) + "].camera_index out of bounds: " + std::to_string(l.camera_index));
        }
    }

    // 7. Power save validation
    if (config.power_save.enabled) {
        auto validate_time = [&](const std::string& time_str, const std::string& name) {
            if (time_str.length() != 5 || time_str[2] != ':') {
                errors.push_back("power_save." + name + " must be in 'HH:MM' format: " + time_str);
                return;
            }
            for (size_t idx : {0, 1, 3, 4}) {
                if (!std::isdigit(static_cast<unsigned char>(time_str[idx]))) {
                    errors.push_back("power_save." + name + " is not a valid time: " + time_str);
                    return;
                }
            }
            if (utils::parse_time_to_minutes(time_str) < 0) {
                errors.push_back("power_save." + name + " contains invalid time: " + time_str);
            }
        };
        validate_time(config.power_save.start_time, "start_time");
        validate_time(config.power_save.end_time, "end_time");
    }

    return errors;
}

} // namespace nuc_display::modules
