#include "modules/input_module.hpp"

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
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace nuc_display::modules {

namespace {

bool has_keyboard_bit(const unsigned long* bitmask, uint16_t key) {
    constexpr size_t bits_per_long = sizeof(unsigned long) * 8;
    return (bitmask[key / bits_per_long] & (1UL << (key % bits_per_long))) != 0;
}

bool is_keyboard_device(int fd) {
    unsigned long key_bitmask[KEY_MAX / 8 / sizeof(unsigned long) + 2];
    memset(key_bitmask, 0, sizeof(key_bitmask));
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bitmask)), key_bitmask) < 0) {
        return false;
    }
    return has_keyboard_bit(key_bitmask, KEY_ESC) ||
           has_keyboard_bit(key_bitmask, KEY_ENTER) ||
           has_keyboard_bit(key_bitmask, KEY_1);
}

} // namespace

InputModule::InputModule() {
    this->discover_keyboards();
    last_discover_time_ = std::chrono::steady_clock::now();
}

InputModule::~InputModule() {
    this->stop();
    std::lock_guard<std::mutex> lock(this->fd_mutex_);
    for (int fd : this->fds_) {
        close(fd);
    }
    this->fds_.clear();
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
            std::cerr << "[Input] No keyboard devices found at startup (hot-plug will retry).\n";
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
    std::cout << "[Input] Injected Key Event: Code " << code << " [value=" << value << "]\n";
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
                if (is_keyboard_device(fd)) {
                    char name[256] = "Unknown";
                    ioctl(fd, EVIOCGNAME(sizeof(name)), name);
                    std::cout << "[Input] Found keyboard: " << name << " (" << path << ")\n";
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

        int ret = poll(pollfds.data(), pollfds.size(), 100);
        if (ret > 0) {
            std::vector<int> stale_fds;
            for (auto& pfd : pollfds) {
                if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
                    std::cout << "[Input] Keyboard disconnected (fd=" << pfd.fd << ")\n";
                    stale_fds.push_back(pfd.fd);
                    continue;
                }
                if (pfd.revents & POLLIN) {
                    struct input_event ev{};
                    while (true) {
                        ssize_t n = read(pfd.fd, &ev, sizeof(ev));
                        if (n == static_cast<ssize_t>(sizeof(ev))) {
                            if (ev.type == EV_KEY) {
                                {
                                    std::lock_guard<std::mutex> lock(this->event_mutex_);
                                    this->event_queue_.push_back({ev.code, ev.value});
                                }
                                std::string state = (ev.value == 1) ? "DOWN" : (ev.value == 0 ? "UP" : "REPEAT");
                                std::cout << "[Input] Key Press: Code " << ev.code << " [" << state << "]\n";
                            }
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
                }
            }
        }

        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::seconds>(now - last_discover_time_).count() >= rediscover_interval_sec_) {
            rediscover_keyboards();
            last_discover_time_ = now;
        }
    }
}

} // namespace nuc_display::modules
