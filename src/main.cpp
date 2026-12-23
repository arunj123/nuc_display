#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <curl/curl.h>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <thread>
#include <vector>

#include "core/display_manager.hpp"
#include "core/renderer.hpp"
#include "modules/camera_module.hpp"
#include "modules/config_module.hpp"
#include "modules/config_validator.hpp"
#include "modules/http_server_module.hpp"
#include "modules/input_module.hpp"
#include "modules/news_module.hpp"
#include "modules/performance_monitor.hpp"
#include "modules/screenshot_module.hpp"
#include "modules/stock_module.hpp"
#include "modules/text_renderer.hpp"
#include "modules/video_decoder.hpp"
#include "modules/weather_module.hpp"
#include "utils/network_utils.hpp"
#include "utils/thread_pool.hpp"
#include "utils/time_utils.hpp"

using namespace nuc_display;

namespace {

std::atomic<bool> g_running{true};
std::atomic<bool> g_screenshot_requested{false};
std::atomic<bool> g_config_reload_requested{false};

void sigint_handler(int) {
    g_running = false;
}

void sigusr1_handler(int) {
    g_screenshot_requested = true;
}

struct CurlGlobalGuard {
    CurlGlobalGuard() { curl_global_init(CURL_GLOBAL_ALL); }
    ~CurlGlobalGuard() { curl_global_cleanup(); }
    CurlGlobalGuard(const CurlGlobalGuard&) = delete;
    CurlGlobalGuard& operator=(const CurlGlobalGuard&) = delete;
};

struct NetworkRefreshState {
    bool online = true;
    bool force_immediate = false;
    int failure_count = 0;
    uint64_t task_gen = 0;
    std::chrono::steady_clock::time_point next_attempt = std::chrono::steady_clock::now();

    void mark_success(std::chrono::steady_clock::time_point now, std::chrono::seconds normal_interval) {
        online = true;
        force_immediate = false;
        failure_count = 0;
        next_attempt = now + normal_interval;
    }

    void mark_failure(std::chrono::steady_clock::time_point now) {
        online = false;
        if (force_immediate) {
            force_immediate = false;
            failure_count = 0;
            next_attempt = now;
            return;
        }
        int backoff_sec = std::min(30, 5 * (1 << std::min(failure_count, 3)));
        failure_count++;
        next_attempt = now + std::chrono::seconds(backoff_sec);
    }
};

} // namespace

int main(int argc, char** argv) {
    std::string config_path = "config.json";
    bool enable_http_server = false;
    int http_server_port = 8080;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--config" && i + 1 < argc) {
            config_path = argv[i + 1];
            i++;
        } else if (std::string(argv[i]) == "--http-server") {
            enable_http_server = true;
        } else if (std::string(argv[i]) == "--http-port" && i + 1 < argc) {
            try {
                http_server_port = std::stoi(argv[i + 1]);
            } catch (...) {
                std::cerr << "Invalid port: " << argv[i + 1] << ". Defaulting to 8080.\n";
            }
            i++;
        }
    }

    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGINT, sigint_handler);
    std::signal(SIGTERM, sigint_handler);
    std::signal(SIGUSR1, sigusr1_handler);
    CurlGlobalGuard curl_guard;

    std::cout << "Starting NUC Display Engine (C++23 Modernized)...\n";

    // 1. Initialize Display Manager
    bool headless_mode = false;
    auto dm_result = core::DisplayManager::create();
    if (!dm_result) {
        if (dm_result.error() == core::DisplayError::DrmConnectorFailed ||
            dm_result.error() == core::DisplayError::DrmOpenFailed) {
            std::cerr << "[Core] Display hardware not available. Entering Headless Mode (Logic Only).\n";
            headless_mode = true;
        } else {
            std::cerr << "[Core] Failed to initialize Display Manager: "
                      << core::error_to_string(dm_result.error()) << "\n";
            return 1;
        }
    }

    std::unique_ptr<core::DisplayManager> display;
    if (!headless_mode) {
        display = std::move(dm_result.value());
        std::cout << "[Core] Display Engine Running at " << display->width() << "x" << display->height() << "\n";
    }

    // 1.5 Load Configuration
    auto config_module = std::make_unique<modules::ConfigModule>();
    auto app_config_res = config_module->load_or_create_config(config_path);
    if (!app_config_res) {
        std::cerr << "[Core] Fatal Config Error! Cannot proceed.\n";
        return 1;
    }
    auto app_config = app_config_res.value();

    // 1.6 Validate Configuration
    auto config_errors = modules::ConfigValidator::validate(app_config);
    if (!config_errors.empty()) {
        std::cerr << "[Config] " << config_errors.size() << " validation error(s):\n";
        for (const auto& err : config_errors) {
            std::cerr << "  - " << err << "\n";
        }
    }

    // 2. Initialize Modular Components
    auto renderer = std::make_unique<core::Renderer>();
    if (!headless_mode) {
        renderer->init(display->width(), display->height());

        // Correction for flipped/rotated display (0, 90, 180, 270)
        renderer->set_rotation(0);
        renderer->set_flip(false, false);
    }

    // Text Rendering
    auto text_renderer = std::make_unique<modules::TextRenderer>();
    if (auto res = text_renderer->load("assets/fonts/ubuntu.ttf"); !res) {
        std::cerr << "[Core] Failed to load Ubuntu font. Text rendering will fail.\n";
    }

    // Weather, Screenshot, Stock, News Modules
    auto weather_module = std::make_unique<modules::WeatherModule>();
    std::optional<modules::WeatherData> weather_data;
    auto screenshot_module = std::make_unique<modules::ScreenshotModule>();

    auto stock_module = std::make_unique<modules::StockModule>();
    for (const auto& s : app_config.stocks) {
        stock_module->add_symbol(s.symbol, s.name, s.currency_symbol);
    }

    auto news_module = std::make_unique<modules::NewsModule>();

    // Video Decoding (Hardware Accelerated) - Multi-instance support
    std::vector<std::unique_ptr<modules::VideoDecoder>> video_decoders;
    std::vector<bool> video_started;
    auto init_video_decoders = [&](bool start_paused) {
        for (size_t idx = 0; idx < app_config.videos.size(); ++idx) {
            const auto& v_config = app_config.videos[idx];
            if (!v_config.enabled || v_config.playlists.empty()) {
                video_decoders.push_back(nullptr);
                video_started.push_back(false);
                if (!v_config.enabled) {
                    std::cout << "[Core] Video region index " << idx << " is disabled.\n";
                } else {
                    std::cerr << "[Core] No videos defined for configured video region " << idx << ".\n";
                }
                continue;
            }

            auto decoder = std::make_unique<modules::VideoDecoder>();
            if (display) {
#ifdef PLATFORM_RPI
                decoder->init_v4l2(display->drm_fd());
#else
                decoder->init_vaapi(display->drm_fd());
#endif
            }
            decoder->set_audio_enabled(v_config.audio_enabled);
            if (v_config.audio_enabled) {
                decoder->init_audio(v_config.audio_device);
            }
            if (start_paused) {
                decoder->set_paused(true, 0.0);
            }

            if (v_config.start_trigger_key == 0) {
                decoder->load_playlist(v_config.playlists);
                video_started.push_back(true);
            } else {
                std::cout << "[Core] Video region index " << idx << " waiting for key '"
                          << v_config.start_trigger_name << "' to start.\n";
                video_started.push_back(false);
            }
            video_decoders.push_back(std::move(decoder));
        }
    };
    init_video_decoders(false);

    // Camera Modules (V4L2) - aligned 1:1 with app_config.cameras indices
    std::vector<std::unique_ptr<modules::CameraModule>> cameras;
    std::vector<modules::CameraConfig> camera_configs_copy;
    std::vector<std::chrono::steady_clock::time_point> camera_last_retry;
    auto init_cameras = [&]() {
        auto init_tp = std::chrono::steady_clock::now();
        for (const auto& c_config : app_config.cameras) {
            camera_configs_copy.push_back(c_config);
            camera_last_retry.push_back(init_tp);
            if (!c_config.enabled) {
                cameras.push_back(nullptr);
                continue;
            }
            auto cam = std::make_unique<modules::CameraModule>();
            if (cam->open(c_config)) {
                std::cout << "[Core] Camera opened: " << cam->device_name()
                          << " (" << cam->device_path() << ")\n";
            } else {
                std::cout << "[Core] Camera not available yet (will retry via hot-plug).\n";
            }
            cameras.push_back(std::move(cam));
        }
    };
    init_cameras();

    // Performance Monitor & Input Module
    auto perf_monitor = std::make_unique<modules::PerformanceMonitor>();
    auto input_module = std::make_unique<modules::InputModule>();
    input_module->start();

    // Initialize Web Server
    std::unique_ptr<modules::HttpServerModule> http_server;
    if (enable_http_server) {
        http_server = std::make_unique<modules::HttpServerModule>(
            input_module.get(),
            config_path,
            g_config_reload_requested,
            http_server_port,
            display ? static_cast<int>(display->width()) : 1920,
            display ? static_cast<int>(display->height()) : 1080
        );
        http_server->start();
    }
    GLuint qr_texture = 0;

    std::cout << "[Modules] All modular components initialized (Architecture Ready).\n";

    // 4. Separate Thread Pools (created AFTER modules so destroyed BEFORE them)
    utils::ThreadPool video_pool(4);
    utils::ThreadPool net_pool(3);
    std::cout << "[Core] Initialized Video and Network Thread Pools.\n";

    // 5. Async Task State
    uint64_t config_generation = 0;

    std::future<std::expected<modules::WeatherData, modules::WeatherError>> weather_task;
    std::future<modules::StockUpdateStatus> stock_task;
    std::future<bool> news_task;

    NetworkRefreshState weather_state;
    NetworkRefreshState stock_state;
    NetworkRefreshState news_state;

    auto launch_weather_task = [&](std::chrono::steady_clock::time_point now) {
        weather_state.task_gen = config_generation;
        weather_state.force_immediate = false;
        weather_state.next_attempt = now + std::chrono::minutes(10);
        weather_task = net_pool.enqueue(
            [&weather_module, lat = app_config.location.lat, lon = app_config.location.lon,
             name = app_config.location.name]() {
                return weather_module->fetch_current_weather(lat, lon, name);
            });
    };

    auto launch_stock_task = [&](std::chrono::steady_clock::time_point now) {
        stock_state.task_gen = config_generation;
        stock_state.force_immediate = false;
        stock_state.next_attempt = now + std::chrono::minutes(5);
        stock_task = net_pool.enqueue([&stock_module]() {
            return stock_module->update_all_data();
        });
    };

    auto launch_news_task = [&](std::chrono::steady_clock::time_point now) {
        news_state.task_gen = config_generation;
        news_state.force_immediate = false;
        news_state.next_attempt = now + std::chrono::minutes(15);
        bool enabled = app_config.news.enabled;
        auto sources = app_config.news.sources;
        news_task = net_pool.enqueue([&news_module, enabled, sources = std::move(sources)]() {
            if (!enabled) {
                return true;
            }
            return news_module->update_headlines(sources);
        });
    };

    auto startup_tp = std::chrono::steady_clock::now();
    launch_weather_task(startup_tp);
    launch_stock_task(startup_tp);
    launch_news_task(startup_tp);

    auto last_perf_update = startup_tp;
    auto last_perf_sample = startup_tp - std::chrono::seconds(5);
    auto last_status_update = startup_tp - std::chrono::seconds(5);
    auto last_net_check = startup_tp;
    auto last_config_error_log = startup_tp;
    bool prev_net_up = utils::has_network_connectivity();
    std::string prev_local_ip = utils::get_primary_local_ip();

    int page_flip_failure_count = 0;
    auto program_start_time = startup_tp;

    // Multi-video background tasks
    std::vector<std::future<std::expected<void, modules::MediaError>>> video_process_tasks(video_decoders.size());
    auto wait_video_task = [&](size_t idx) {
        if (idx < video_process_tasks.size() && video_process_tasks[idx].valid()) {
            try {
                video_process_tasks[idx].get();
            } catch (...) {}
        }
    };

    bool videos_hidden = false;
    bool screen_blanked = false;

    std::cout << "--- Starting main loop ---" << std::endl;

    while (g_running) {
        // --- CHECK CONFIG RELOAD REQUEST ---
        if (g_config_reload_requested) {
            std::cout << "[Core] Config reload requested. Reloading...\n";
            g_config_reload_requested = false;

            auto new_cfg_res = config_module->load_or_create_config(config_path);
            if (new_cfg_res) {
                for (size_t i = 0; i < video_process_tasks.size(); ++i) {
                    wait_video_task(i);
                }

                video_decoders.clear();
                video_started.clear();
                video_process_tasks.clear();

                for (auto& cam : cameras) {
                    if (cam) cam->close();
                }
                cameras.clear();
                camera_configs_copy.clear();
                camera_last_retry.clear();

                app_config = new_cfg_res.value();
                config_errors = modules::ConfigValidator::validate(app_config);
                if (!config_errors.empty()) {
                    std::cerr << "[Config] Reloaded configuration has " << config_errors.size() << " validation error(s):\n";
                    for (const auto& err : config_errors) {
                        std::cerr << "  - " << err << "\n";
                    }
                }

                ++config_generation;

                // Re-initialize stocks
                stock_module->clear_symbols();
                for (const auto& s : app_config.stocks) {
                    stock_module->add_symbol(s.symbol, s.name, s.currency_symbol);
                }

                auto reload_now = std::chrono::steady_clock::now();
                weather_state.next_attempt = reload_now;
                weather_state.failure_count = 0;
                weather_state.force_immediate = true;

                stock_state.next_attempt = reload_now;
                stock_state.failure_count = 0;
                stock_state.force_immediate = true;

                news_state.next_attempt = reload_now;
                news_state.failure_count = 0;
                news_state.force_immediate = true;

                if (!weather_task.valid()) launch_weather_task(reload_now);
                if (!stock_task.valid()) launch_stock_task(reload_now);
                if (!news_task.valid()) launch_news_task(reload_now);

                init_video_decoders(screen_blanked);
                video_process_tasks.resize(video_decoders.size());
                init_cameras();

                std::cout << "[Core] Configuration reloaded successfully.\n";
            } else {
                std::cerr << "[Core] Failed to reload config from " << config_path << "\n";
            }
        }

        auto now_p = std::chrono::steady_clock::now();
        double render_time_sec = std::chrono::duration<double>(now_p - program_start_time).count();

        // --- CHECK POWER SAVE SCHEDULE ---
        bool should_blank = false;
        if (app_config.power_save.enabled) {
            auto wall_now = std::chrono::system_clock::now();
            std::time_t now_c = std::chrono::system_clock::to_time_t(wall_now);
            struct tm parts = utils::local_time_safe(now_c);
            int current_min = parts.tm_hour * 60 + parts.tm_min;

            int start_min = utils::parse_time_to_minutes(app_config.power_save.start_time);
            int end_min = utils::parse_time_to_minutes(app_config.power_save.end_time);

            if (start_min >= 0 && end_min >= 0) {
                should_blank = utils::is_in_power_save_range(current_min, start_min, end_min);
            }
        }

        if (should_blank) {
            if (!screen_blanked) {
                std::cout << "[Main] Schedule matches power-save window. Blanking display.\n";
                if (!headless_mode && display) {
                    display->set_power_save(true);
                }
                for (size_t i = 0; i < video_decoders.size(); ++i) {
                    if (video_decoders[i]) {
                        wait_video_task(i);
                        video_decoders[i]->set_paused(true, render_time_sec);
                    }
                }
                screen_blanked = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            while (auto event = input_module->pop_event()) { (void)event; }
            continue;
        } else {
            if (screen_blanked) {
                std::cout << "[Main] Leaving power-save window. Restoring display.\n";
                if (!headless_mode && display) {
                    display->set_power_save(false);
                }
                for (size_t i = 0; i < video_decoders.size(); ++i) {
                    if (video_decoders[i]) {
                        wait_video_task(i);
                        video_decoders[i]->set_paused(videos_hidden, render_time_sec);
                    }
                }
                screen_blanked = false;
            }
        }

        // --- POLL INPUT EVENTS ---
        std::vector<int> playlist_jumps(video_decoders.size(), 0);
        while (auto event = input_module->pop_event()) {
            if (event->value != 1) continue; // Only handle KEY_DOWN
            uint16_t code = event->code;

            // Global: Hide/Show toggle
            if (app_config.global_keys.hide_videos && code == *app_config.global_keys.hide_videos) {
                videos_hidden = !videos_hidden;
                std::cout << "[Core] Videos " << (videos_hidden ? "HIDDEN" : "SHOWN") << "\n";
                for (size_t i = 0; i < video_decoders.size(); ++i) {
                    if (video_decoders[i]) {
                        wait_video_task(i);
                        video_decoders[i]->set_paused(videos_hidden, render_time_sec);
                    }
                }
            }

            // Per-video key handling
            for (size_t i = 0; i < video_decoders.size(); ++i) {
                auto& decoder = video_decoders[i];
                if (!decoder) continue;
                auto& v_config = app_config.videos[i];

                // Start trigger (Toggle)
                if (v_config.start_trigger_key > 0 && code == v_config.start_trigger_key) {
                    wait_video_task(i);
                    playlist_jumps[i] = 0; // Cancel any stale queued jumps before toggling state
                    if (!video_started[i]) {
                        std::cout << "[Core] Key trigger: Starting video " << i << "\n";
                        if (videos_hidden) {
                            videos_hidden = false;
                        }
                        decoder->set_paused(false, render_time_sec);
                        decoder->load_playlist(v_config.playlists);
                        video_started[i] = true;
                    } else {
                        std::cout << "[Core] Key trigger: Unloading video " << i << "\n";
                        decoder->unload();
                        video_started[i] = false;
                    }
                }

                // Navigation keys (coalesce rapid next/prev; skip_forward/backward are non-blocking)
                if (v_config.keys.next && code == *v_config.keys.next) {
                    if (video_started[i]) {
                        playlist_jumps[i] += 1;
                    }
                }
                if (v_config.keys.prev && code == *v_config.keys.prev) {
                    if (video_started[i]) {
                        playlist_jumps[i] -= 1;
                    }
                }
                if (v_config.keys.skip_forward && code == *v_config.keys.skip_forward) {
                    if (video_started[i]) {
                        decoder->skip_forward(2.0);
                    }
                }
                if (v_config.keys.skip_backward && code == *v_config.keys.skip_backward) {
                    if (video_started[i]) {
                        decoder->skip_backward(2.0);
                    }
                }
            }

            // Stock navigation keys
            if (app_config.stock_keys.next_stock && code == *app_config.stock_keys.next_stock) {
                stock_module->next_stock();
            }
            if (app_config.stock_keys.prev_stock && code == *app_config.stock_keys.prev_stock) {
                stock_module->prev_stock();
            }
            if (app_config.stock_keys.next_chart && code == *app_config.stock_keys.next_chart) {
                stock_module->next_chart();
            }
            if (app_config.stock_keys.prev_chart && code == *app_config.stock_keys.prev_chart) {
                stock_module->prev_chart();
            }
        }

        // Apply coalesced playlist jumps once per decoder
        for (size_t i = 0; i < video_decoders.size(); ++i) {
            if (playlist_jumps[i] != 0 && video_decoders[i] && video_started[i]) {
                std::cout << "[Core] Key: Playlist jump (" << playlist_jumps[i] << ") for decoder " << i << "\n";
                wait_video_task(i);
                video_decoders[i]->jump_playlist(playlist_jumps[i]);
            }
        }

        // --- POLL HTTP VIDEO TRIGGERS ---
        if (http_server) {
            while (auto opt_idx = http_server->pop_video_trigger()) {
                int i = *opt_idx;
                if (i >= 0 && i < static_cast<int>(video_decoders.size())) {
                    auto& decoder = video_decoders[i];
                    if (decoder) {
                        wait_video_task(static_cast<size_t>(i));
                        auto& v_config = app_config.videos[i];
                        if (!video_started[i]) {
                            std::cout << "[Core] Web trigger: Starting video " << i << "\n";
                            if (videos_hidden) {
                                videos_hidden = false;
                            }
                            decoder->set_paused(false, render_time_sec);
                            decoder->load_playlist(v_config.playlists);
                            video_started[i] = true;
                        } else {
                            std::cout << "[Core] Web trigger: Unloading video " << i << "\n";
                            decoder->unload();
                            video_started[i] = false;
                        }
                    }
                }
            }
        }

        auto now = std::chrono::steady_clock::now();

        // --- NETWORK CONNECTIVITY & DNS RECOVERY POLLING (Every 2s) ---
        if (now - last_net_check >= std::chrono::seconds(2)) {
            last_net_check = now;
            bool net_up = utils::has_network_connectivity();
            std::string cur_ip = utils::get_primary_local_ip();
            if ((net_up && !prev_net_up) || (net_up && cur_ip != prev_local_ip)) {
                std::cout << "[Network] Connectivity restored or interface changed (IP: " << cur_ip
                          << "). Refreshing DNS & triggering immediate update.\n";
                utils::refresh_dns_resolver();

                weather_state.next_attempt = now;
                weather_state.failure_count = 0;
                weather_state.force_immediate = true;

                stock_state.next_attempt = now;
                stock_state.failure_count = 0;
                stock_state.force_immediate = true;

                news_state.next_attempt = now;
                news_state.failure_count = 0;
                news_state.force_immediate = true;
            }
            prev_net_up = net_up;
            prev_local_ip = cur_ip;
        }

        // --- CHECK WEATHER UPDATES (Single in-flight, completion-based backoff) ---
        if (weather_task.valid() && weather_task.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            auto result = weather_task.get();
            if (weather_state.task_gen != config_generation) {
                weather_state.next_attempt = now;
            } else if (result) {
                weather_data = result.value();
                weather_state.mark_success(now, std::chrono::minutes(10));
                std::cout << "[Weather] Updated: " << weather_data->temperature << "°C, "
                          << weather_data->description << "\n";
            } else {
                weather_state.mark_failure(now);
                std::cerr << "[Weather] Update failed (retry in "
                          << std::chrono::duration_cast<std::chrono::seconds>(weather_state.next_attempt - now).count()
                          << "s)\n";
            }
        }
        if (!weather_task.valid() && now >= weather_state.next_attempt) {
            launch_weather_task(now);
        }

        // --- CHECK STOCK UPDATES (Single in-flight, completion-based backoff, preserves cache) ---
        if (stock_task.valid() && stock_task.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            modules::StockUpdateStatus status = modules::StockUpdateStatus::Failed;
            try {
                status = stock_task.get();
            } catch (...) {
                status = modules::StockUpdateStatus::Failed;
            }
            if (stock_state.task_gen != config_generation) {
                stock_state.next_attempt = now;
            } else if (status == modules::StockUpdateStatus::Success) {
                stock_state.mark_success(now, std::chrono::minutes(5));
            } else {
                stock_state.mark_failure(now);
                std::cerr << "[Stock] Update "
                          << (status == modules::StockUpdateStatus::Partial ? "partially failed" : "failed")
                          << " (retry in "
                          << std::chrono::duration_cast<std::chrono::seconds>(stock_state.next_attempt - now).count()
                          << "s)\n";
            }
        }
        if (!stock_task.valid() && now >= stock_state.next_attempt) {
            launch_stock_task(now);
        }

        // --- CHECK NEWS UPDATES (Single in-flight, completion-based backoff) ---
        if (news_task.valid() && news_task.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            bool ok = false;
            try {
                ok = news_task.get();
            } catch (...) {
                ok = false;
            }
            if (news_state.task_gen != config_generation) {
                news_state.next_attempt = now;
            } else if (ok) {
                news_state.mark_success(now, std::chrono::minutes(15));
            } else {
                news_state.mark_failure(now);
                std::cerr << "[News] Update failed (retry in "
                          << std::chrono::duration_cast<std::chrono::seconds>(news_state.next_attempt - now).count()
                          << "s)\n";
            }
        }
        if (!news_task.valid() && now >= news_state.next_attempt) {
            launch_news_task(now);
        }

        // --- SAMPLE PERFORMANCE (Every 2s) & LOG (Every 30s) ---
        if (now - last_perf_sample >= std::chrono::seconds(2)) {
            perf_monitor->update();
            last_perf_sample = now;
        }
        if (now - last_perf_update >= std::chrono::seconds(30)) {
            perf_monitor->log();
            last_perf_update = now;
        }

        // --- PUBLISH LIVE STATUS TO HTTP SERVER (Every 1s) ---
        if (http_server && now - last_status_update >= std::chrono::seconds(1)) {
            last_status_update = now;
            modules::SystemStatusSnapshot snap;
            snap.display_width = display ? static_cast<int>(display->width()) : 1920;
            snap.display_height = display ? static_cast<int>(display->height()) : 1080;
            snap.headless = headless_mode;
            snap.screen_blanked = screen_blanked;
            snap.videos_hidden = videos_hidden;
            snap.uptime_sec = render_time_sec;

            const auto& ps = perf_monitor->stats();
            snap.cpu_usage = ps.cpu_usage;
            snap.ram_usage_mb = ps.ram_usage_mb;
            snap.gpu_freq_mhz = ps.gpu_freq_mhz;
            snap.gpu_max_freq_mhz = ps.gpu_max_freq_mhz;
            snap.temperature_c = ps.temperature_c;

            snap.weather_online = weather_state.online;
            snap.stock_online = stock_state.online;
            snap.news_online = news_state.online;
            snap.news_enabled = app_config.news.enabled;
            if (weather_data) {
                snap.has_weather_data = true;
                snap.weather_summary = weather_data->description;
                snap.weather_temp_c = weather_data->temperature;
            }

            snap.videos.reserve(app_config.videos.size());
            for (size_t i = 0; i < app_config.videos.size(); ++i) {
                modules::VideoStatusInfo vs;
                vs.index = static_cast<int>(i);
                vs.enabled = app_config.videos[i].enabled;
                vs.audio_enabled = app_config.videos[i].audio_enabled;
                vs.started = (i < video_started.size()) ? video_started[i] : false;
                vs.playlist_count = static_cast<int>(app_config.videos[i].playlists.size());
                if (i < video_decoders.size() && video_decoders[i]) {
                    vs.loaded = video_decoders[i]->is_loaded();
                    vs.paused = video_decoders[i]->is_paused();
                    vs.playlist_index = static_cast<int>(video_decoders[i]->get_current_playlist_index());
                    vs.current_pos_sec = video_decoders[i]->get_current_pos_sec();
                    vs.duration_sec = video_decoders[i]->get_duration_sec();
                }
                snap.videos.push_back(vs);
            }

            snap.cameras.reserve(app_config.cameras.size());
            for (size_t i = 0; i < app_config.cameras.size(); ++i) {
                modules::CameraStatusInfo cs;
                cs.index = static_cast<int>(i);
                cs.enabled = app_config.cameras[i].enabled;
                cs.device_path = app_config.cameras[i].device;
                if (i < cameras.size() && cameras[i]) {
                    cs.open = cameras[i]->is_open();
                    if (cs.open) {
                        cs.device_name = cameras[i]->device_name();
                        cs.device_path = cameras[i]->device_path();
                    }
                }
                snap.cameras.push_back(cs);
            }

            snap.config_errors = config_errors;
            http_server->update_status(snap);
        }

        // Periodically log config errors if running degraded
        if (!config_errors.empty() && now - last_config_error_log >= std::chrono::seconds(30)) {
            std::cerr << "[Config] Reminder: " << config_errors.size() << " validation error(s) present.\n";
            last_config_error_log = now;
        }

        // --- RENDER DASHBOARD ---
        if (!headless_mode) {
            renderer->clear(0.05f, 0.05f, 0.07f, 1.0f);
        }

        // Layout-driven rendering: first entry drawn first (behind), last drawn last (on top)
        for (const auto& layer : app_config.layout) {
            switch (layer.type) {
                case modules::LayoutType::Weather: {
                    if (headless_mode) break;
                    if (weather_data) {
                        weather_module->render(*renderer, *text_renderer, weather_data.value(), render_time_sec);
                    } else {
                        float sep_pts[] = { 0.405f, 0.03f, 0.405f, 0.97f };
                        renderer->draw_line_strip(sep_pts, 4, 0.2f, 0.2f, 0.25f, 0.6f, 1.0f);

                        auto wall_now = std::chrono::system_clock::now();
                        std::time_t now_c = std::chrono::system_clock::to_time_t(wall_now);
                        struct tm parts = utils::local_time_safe(now_c);

                        std::stringstream time_ss;
                        time_ss << std::put_time(&parts, "%H:%M");
                        text_renderer->set_pixel_size(0, 100);
                        if (auto glyphs = text_renderer->shape_text(time_ss.str())) {
                            renderer->draw_text(glyphs.value(), 0.03f, 0.10f, 1.0f);
                        }

                        std::stringstream date_ss;
                        date_ss << std::put_time(&parts, "%a, %b %d") << " | Up: "
                                << utils::format_uptime(render_time_sec);
                        text_renderer->set_pixel_size(0, 28);
                        if (auto glyphs = text_renderer->shape_text(date_ss.str())) {
                            renderer->draw_text(glyphs.value(), 0.03f, 0.15f, 1.0f, 0.5f, 0.5f, 0.5f, 1.0f);
                        }

                        text_renderer->set_pixel_size(0, 32);
                        if (auto glyphs = text_renderer->shape_text("Waiting for weather data...")) {
                            renderer->draw_text(glyphs.value(), 0.03f, 0.45f, 1.0f, 0.4f, 0.4f, 0.4f, 1.0f);
                        }
                    }
                    break;
                }

                case modules::LayoutType::Stocks:
                    if (!headless_mode) {
                        stock_module->render(*renderer, *text_renderer, render_time_sec);
                    }
                    break;

                case modules::LayoutType::News:
                    if (!headless_mode && app_config.news.enabled) {
                        news_module->render(*renderer, *text_renderer, 0.03f, 0.80f, 0.36f, 0.18f, render_time_sec);
                    }
                    break;

                case modules::LayoutType::Video: {
                    int vi = layer.video_index;
                    if (vi < 0 || vi >= static_cast<int>(video_decoders.size())) break;

                    auto& decoder = video_decoders[vi];
                    if (!decoder) break;
                    auto& v_config = app_config.videos[vi];
                    auto& task = video_process_tasks[vi];

                    if (!task.valid() || task.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
                        if (task.valid()) {
                            auto res = task.get();
                            (void)res;
                        }

                        if (video_started[vi] && !videos_hidden && decoder->is_loaded()) {
                            task = video_pool.enqueue([&decoder, render_time_sec]() {
                                return decoder->process(render_time_sec);
                            });
                        }
                    }

                    if (!headless_mode && !videos_hidden && video_started[vi] && decoder->is_loaded()) {
                        float sx = 0.0f;
                        float sy = 0.0f;
                        float sw = 1.0f;
                        float sh = 1.0f;
                        size_t p_idx = decoder->get_current_playlist_index();
                        if (p_idx < v_config.playlists.size()) {
                            sx = v_config.playlists[p_idx].src_x;
                            sy = v_config.playlists[p_idx].src_y;
                            sw = v_config.playlists[p_idx].src_w;
                            sh = v_config.playlists[p_idx].src_h;
                        }
                        bool playing = decoder->render(*renderer, display->egl_display(),
                                                       sx, sy, sw, sh,
                                                       v_config.x, v_config.y,
                                                       v_config.w, v_config.h,
                                                       render_time_sec);
                        if (!playing) {
                            wait_video_task(static_cast<size_t>(vi));
                            decoder->next_video();
                        }
                    }
                    break;
                }

                case modules::LayoutType::Camera: {
                    int ci = layer.camera_index;
                    if (ci < 0 || ci >= static_cast<int>(cameras.size())) break;

                    auto& cam = cameras[ci];
                    if (!cam) break;

                    if (cam->is_open()) {
                        bool alive = cam->capture_frame();
                        if (!alive) {
                            std::cerr << "[Core] Camera " << ci << " disconnected. Will retry.\n";
                            cam->close();
                            camera_last_retry[ci] = now;
                        } else if (!headless_mode) {
                            auto& c_config = camera_configs_copy[ci];
                            cam->render(*renderer, display->egl_display(),
                                        c_config.src_x, c_config.src_y,
                                        c_config.src_w, c_config.src_h,
                                        c_config.x, c_config.y,
                                        c_config.w, c_config.h);
                        }
                    } else {
                        // Hot-plug retry every 5s
                        if (now - camera_last_retry[ci] >= std::chrono::seconds(5)) {
                            if (cam->open(camera_configs_copy[ci])) {
                                std::cout << "[Core] Camera " << ci << " reconnected: "
                                          << cam->device_name() << "\n";
                            }
                            camera_last_retry[ci] = now;
                        }
                    }
                    break;
                }
            }
        }

        if (!headless_mode) {
            // Status Indicators for the User
            if (!weather_state.online || !stock_state.online || (app_config.news.enabled && !news_state.online)) {
                text_renderer->set_pixel_size(0, 18);
                if (auto glyphs = text_renderer->shape_text("Network Trouble: Reconnecting...")) {
                    renderer->draw_text(glyphs.value(), 0.42f, 0.96f, 1.0f, 1.0f, 0.4f, 0.4f, 0.8f);
                }
            }

            // Draw Config Portal URL & QR Code
            if (http_server) {
                if (http_server->has_qr_code_updates()) {
                    auto qr_img = http_server->get_qr_code_image();
                    if (qr_img.size > 0) {
                        if (qr_texture > 0) {
                            renderer->delete_texture(qr_texture);
                        }
                        qr_texture = renderer->create_texture(qr_img.rgba_pixels.data(), qr_img.size, qr_img.size, 4);
                    }
                }

                if (qr_texture > 0) {
                    float aspect = static_cast<float>(renderer->width()) / static_cast<float>(renderer->height());
                    float qr_w = 0.035f;
                    float qr_h = qr_w * aspect;

                    float right_margin = 0.97f;
                    float qr_x = right_margin - qr_w;
                    float qr_y = 0.06f;

                    renderer->draw_quad(qr_texture, qr_x, qr_y, qr_w, qr_h);

                    text_renderer->set_pixel_size(0, 18);
                    std::string portal_text = "Config Portal: " + http_server->get_web_address();
                    if (auto glyphs = text_renderer->shape_text(portal_text)) {
                        float text_w = 0.0f;
                        for (const auto& g : glyphs.value()) {
                            text_w += g.advance / static_cast<float>(renderer->width());
                        }
                        float text_x = right_margin - text_w;
                        float text_y = 0.035f;
                        renderer->draw_text(glyphs.value(), text_x, text_y, 1.0f, 0.4f, 0.7f, 1.0f, 0.8f);
                    }
                }
            }

            // Manual screenshot trigger via SIGUSR1
            if (g_screenshot_requested) {
                if (display) {
                    if (auto cap_res = screenshot_module->capture(display->width(), display->height()); cap_res) {
                        screenshot_module->save("manual_screenshot.png");
                        std::cout << "[Core] Manual screenshot saved to manual_screenshot.png\n";
                    }
                }
                g_screenshot_requested = false;
            }

            // --- SWAP BUFFERS & PAGE FLIP ---
            display->swap_buffers();

            if (!display->page_flip()) {
                page_flip_failure_count++;
                if (page_flip_failure_count % 60 == 0) {
                    std::cerr << "[Core] Warning: DRM Page Flip failed " << page_flip_failure_count
                              << " times consecutively. "
                              << "This usually means DRM master was lost or a process conflict exists.\n";
                }
                if (page_flip_failure_count > 600) {
                    std::cerr << "[Core] Fatal: DRM Page Flip persistent failure. Exiting.\n";
                    g_running = false;
                }

                display->process_drm_events(16);
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
                continue;
            }
            page_flip_failure_count = 0;

            display->process_drm_events(100);
        } else {
            if (g_screenshot_requested) {
                std::cerr << "[Core] Manual screenshot ignored in headless mode.\n";
                g_screenshot_requested = false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(33)); // ~30fps heartbeat
        }
    }

    std::cout << "\n[Core] Shutting down gracefully...\n";
    if (http_server) {
        http_server->stop();
    }
    if (qr_texture > 0 && renderer) {
        renderer->delete_texture(qr_texture);
    }
    return 0;
}
