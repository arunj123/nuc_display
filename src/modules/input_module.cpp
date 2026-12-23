#include "modules/input_module.hpp"
#include "modules/config_module.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <iostream>
#include <optional>
#include <poll.h>
#include <set>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace nuc_display::modules {

namespace {

constexpr uint8_t RAW_MOD_LCTRL  = 1u << 0;
constexpr uint8_t RAW_MOD_RCTRL  = 1u << 1;
constexpr uint8_t RAW_MOD_LSHIFT = 1u << 2;
constexpr uint8_t RAW_MOD_RSHIFT = 1u << 3;
constexpr uint8_t RAW_MOD_LALT   = 1u << 4;
constexpr uint8_t RAW_MOD_RALT   = 1u << 5;
constexpr uint8_t RAW_MOD_LMETA  = 1u << 6;
constexpr uint8_t RAW_MOD_RMETA  = 1u << 7;

uint8_t modifier_bit_for_key(uint16_t code) {
    switch (code) {
        case KEY_LEFTCTRL:   return RAW_MOD_LCTRL;
        case KEY_RIGHTCTRL:  return RAW_MOD_RCTRL;
        case KEY_LEFTSHIFT:  return RAW_MOD_LSHIFT;
        case KEY_RIGHTSHIFT: return RAW_MOD_RSHIFT;
        case KEY_LEFTALT:    return RAW_MOD_LALT;
        case KEY_RIGHTALT:   return RAW_MOD_RALT;
        case KEY_LEFTMETA:   return RAW_MOD_LMETA;
        case KEY_RIGHTMETA:  return RAW_MOD_RMETA;
        default:             return 0;
    }
}

uint16_t raw_modifiers_to_mask(uint8_t raw) {
    uint16_t mask = 0;
    if (raw & (RAW_MOD_LCTRL | RAW_MOD_RCTRL))   mask |= KEY_MOD_CTRL;
    if (raw & (RAW_MOD_LSHIFT | RAW_MOD_RSHIFT)) mask |= KEY_MOD_SHIFT;
    if (raw & (RAW_MOD_LALT | RAW_MOD_RALT))     mask |= KEY_MOD_ALT;
    if (raw & (RAW_MOD_LMETA | RAW_MOD_RMETA))   mask |= KEY_MOD_META;
    return mask;
}

bool has_bit(const unsigned long* bitmask, uint16_t bit) {
    constexpr size_t bits_per_long = sizeof(unsigned long) * 8;
    return (bitmask[bit / bits_per_long] & (1UL << (bit % bits_per_long))) != 0;
}

bool is_supported_input_device(int fd) {
    unsigned long key_bitmask[KEY_MAX / 8 / sizeof(unsigned long) + 2];
    memset(key_bitmask, 0, sizeof(key_bitmask));
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bitmask)), key_bitmask) >= 0) {
        // Standard keyboards & presentation remotes
        if (has_bit(key_bitmask, KEY_ESC) ||
            has_bit(key_bitmask, KEY_ENTER) ||
            has_bit(key_bitmask, KEY_SPACE) ||
            has_bit(key_bitmask, KEY_1) ||
            has_bit(key_bitmask, KEY_A)) {
            return true;
        }
        // Consumer Control media / camera remotes (USB & BLE HID Report ID 1)
        if (has_bit(key_bitmask, KEY_VOLUMEUP) ||
            has_bit(key_bitmask, KEY_VOLUMEDOWN) ||
            has_bit(key_bitmask, KEY_MUTE) ||
            has_bit(key_bitmask, KEY_PLAYPAUSE) ||
            has_bit(key_bitmask, KEY_NEXTSONG) ||
            has_bit(key_bitmask, KEY_PREVIOUSSONG) ||
            has_bit(key_bitmask, KEY_BACK) ||
            has_bit(key_bitmask, KEY_FORWARD)) {
            return true;
        }
        // Mouse buttons (USB & BLE HID Report ID 2)
        if (has_bit(key_bitmask, BTN_LEFT) ||
            has_bit(key_bitmask, BTN_RIGHT) ||
            has_bit(key_bitmask, BTN_MIDDLE)) {
            return true;
        }
    }

    unsigned long rel_bitmask[REL_MAX / 8 / sizeof(unsigned long) + 2];
    memset(rel_bitmask, 0, sizeof(rel_bitmask));
    if (ioctl(fd, EVIOCGBIT(EV_REL, sizeof(rel_bitmask)), rel_bitmask) >= 0) {
        if (has_bit(rel_bitmask, REL_WHEEL) || has_bit(rel_bitmask, REL_HWHEEL)) {
            return true;
        }
    }

    return false;
}

} // namespace

InputModule::InputModule() {
    this->inotify_fd_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (this->inotify_fd_ >= 0) {
        if (inotify_add_watch(this->inotify_fd_, "/dev/input", IN_CREATE | IN_ATTRIB) < 0) {
            close(this->inotify_fd_);
            this->inotify_fd_ = -1;
        }
    }
    this->discover_keyboards();
    last_discover_time_ = std::chrono::steady_clock::now();
}

InputModule::~InputModule() {
    this->stop();
    if (this->inotify_fd_ >= 0) {
        close(this->inotify_fd_);
        this->inotify_fd_ = -1;
    }
    {
        std::lock_guard<std::mutex> lock(this->fd_mutex_);
        for (int fd : this->fds_) {
            close(fd);
        }
        this->fds_.clear();
    }
    {
        std::lock_guard<std::mutex> lock(this->state_mutex_);
        this->device_modifiers_.clear();
    }
}

void InputModule::discover_keyboards() {
    this->rediscover_keyboards();
}

void InputModule::start() {
    if (this->running_.exchange(true)) return;
    if (this->thread_.joinable()) {
        this->thread_.join();
    }
    {
        std::lock_guard<std::mutex> lock(this->fd_mutex_);
        if (this->fds_.empty()) {
            std::cerr << "[Input] No input devices found at startup (hot-plug will retry).\n";
        }
    }
    this->thread_ = std::thread(&InputModule::polling_thread, this);
}

void InputModule::stop() {
    this->running_ = false;
    if (this->thread_.joinable()) {
        this->thread_.join();
    }
}

std::optional<KeyEvent> InputModule::pop_event() {
    std::lock_guard<std::mutex> lock(this->event_mutex_);
    if (this->event_queue_.empty()) return std::nullopt;
    KeyEvent ev = this->event_queue_.front();
    this->event_queue_.pop_front();
    return ev;
}

void InputModule::inject_key(uint16_t code, int value) {
    std::lock_guard<std::mutex> lock(this->event_mutex_);
    this->event_queue_.push_back({code, value});
    std::cout << "[Input] Injected Key Event: " << key_code_to_name(code)
              << " (Code " << code << ") [value=" << value << "]\n";
}

void InputModule::clear_device_state(int device_id) {
    std::lock_guard<std::mutex> lock(this->state_mutex_);
    this->device_modifiers_.erase(device_id);
}

void InputModule::process_raw_event(int device_id, const struct input_event& ev) {
    if (ev.type == EV_SYN) {
        if (ev.code == SYN_DROPPED) {
            this->clear_device_state(device_id);
        }
        return;
    }

    if (ev.type == EV_KEY) {
        const uint8_t mod_bit = modifier_bit_for_key(ev.code);
        if (mod_bit != 0) {
            std::lock_guard<std::mutex> lock(this->state_mutex_);
            uint8_t& raw_mods = this->device_modifiers_[device_id];
            if (ev.value == 0) {
                raw_mods = static_cast<uint8_t>(raw_mods & ~mod_bit);
            } else {
                raw_mods = static_cast<uint8_t>(raw_mods | mod_bit);
            }
            return;
        }

        if (ev.code == 0 || ev.code > KEY_BASE_MASK) {
            return;
        }

        uint16_t mod_mask = 0;
        {
            std::lock_guard<std::mutex> lock(this->state_mutex_);
            auto it = this->device_modifiers_.find(device_id);
            if (it != this->device_modifiers_.end()) {
                mod_mask = raw_modifiers_to_mask(it->second);
            }
        }

        uint16_t base_code = ev.code;
        if (base_code == KEY_PRINT) {
            base_code = KEY_SYSRQ;
        } else if (mod_mask & KEY_MOD_CTRL) {
            if (base_code == KEY_KPPLUS) base_code = KEY_EQUAL;
            else if (base_code == KEY_KPMINUS) base_code = KEY_MINUS;
            else if (base_code == KEY_KP0) base_code = KEY_0;
        }

        const uint16_t composite_code = static_cast<uint16_t>(mod_mask | (base_code & KEY_BASE_MASK));
        {
            std::lock_guard<std::mutex> lock(this->event_mutex_);
            this->event_queue_.push_back({composite_code, ev.value});
        }
        const char* state = (ev.value == 1) ? "DOWN" : (ev.value == 0 ? "UP" : "REPEAT");
        std::cout << "[Input] Key Press: " << key_code_to_name(composite_code)
                  << " (Code " << composite_code << ") [" << state << "]\n";
    } else if (ev.type == EV_REL) {
        uint16_t virtual_code = 0;
        if (ev.code == REL_WHEEL && ev.value != 0) {
            if (ev.value >= 2) {
                virtual_code = KEY_VIRTUAL_SCROLL_UP_FAST;
            } else if (ev.value == 1) {
                virtual_code = KEY_VIRTUAL_SCROLL_UP;
            } else if (ev.value == -1) {
                virtual_code = KEY_VIRTUAL_SCROLL_DOWN;
            } else {
                virtual_code = KEY_VIRTUAL_SCROLL_DOWN_FAST;
            }
        } else if (ev.code == REL_HWHEEL && ev.value != 0) {
            virtual_code = (ev.value > 0) ? KEY_VIRTUAL_SCROLL_RIGHT : KEY_VIRTUAL_SCROLL_LEFT;
        }

        if (virtual_code != 0) {
            {
                std::lock_guard<std::mutex> lock(this->event_mutex_);
                this->event_queue_.push_back({virtual_code, 1});
            }
            std::cout << "[Input] Scroll Event: " << key_code_to_name(virtual_code)
                      << " (Code " << virtual_code << ", delta=" << ev.value << ")\n";
        }
    }
}

void InputModule::rediscover_keyboards() {
    std::set<ino_t> existing_inodes;
    {
        std::lock_guard<std::mutex> lock(this->fd_mutex_);
        for (int fd : this->fds_) {
            struct stat st{};
            if (fstat(fd, &st) == 0) {
                existing_inodes.insert(st.st_ino);
            }
        }
    }

    DIR* dir = opendir("/dev/input");
    if (!dir) return;

    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        if (strncmp(entry->d_name, "event", 5) == 0) {
            std::string path = "/dev/input/" + std::string(entry->d_name);

            struct stat st{};
            if (stat(path.c_str(), &st) == 0 && existing_inodes.count(st.st_ino)) {
                continue;
            }

            int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd >= 0) {
                if (is_supported_input_device(fd)) {
                    char name[256] = "Unknown";
                    ioctl(fd, EVIOCGNAME(sizeof(name)), name);
                    std::cout << "[Input] Found input device: " << name << " (" << path << ")\n";
                    std::lock_guard<std::mutex> lock(this->fd_mutex_);
                    this->fds_.push_back(fd);
                    existing_inodes.insert(st.st_ino);
                    continue;
                }
                close(fd);
            }
        }
    }
    closedir(dir);
}

void InputModule::polling_thread() {
    while (this->running_) {
        std::vector<struct pollfd> pollfds;
        if (this->inotify_fd_ >= 0) {
            pollfds.push_back({this->inotify_fd_, POLLIN, 0});
        }
        {
            std::lock_guard<std::mutex> lock(this->fd_mutex_);
            for (int fd : this->fds_) {
                pollfds.push_back({fd, POLLIN, 0});
            }
        }

        if (pollfds.empty()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration_cast<std::chrono::seconds>(now - last_discover_time_).count() >= rediscover_interval_sec_) {
                rediscover_keyboards();
                last_discover_time_ = now;
            }
            continue;
        }

        bool hotplug_event = false;
        int ret = poll(pollfds.data(), pollfds.size(), 100);
        if (ret > 0) {
            std::vector<int> stale_fds;
            for (auto& pfd : pollfds) {
                if (pfd.fd == this->inotify_fd_) {
                    if (pfd.revents & POLLIN) {
                        char buf[512];
                        while (read(this->inotify_fd_, buf, sizeof(buf)) > 0) {}
                        hotplug_event = true;
                    }
                    continue;
                }

                if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
                    std::cout << "[Input] Input device disconnected (fd=" << pfd.fd << ")\n";
                    stale_fds.push_back(pfd.fd);
                    continue;
                }
                if (pfd.revents & POLLIN) {
                    struct input_event ev{};
                    while (true) {
                        ssize_t n = read(pfd.fd, &ev, sizeof(ev));
                        if (n == static_cast<ssize_t>(sizeof(ev))) {
                            this->process_raw_event(pfd.fd, ev);
                        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                            break;
                        } else if (n < 0 && errno == EINTR) {
                            continue;
                        } else {
                            // ENODEV or EOF / truncated event
                            stale_fds.push_back(pfd.fd);
                            break;
                        }
                    }
                }
            }

            if (!stale_fds.empty()) {
                std::lock_guard<std::mutex> lock(this->fd_mutex_);
                for (int sfd : stale_fds) {
                    close(sfd);
                    this->fds_.erase(std::remove(this->fds_.begin(), this->fds_.end(), sfd), this->fds_.end());
                    this->clear_device_state(sfd);
                }
            }
        }

        auto now = std::chrono::steady_clock::now();
        if (hotplug_event ||
            std::chrono::duration_cast<std::chrono::seconds>(now - last_discover_time_).count() >= rediscover_interval_sec_) {
            rediscover_keyboards();
            last_discover_time_ = now;
        }
    }
}

} // namespace nuc_display::modules
