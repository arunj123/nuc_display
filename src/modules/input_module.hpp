#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <linux/input.h>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace nuc_display::modules {

struct KeyEvent {
    uint16_t code;
    int value; // 1 for down, 0 for up, 2 for repeat
};

class InputModule {
public:
    InputModule();
    ~InputModule();

    InputModule(const InputModule&) = delete;
    InputModule& operator=(const InputModule&) = delete;
    InputModule(InputModule&&) = delete;
    InputModule& operator=(InputModule&&) = delete;

    void start();
    void stop();

    std::optional<KeyEvent> pop_event();
    void inject_key(uint16_t code, int value = 1);

    // Translates raw Linux input_event (EV_KEY with modifier tracking and EV_REL wheel scrolling)
    void process_raw_event(int device_id, const struct input_event& ev);
    void clear_device_state(int device_id);

private:
    void polling_thread();
    void discover_keyboards();
    void rediscover_keyboards();

    std::vector<int> fds_;
    int inotify_fd_ = -1;
    std::thread thread_;
    std::atomic<bool> running_{false};

    std::mutex event_mutex_;
    std::deque<KeyEvent> event_queue_;

    std::mutex state_mutex_;
    std::unordered_map<int, uint8_t> device_modifiers_;

    std::mutex fd_mutex_;
    std::chrono::steady_clock::time_point last_discover_time_;
    static constexpr int rediscover_interval_sec_ = 5;
};

} // namespace nuc_display::modules
