#include "modules/http_server_module.hpp"
#include "modules/input_module.hpp"
#include "modules/config_module.hpp"
#include "modules/config_validator.hpp"
#include "modules/container_reader.hpp"
#include "utils/network_utils.hpp"
#include "web_console_gen.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <vector>

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>

#include <nlohmann/json.hpp>
#include <qrcodegen.hpp>

namespace nuc_display::modules {

namespace {

constexpr size_t MAX_HEADER_BYTES = 65536ULL;
constexpr size_t MAX_API_BODY_BYTES = 2ULL * 1024ULL * 1024ULL;
constexpr size_t MAX_UPLOAD_BYTES = 512ULL * 1024ULL * 1024ULL;
constexpr size_t STREAM_CHUNK_BYTES = 65536ULL;

std::string to_lower_ascii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

std::string trim_ws(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n')) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n')) {
        --end;
    }
    return s.substr(start, end - start);
}

std::optional<std::string> get_header_value(const std::string& header_block, const std::string& header_lower) {
    size_t pos = header_block.find("\r\n");
    if (pos == std::string::npos) return std::nullopt;
    pos += 2; // Skip request line

    while (pos < header_block.size()) {
        size_t next = header_block.find("\r\n", pos);
        std::string line = (next == std::string::npos)
            ? header_block.substr(pos)
            : header_block.substr(pos, next - pos);
        size_t colon = line.find(':');
        if (colon != std::string::npos) {
            std::string name = to_lower_ascii(trim_ws(line.substr(0, colon)));
            if (name == header_lower) {
                return trim_ws(line.substr(colon + 1));
            }
        }
        if (next == std::string::npos) break;
        pos = next + 2;
    }
    return std::nullopt;
}

bool parse_strict_size_t(const std::string& s, size_t& out) {
    if (s.empty()) return false;
    size_t val = 0;
    for (unsigned char c : s) {
        if (!std::isdigit(c)) return false;
        size_t digit = static_cast<size_t>(c - '0');
        if (val > (std::numeric_limits<size_t>::max() - digit) / 10) return false;
        val = val * 10 + digit;
    }
    out = val;
    return true;
}

std::optional<std::string> url_decode(const std::string& in) {
    std::string decoded;
    decoded.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%') {
            if (i + 2 >= in.size()) return std::nullopt;
            unsigned char h1 = static_cast<unsigned char>(in[i + 1]);
            unsigned char h2 = static_cast<unsigned char>(in[i + 2]);
            if (!std::isxdigit(h1) || !std::isxdigit(h2)) return std::nullopt;
            char hex_buf[3] = { in[i + 1], in[i + 2], '\0' };
            char* endp = nullptr;
            unsigned long val = std::strtoul(hex_buf, &endp, 16);
            if (!endp || *endp != '\0' || val == 0) return std::nullopt;
            decoded.push_back(static_cast<char>(val));
            i += 2;
        } else if (in[i] == '\0') {
            return std::nullopt;
        } else {
            decoded.push_back(in[i]);
        }
    }
    return decoded;
}

std::optional<std::string> extract_query_param(const std::string& uri, const std::string& key) {
    size_t qpos = uri.find('?');
    if (qpos == std::string::npos) return std::nullopt;
    std::string query = uri.substr(qpos + 1);
    size_t pos = 0;
    std::string prefix = key + "=";
    while (pos <= query.size()) {
        size_t amp = query.find('&', pos);
        std::string pair = (amp == std::string::npos)
            ? query.substr(pos)
            : query.substr(pos, amp - pos);
        if (pair.rfind(prefix, 0) == 0) {
            return pair.substr(prefix.size());
        }
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return std::nullopt;
}

std::string make_json_error(const std::string& msg) {
    return nlohmann::json({{"error", msg}}).dump();
}

std::string make_http_headers(int status_code, const std::string& status_text,
                              const std::string& content_type, size_t content_length,
                              const std::string& extra_headers = "") {
    std::ostringstream header;
    header << "HTTP/1.1 " << status_code << " " << status_text << "\r\n"
           << "Content-Type: " << content_type << "\r\n"
           << "Content-Length: " << content_length << "\r\n"
           << extra_headers
           << "Connection: close\r\n\r\n";
    return header.str();
}

bool send_all(int fd, const char* data, size_t len) {
    size_t total_sent = 0;
    while (total_sent < len) {
        ssize_t n = send(fd, data + total_sent, len - total_sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        total_sent += static_cast<size_t>(n);
    }
    return true;
}

void send_json_response(int fd, int status_code, const std::string& status_text, const std::string& json_body) {
    std::string headers = make_http_headers(status_code, status_text, "application/json; charset=utf-8", json_body.size());
    if (send_all(fd, headers.data(), headers.size()) && !json_body.empty()) {
        send_all(fd, json_body.data(), json_body.size());
    }
}

std::string sanitize_upload_filename(const std::string& raw) {
    auto decoded_opt = url_decode(raw);
    if (!decoded_opt || decoded_opt->empty()) return "";

    std::string normalized = *decoded_opt;
    std::replace(normalized.begin(), normalized.end(), '\\', '/');
    std::string base = std::filesystem::path(normalized).filename().string();

    if (base.empty() || base == "." || base == ".." || base[0] == '.') {
        return "";
    }

    std::string clean;
    clean.reserve(base.size());
    for (unsigned char c : base) {
        if (c < 0x20 || c == 0x7f || c == '/' || c == '\\' || c == ':') {
            clean.push_back('_');
        } else {
            clean.push_back(static_cast<char>(c));
        }
    }
    if (clean.empty() || clean == "." || clean == "..") return "";
    return clean;
}

bool is_path_strictly_within(const std::filesystem::path& child, const std::filesystem::path& base) {
    if (base.empty() || child.empty()) return false;
    auto bi = base.begin();
    auto ci = child.begin();
    for (; bi != base.end(); ++bi, ++ci) {
        if (ci == child.end() || *ci != *bi) return false;
    }
    return ci != child.end();
}

enum class MediaPathStatus {
    Ok,
    NotFound,
    Forbidden
};

struct MediaPathResult {
    MediaPathStatus status = MediaPathStatus::Forbidden;
    std::filesystem::path resolved_path;
};

MediaPathResult resolve_safe_media_path(const std::string& raw_file) {
    auto decoded_opt = url_decode(raw_file);
    if (!decoded_opt || decoded_opt->empty()) {
        return {MediaPathStatus::Forbidden, {}};
    }
    const std::string& decoded = *decoded_opt;
    if (decoded.find('\0') != std::string::npos || decoded == "." || decoded == "..") {
        return {MediaPathStatus::Forbidden, {}};
    }
    // Reject Windows-style backslashes to avoid ambiguity
    if (decoded.find('\\') != std::string::npos) {
        return {MediaPathStatus::Forbidden, {}};
    }

    std::error_code ec;
    std::filesystem::path cwd = std::filesystem::current_path(ec);
    if (ec) return {MediaPathStatus::Forbidden, {}};

    std::filesystem::path media_base = std::filesystem::weakly_canonical(cwd / "assets" / "media", ec);
    if (ec) return {MediaPathStatus::Forbidden, {}};
    std::filesystem::path tests_base = std::filesystem::weakly_canonical(cwd / "tests", ec);
    if (ec) return {MediaPathStatus::Forbidden, {}};

    std::filesystem::path req_path(decoded);
    std::filesystem::path target;

    if (!req_path.has_parent_path() && !req_path.is_absolute()) {
        // Bare filename: check assets/media/<name>
        target = std::filesystem::weakly_canonical(media_base / req_path, ec);
        if (ec) return {MediaPathStatus::Forbidden, {}};
    } else {
        std::filesystem::path unresolved = req_path.is_absolute() ? req_path : (cwd / req_path);
        target = std::filesystem::weakly_canonical(unresolved, ec);
        if (ec) return {MediaPathStatus::Forbidden, {}};
    }

    if (!is_path_strictly_within(target, media_base) && !is_path_strictly_within(target, tests_base)) {
        return {MediaPathStatus::Forbidden, {}};
    }

    if (!std::filesystem::exists(target, ec)) {
        return {MediaPathStatus::NotFound, {}};
    }
    if (!std::filesystem::is_regular_file(target, ec)) {
        return {MediaPathStatus::Forbidden, {}};
    }

    return {MediaPathStatus::Ok, target};
}

std::string sanitize_disposition_filename(const std::string& name) {
    std::string out;
    out.reserve(name.size());
    for (unsigned char c : name) {
        if (std::isalnum(c) || c == '.' || c == '_' || c == '-' || c == ' ') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
        }
    }
    if (out.empty()) out = "download.bin";
    return out;
}

std::string guess_media_mime_type(const std::filesystem::path& p) {
    std::string ext = to_lower_ascii(p.extension().string());
    if (ext == ".mp4" || ext == ".m4v") return "video/mp4";
    if (ext == ".mkv") return "video/x-matroska";
    if (ext == ".webm") return "video/webm";
    if (ext == ".mov") return "video/quicktime";
    if (ext == ".avi") return "video/x-msvideo";
    if (ext == ".png") return "image/png";
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    return "application/octet-stream";
}

enum class RangeParseStatus {
    None,
    Valid,
    Invalid
};

RangeParseStatus parse_byte_range(const std::string& range_header, uint64_t file_size,
                                  uint64_t& start_out, uint64_t& end_out) {
    std::string r = to_lower_ascii(trim_ws(range_header));
    if (r.rfind("bytes=", 0) != 0) return RangeParseStatus::Invalid;
    std::string spec = trim_ws(r.substr(6));
    if (spec.empty() || spec.find(',') != std::string::npos) return RangeParseStatus::Invalid;

    size_t dash = spec.find('-');
    if (dash == std::string::npos || file_size == 0) return RangeParseStatus::Invalid;

    std::string start_s = trim_ws(spec.substr(0, dash));
    std::string end_s = trim_ws(spec.substr(dash + 1));

    if (start_s.empty() && end_s.empty()) return RangeParseStatus::Invalid;

    if (start_s.empty()) {
        // Suffix byte range: bytes=-N
        size_t suffix = 0;
        if (!parse_strict_size_t(end_s, suffix) || suffix == 0) return RangeParseStatus::Invalid;
        start_out = (suffix >= file_size) ? 0 : (file_size - suffix);
        end_out = file_size - 1;
        return RangeParseStatus::Valid;
    }

    size_t parsed_start = 0;
    if (!parse_strict_size_t(start_s, parsed_start) || parsed_start >= file_size) {
        return RangeParseStatus::Invalid;
    }
    start_out = parsed_start;

    if (end_s.empty()) {
        end_out = file_size - 1;
        return RangeParseStatus::Valid;
    }

    size_t parsed_end = 0;
    if (!parse_strict_size_t(end_s, parsed_end) || parsed_end < start_out) {
        return RangeParseStatus::Invalid;
    }
    end_out = std::min<uint64_t>(parsed_end, file_size - 1);
    return RangeParseStatus::Valid;
}

} // namespace

// HttpServerModule Implementation

HttpServerModule::HttpServerModule(InputModule* input_module, const std::string& config_path,
                                   std::atomic<bool>& reload_flag, int port, int display_w, int display_h)
    : input_module_(input_module),
      config_path_(config_path),
      reload_flag_(reload_flag),
      port_(port > 0 ? port : 8080),
      display_w_(display_w > 0 ? display_w : 1920),
      display_h_(display_h > 0 ? display_h : 1080) {
    ip_address_ = get_local_ip();
    web_address_ = "http://" + ip_address_ + ":" + std::to_string(port_.load());
    generate_qr_code(web_address_);
}

HttpServerModule::~HttpServerModule() {
    stop();
}

std::string HttpServerModule::get_web_address() const {
    std::lock_guard<std::mutex> lock(ip_mutex_);
    return web_address_;
}

std::string HttpServerModule::get_ip_address() const {
    std::lock_guard<std::mutex> lock(ip_mutex_);
    return ip_address_;
}

int HttpServerModule::get_port() const {
    return port_.load();
}

QrCodeImage HttpServerModule::get_qr_code_image() {
    std::lock_guard<std::mutex> lock(qr_mutex_);
    qr_code_updated_ = false;
    return qr_image_;
}

std::optional<int> HttpServerModule::pop_video_trigger() {
    std::lock_guard<std::mutex> lock(trigger_mutex_);
    if (pending_triggers_.empty()) {
        return std::nullopt;
    }
    int idx = pending_triggers_.front();
    pending_triggers_.erase(pending_triggers_.begin());
    return idx;
}

void HttpServerModule::push_video_trigger(int index) {
    std::lock_guard<std::mutex> lock(trigger_mutex_);
    pending_triggers_.push_back(index);
}

void HttpServerModule::update_status(const SystemStatusSnapshot& snapshot) {
    std::lock_guard<std::mutex> lock(status_mutex_);
    status_snapshot_ = snapshot;
}

std::string HttpServerModule::build_status_json() const {
    SystemStatusSnapshot snap;
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        snap = status_snapshot_;
    }
    std::string ip;
    std::string web_addr;
    {
        std::lock_guard<std::mutex> lock(ip_mutex_);
        ip = ip_address_;
        web_addr = web_address_;
    }

    nlohmann::json videos_arr = nlohmann::json::array();
    for (const auto& v : snap.videos) {
        videos_arr.push_back({
            {"index", v.index},
            {"enabled", v.enabled},
            {"started", v.started},
            {"loaded", v.loaded},
            {"paused", v.paused},
            {"audio_enabled", v.audio_enabled},
            {"playlist_index", v.playlist_index},
            {"playlist_count", v.playlist_count},
            {"current_pos_sec", v.current_pos_sec},
            {"duration_sec", v.duration_sec}
        });
    }

    nlohmann::json cameras_arr = nlohmann::json::array();
    for (const auto& c : snap.cameras) {
        cameras_arr.push_back({
            {"index", c.index},
            {"enabled", c.enabled},
            {"open", c.open},
            {"device_name", c.device_name},
            {"device_path", c.device_path}
        });
    }

    nlohmann::json j = {
        {"online", true},
        {"ip_address", ip},
        {"port", port_.load()},
        {"web_address", web_addr},
        {"display", {
            {"width", snap.display_width > 0 ? snap.display_width : display_w_},
            {"height", snap.display_height > 0 ? snap.display_height : display_h_},
            {"headless", snap.headless},
            {"screen_blanked", snap.screen_blanked},
            {"videos_hidden", snap.videos_hidden}
        }},
        {"uptime_sec", snap.uptime_sec},
        {"performance", {
            {"cpu_usage", snap.cpu_usage},
            {"ram_usage_mb", snap.ram_usage_mb},
            {"gpu_freq_mhz", snap.gpu_freq_mhz},
            {"gpu_max_freq_mhz", snap.gpu_max_freq_mhz},
            {"temperature_c", snap.temperature_c}
        }},
        {"services", {
            {"weather_online", snap.weather_online},
            {"stock_online", snap.stock_online},
            {"news_online", snap.news_online},
            {"news_enabled", snap.news_enabled},
            {"has_weather_data", snap.has_weather_data},
            {"weather_summary", snap.weather_summary},
            {"weather_temp_c", snap.weather_temp_c}
        }},
        {"videos", videos_arr},
        {"cameras", cameras_arr},
        {"config_errors", snap.config_errors}
    };
    return j.dump();
}

void HttpServerModule::start() {
    if (running_.exchange(true)) {
        return;
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    thread_ = std::thread(&HttpServerModule::listen_loop, this);
}

void HttpServerModule::stop() {
    running_.store(false);
    {
        std::lock_guard<std::mutex> lock(fd_mutex_);
        int fd = server_fd_.load();
        if (fd >= 0) {
            shutdown(fd, SHUT_RDWR);
        }
    }
    if (thread_.joinable()) {
        thread_.join();
    }
}

void HttpServerModule::generate_qr_code(const std::string& text) {
    try {
        qrcodegen::QrCode qr = qrcodegen::QrCode::encodeText(text.c_str(), qrcodegen::QrCode::Ecc::LOW);
        int N = qr.getSize();
        int border = 2;
        int N_bordered = N + border * 2;
        int S = 8;
        int tex_size = N_bordered * S;

        std::vector<uint8_t> rgba(static_cast<size_t>(tex_size) * tex_size * 4, 255); // Default to white

        for (int y = 0; y < N; ++y) {
            for (int x = 0; x < N; ++x) {
                if (qr.getModule(x, y)) {
                    // Fill SxS block with black
                    for (int sy = 0; sy < S; ++sy) {
                        for (int sx = 0; sx < S; ++sx) {
                            int out_y = (y + border) * S + sy;
                            int out_x = (x + border) * S + sx;
                            int idx = (out_y * tex_size + out_x) * 4;
                            rgba[idx + 0] = 0;   // R
                            rgba[idx + 1] = 0;   // G
                            rgba[idx + 2] = 0;   // B
                            rgba[idx + 3] = 255; // A
                        }
                    }
                }
            }
        }

        std::lock_guard<std::mutex> lock(qr_mutex_);
        qr_image_.rgba_pixels = std::move(rgba);
        qr_image_.size = tex_size;
        qr_code_updated_ = true;
        std::cout << "[HttpServer] Generated QR Code for: " << text << " (Texture Size: " << tex_size << "x" << tex_size << ")\n";
    } catch (const std::exception& e) {
        std::cerr << "[HttpServer] Failed to generate QR Code: " << e.what() << "\n";
    }
}

std::string HttpServerModule::get_local_ip() const {
    return utils::get_primary_local_ip();
}

void HttpServerModule::listen_loop() {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        std::cerr << "[HttpServer] Socket creation failed!\n";
        running_.store(false);
        return;
    }

    auto cleanup_fd = [this]() {
        int fd_to_close = -1;
        {
            std::lock_guard<std::mutex> lock(fd_mutex_);
            fd_to_close = server_fd_.exchange(-1);
        }
        if (fd_to_close >= 0) {
            close(fd_to_close);
        }
        running_.store(false);
    };

    {
        std::lock_guard<std::mutex> lock(fd_mutex_);
        server_fd_.store(fd);
    }

    if (!running_.load()) {
        cleanup_fd();
        return;
    }

    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = INADDR_ANY;

    int initial_port = port_.load();
    address.sin_port = htons(static_cast<uint16_t>(initial_port));

    bool bound = (bind(fd, reinterpret_cast<struct sockaddr*>(&address), sizeof(address)) == 0);
    if (!bound) {
        std::cerr << "[HttpServer] Bind failed on port " << initial_port << "! Trying fallback ports...\n";
        for (int p = 8081; p < 8090; ++p) {
            if (p == initial_port) continue;
            address.sin_port = htons(static_cast<uint16_t>(p));
            if (bind(fd, reinterpret_cast<struct sockaddr*>(&address), sizeof(address)) == 0) {
                port_.store(p);
                std::string updated_web_addr;
                {
                    std::lock_guard<std::mutex> lock(ip_mutex_);
                    web_address_ = "http://" + ip_address_ + ":" + std::to_string(p);
                    updated_web_addr = web_address_;
                }
                generate_qr_code(updated_web_addr);
                bound = true;
                break;
            }
        }
        if (!bound) {
            std::cerr << "[HttpServer] Failed to bind to any fallback port. Exiting server thread.\n";
            cleanup_fd();
            return;
        }
    }

    if (listen(fd, 16) < 0) {
        std::cerr << "[HttpServer] Listen failed!\n";
        cleanup_fd();
        return;
    }

    {
        std::lock_guard<std::mutex> lock(ip_mutex_);
        std::cout << "[HttpServer] Running on: " << web_address_ << "\n";
    }

    auto last_ip_check = std::chrono::steady_clock::now();

    while (running_.load()) {
        // Periodically check for IP address changes (every 5 seconds)
        auto now_time = std::chrono::steady_clock::now();
        if (now_time - last_ip_check >= std::chrono::seconds(5)) {
            last_ip_check = now_time;
            std::string new_ip = get_local_ip();
            if (!new_ip.empty()) {
                bool ip_changed = false;
                std::string current_web_addr;
                {
                    std::lock_guard<std::mutex> lock(ip_mutex_);
                    if (new_ip != ip_address_) {
                        std::cout << "[HttpServer] IP address changed from " << ip_address_ << " to " << new_ip << "\n";
                        ip_address_ = new_ip;
                        web_address_ = "http://" + ip_address_ + ":" + std::to_string(port_.load());
                        current_web_addr = web_address_;
                        ip_changed = true;
                    }
                }
                if (ip_changed) {
                    generate_qr_code(current_web_addr);
                }
            }
        }

        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int ret = poll(&pfd, 1, 200); // 200ms timeout
        if (ret < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (ret == 0) continue; // Timeout

        sockaddr_in client_addr{};
        socklen_t addr_len = sizeof(client_addr);
        int client_fd = accept4(fd, reinterpret_cast<struct sockaddr*>(&client_addr), &addr_len, SOCK_CLOEXEC);
        if (client_fd < 0) {
            if (errno == EMFILE || errno == ENFILE) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            continue;
        }

        // Set timeouts on client socket (30s recv for uploads, 15s send)
        struct timeval rcv_tv{30, 0};
        struct timeval snd_tv{15, 0};
        setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &rcv_tv, sizeof(rcv_tv));
        setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));

        std::string request;
        std::vector<char> buf(4096);
        bool header_too_large = false;

        while (request.find("\r\n\r\n") == std::string::npos) {
            ssize_t n = recv(client_fd, buf.data(), buf.size(), 0);
            if (n <= 0) break;
            request.append(buf.data(), static_cast<size_t>(n));
            if (request.size() > MAX_HEADER_BYTES) {
                header_too_large = true;
                break;
            }
        }

        if (header_too_large) {
            send_json_response(client_fd, 431, "Request Header Fields Too Large",
                               make_json_error("HTTP headers exceed maximum size"));
            close(client_fd);
            continue;
        }

        size_t header_end = request.find("\r\n\r\n");
        if (header_end == std::string::npos) {
            close(client_fd);
            continue;
        }

        std::string header_block = request.substr(0, header_end);
        std::string initial_body = request.substr(header_end + 4);

        // Parse Request-Line (Method and URI)
        size_t first_crlf = header_block.find("\r\n");
        std::string request_line = (first_crlf == std::string::npos) ? header_block : header_block.substr(0, first_crlf);
        std::istringstream ss(request_line);
        std::string method, uri;
        ss >> method >> uri;
        if (method.empty() || uri.empty()) {
            send_json_response(client_fd, 400, "Bad Request", make_json_error("Malformed HTTP request line"));
            close(client_fd);
            continue;
        }

        size_t qpos = uri.find('?');
        std::string path_only = (qpos == std::string::npos) ? uri : uri.substr(0, qpos);

        // Parse Content-Length case-insensitively
        size_t content_len = 0;
        if (auto cl_val = get_header_value(header_block, "content-length")) {
            if (!parse_strict_size_t(*cl_val, content_len)) {
                send_json_response(client_fd, 400, "Bad Request", make_json_error("Invalid Content-Length header"));
                close(client_fd);
                continue;
            }
        }

        auto x_filename_opt = get_header_value(header_block, "x-filename");
        auto range_header_opt = get_header_value(header_block, "range");

        // Handle streaming upload separately before buffering anything large in RAM
        if (method == "POST" && path_only == "/api/upload") {
            if (content_len > MAX_UPLOAD_BYTES) {
                send_json_response(client_fd, 413, "Payload Too Large",
                                   make_json_error("Upload exceeds maximum allowed size of 512MB"));
                close(client_fd);
                continue;
            }
            if (!x_filename_opt || x_filename_opt->empty()) {
                send_json_response(client_fd, 400, "Bad Request", make_json_error("Missing X-Filename header"));
                close(client_fd);
                continue;
            }
            std::string clean_filename = sanitize_upload_filename(*x_filename_opt);
            if (clean_filename.empty()) {
                send_json_response(client_fd, 400, "Bad Request", make_json_error("Invalid X-Filename header"));
                close(client_fd);
                continue;
            }

            try {
                std::filesystem::create_directories("assets/media");
                std::string save_path = "assets/media/" + clean_filename;
                std::string tmp_path = "assets/media/." + clean_filename + ".upload.tmp";

                std::ofstream out_file(tmp_path, std::ios::binary | std::ios::trunc);
                if (!out_file.is_open()) {
                    send_json_response(client_fd, 500, "Internal Server Error",
                                       make_json_error("Failed to open output file"));
                    close(client_fd);
                    continue;
                }

                size_t written = 0;
                if (!initial_body.empty() && content_len > 0) {
                    size_t to_write = std::min(initial_body.size(), content_len);
                    out_file.write(initial_body.data(), static_cast<std::streamsize>(to_write));
                    written += to_write;
                }

                std::vector<char> stream_buf(STREAM_CHUNK_BYTES);
                bool io_ok = !out_file.fail();
                while (io_ok && written < content_len) {
                    size_t to_read = std::min(stream_buf.size(), content_len - written);
                    ssize_t n = recv(client_fd, stream_buf.data(), to_read, 0);
                    if (n < 0) {
                        if (errno == EINTR) continue;
                        io_ok = false;
                        break;
                    }
                    if (n == 0) {
                        io_ok = false;
                        break;
                    }
                    out_file.write(stream_buf.data(), static_cast<std::streamsize>(n));
                    if (out_file.fail()) {
                        io_ok = false;
                        break;
                    }
                    written += static_cast<size_t>(n);
                }

                out_file.close();
                if (!io_ok || out_file.fail() || written != content_len) {
                    std::error_code rm_ec;
                    std::filesystem::remove(tmp_path, rm_ec);
                    send_json_response(client_fd, 400, "Bad Request",
                                       make_json_error("Incomplete or failed upload stream"));
                    close(client_fd);
                    continue;
                }

                std::error_code rn_ec;
                std::filesystem::rename(tmp_path, save_path, rn_ec);
                if (rn_ec) {
                    std::error_code rm_ec;
                    std::filesystem::remove(tmp_path, rm_ec);
                    send_json_response(client_fd, 500, "Internal Server Error",
                                       make_json_error("Failed to finalize uploaded file"));
                } else {
                    send_json_response(client_fd, 200, "OK", "{\"status\":\"ok\"}");
                }
            } catch (const std::exception& e) {
                send_json_response(client_fd, 500, "Internal Server Error", make_json_error(e.what()));
            }
            close(client_fd);
            continue;
        }

        // Enforce body limit for all non-upload endpoints
        if (content_len > MAX_API_BODY_BYTES) {
            send_json_response(client_fd, 413, "Payload Too Large",
                               make_json_error("Request body exceeds maximum allowed size of 2MB"));
            close(client_fd);
            continue;
        }

        std::string body;
        if (content_len > 0) {
            body.reserve(content_len);
            if (!initial_body.empty()) {
                size_t initial_take = std::min(initial_body.size(), content_len);
                body.append(initial_body.data(), initial_take);
            }
            bool body_ok = true;
            while (body.size() < content_len) {
                size_t to_read = std::min(buf.size(), content_len - body.size());
                ssize_t n = recv(client_fd, buf.data(), to_read, 0);
                if (n < 0) {
                    if (errno == EINTR) continue;
                    body_ok = false;
                    break;
                }
                if (n == 0) {
                    body_ok = false;
                    break;
                }
                body.append(buf.data(), static_cast<size_t>(n));
            }
            if (!body_ok) {
                send_json_response(client_fd, 400, "Bad Request", make_json_error("Incomplete request body"));
                close(client_fd);
                continue;
            }
        }

        // Route standard requests
        if (method == "GET" && (path_only == "/" || path_only == "/index.html")) {
            size_t html_len = std::strlen(HTML_CONSOLE);
            std::string headers = make_http_headers(200, "OK", "text/html; charset=utf-8", html_len);
            if (send_all(client_fd, headers.data(), headers.size())) {
                send_all(client_fd, HTML_CONSOLE, html_len);
            }
        }
        else if (method == "GET" && path_only == "/api/display") {
            nlohmann::json resp = {
                {"width", display_w_},
                {"height", display_h_}
            };
            send_json_response(client_fd, 200, "OK", resp.dump());
        }
        else if (method == "GET" && path_only == "/api/status") {
            send_json_response(client_fd, 200, "OK", build_status_json());
        }
        else if (method == "GET" && path_only == "/api/media") {
            try {
                std::filesystem::create_directories("assets/media");
                nlohmann::json files_arr = nlohmann::json::array();

                for (const auto& entry : std::filesystem::directory_iterator("assets/media")) {
                    if (entry.is_regular_file()) {
                        nlohmann::json f;
                        f["name"] = entry.path().filename().string();
                        f["size"] = entry.file_size();
                        files_arr.push_back(f);
                    }
                }
                send_json_response(client_fd, 200, "OK", files_arr.dump());
            } catch (const std::exception& e) {
                send_json_response(client_fd, 500, "Internal Server Error", make_json_error(e.what()));
            }
        }
        else if (method == "GET" && path_only == "/api/media/dimensions") {
            try {
                auto file_param = extract_query_param(uri, "file");
                if (!file_param) {
                    send_json_response(client_fd, 400, "Bad Request", make_json_error("Missing file parameter"));
                } else {
                    auto resolved = resolve_safe_media_path(*file_param);
                    if (resolved.status == MediaPathStatus::Forbidden) {
                        send_json_response(client_fd, 403, "Forbidden", make_json_error("Access denied"));
                    } else if (resolved.status == MediaPathStatus::NotFound) {
                        send_json_response(client_fd, 404, "Not Found", make_json_error("File not found"));
                    } else {
                        ContainerReader reader;
                        auto open_res = reader.open(resolved.resolved_path.string());
                        if (!open_res) {
                            send_json_response(client_fd, 400, "Bad Request",
                                               make_json_error("Failed to open media file"));
                        } else {
                            int v_stream = reader.find_video_stream();
                            if (v_stream < 0) {
                                send_json_response(client_fd, 400, "Bad Request",
                                                   make_json_error("No video stream found in file"));
                            } else {
                                auto params = reader.get_codec_params(v_stream);
                                if (!params) {
                                    send_json_response(client_fd, 400, "Bad Request",
                                                       make_json_error("No codec parameters found"));
                                } else {
                                    nlohmann::json dim_json = {
                                        {"width", params->width},
                                        {"height", params->height}
                                    };
                                    send_json_response(client_fd, 200, "OK", dim_json.dump());
                                }
                            }
                        }
                    }
                }
            } catch (const std::exception& e) {
                send_json_response(client_fd, 400, "Bad Request", make_json_error(e.what()));
            }
        }
        else if (method == "GET" && path_only == "/api/media/download") {
            try {
                auto file_param = extract_query_param(uri, "file");
                if (!file_param) {
                    send_json_response(client_fd, 400, "Bad Request", make_json_error("Missing file parameter"));
                } else {
                    auto resolved = resolve_safe_media_path(*file_param);
                    if (resolved.status == MediaPathStatus::Forbidden) {
                        send_json_response(client_fd, 403, "Forbidden", make_json_error("Access denied"));
                    } else if (resolved.status == MediaPathStatus::NotFound) {
                        send_json_response(client_fd, 404, "Not Found", make_json_error("File not found"));
                    } else {
                        std::error_code sz_ec;
                        uint64_t file_size = std::filesystem::file_size(resolved.resolved_path, sz_ec);
                        if (sz_ec) {
                            send_json_response(client_fd, 500, "Internal Server Error",
                                               make_json_error("Failed to inspect media file"));
                        } else {
                            uint64_t start = 0;
                            uint64_t end = (file_size > 0) ? (file_size - 1) : 0;
                            RangeParseStatus range_status = RangeParseStatus::None;

                            if (range_header_opt) {
                                range_status = parse_byte_range(*range_header_opt, file_size, start, end);
                            }

                            if (range_status == RangeParseStatus::Invalid) {
                                std::string extra = "Content-Range: bytes */" + std::to_string(file_size) + "\r\n";
                                std::string hdrs = make_http_headers(416, "Range Not Satisfiable",
                                                                     "application/json", 0, extra);
                                send_all(client_fd, hdrs.data(), hdrs.size());
                            } else {
                                std::ifstream f(resolved.resolved_path, std::ios::binary);
                                if (!f.is_open()) {
                                    send_json_response(client_fd, 404, "Not Found", make_json_error("File not found"));
                                } else {
                                    uint64_t send_len = (file_size == 0) ? 0 : (end - start + 1);
                                    std::string safe_disp = sanitize_disposition_filename(
                                        resolved.resolved_path.filename().string());
                                    std::string mime = guess_media_mime_type(resolved.resolved_path);

                                    std::ostringstream extra;
                                    extra << "Accept-Ranges: bytes\r\n"
                                          << "Content-Disposition: attachment; filename=\"" << safe_disp << "\"\r\n";
                                    if (range_status == RangeParseStatus::Valid) {
                                        extra << "Content-Range: bytes " << start << "-" << end << "/" << file_size << "\r\n";
                                    }

                                    std::string hdrs = make_http_headers(
                                        range_status == RangeParseStatus::Valid ? 206 : 200,
                                        range_status == RangeParseStatus::Valid ? "Partial Content" : "OK",
                                        mime,
                                        static_cast<size_t>(send_len),
                                        extra.str());

                                    if (send_all(client_fd, hdrs.data(), hdrs.size()) && send_len > 0) {
                                        f.seekg(static_cast<std::streamoff>(start));
                                        std::vector<char> chunk(STREAM_CHUNK_BYTES);
                                        uint64_t remaining = send_len;
                                        while (remaining > 0) {
                                            size_t to_read = static_cast<size_t>(
                                                std::min<uint64_t>(chunk.size(), remaining));
                                            f.read(chunk.data(), static_cast<std::streamsize>(to_read));
                                            std::streamsize actually_read = f.gcount();
                                            if (actually_read <= 0) break;
                                            if (!send_all(client_fd, chunk.data(), static_cast<size_t>(actually_read))) {
                                                break;
                                            }
                                            remaining -= static_cast<uint64_t>(actually_read);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            } catch (const std::exception& e) {
                send_json_response(client_fd, 500, "Internal Server Error", make_json_error(e.what()));
            }
        }
        else if (method == "POST" && path_only == "/api/media/delete") {
            try {
                auto del_json = nlohmann::json::parse(body);
                if (!del_json.contains("file") || !del_json["file"].is_string()) {
                    send_json_response(client_fd, 400, "Bad Request", make_json_error("Missing file field"));
                } else {
                    std::string requested = del_json["file"];
                    if (requested.empty() || requested.find('/') != std::string::npos ||
                        requested.find('\\') != std::string::npos || requested == "." || requested == "..") {
                        send_json_response(client_fd, 403, "Forbidden", make_json_error("Invalid media filename"));
                    } else {
                        std::error_code ec;
                        std::filesystem::path cwd = std::filesystem::current_path(ec);
                        std::filesystem::path media_base = std::filesystem::weakly_canonical(cwd / "assets" / "media", ec);
                        std::filesystem::path target = std::filesystem::weakly_canonical(media_base / requested, ec);

                        if (ec || !is_path_strictly_within(target, media_base)) {
                            send_json_response(client_fd, 403, "Forbidden", make_json_error("Access denied"));
                        } else if (!std::filesystem::exists(target, ec)) {
                            send_json_response(client_fd, 404, "Not Found", make_json_error("File not found"));
                        } else if (!std::filesystem::is_regular_file(target, ec)) {
                            send_json_response(client_fd, 403, "Forbidden", make_json_error("Access denied"));
                        } else {
                            std::filesystem::remove(target, ec);
                            if (ec) {
                                send_json_response(client_fd, 500, "Internal Server Error",
                                                   make_json_error("Failed to remove file"));
                            } else {
                                send_json_response(client_fd, 200, "OK", "{\"status\":\"ok\"}");
                            }
                        }
                    }
                }
            } catch (const std::exception& e) {
                send_json_response(client_fd, 400, "Bad Request", make_json_error(e.what()));
            }
        }
        else if (method == "GET" && path_only == "/api/config") {
            std::ifstream f(config_path_);
            if (f.is_open()) {
                std::stringstream buffer;
                buffer << f.rdbuf();
                std::string cfg_body = buffer.str();
                std::string headers = make_http_headers(200, "OK", "application/json; charset=utf-8", cfg_body.size());
                if (send_all(client_fd, headers.data(), headers.size()) && !cfg_body.empty()) {
                    send_all(client_fd, cfg_body.data(), cfg_body.size());
                }
            } else {
                send_json_response(client_fd, 500, "Internal Server Error", make_json_error("Config file not found"));
            }
        }
        else if (method == "POST" && path_only == "/api/config") {
            std::string tmp_path = config_path_ + ".validate.tmp";
            auto cleanup_tmp = [&tmp_path]() {
                std::error_code rm_ec;
                std::filesystem::remove(tmp_path, rm_ec);
            };
            try {
                auto new_json = nlohmann::json::parse(body);

                {
                    std::ofstream out_temp(tmp_path, std::ios::trunc);
                    if (!out_temp.is_open()) {
                        send_json_response(client_fd, 500, "Internal Server Error",
                                           make_json_error("Failed to create temporary validation file"));
                        close(client_fd);
                        continue;
                    }
                    out_temp << new_json.dump(4);
                    out_temp.flush();
                    if (out_temp.fail()) {
                        out_temp.close();
                        cleanup_tmp();
                        send_json_response(client_fd, 500, "Internal Server Error",
                                           make_json_error("Failed to write temporary validation file"));
                        close(client_fd);
                        continue;
                    }
                }

                ConfigModule parser;
                auto load_res = parser.load_or_create_config(tmp_path);
                std::vector<std::string> validation_errors;

                if (load_res) {
                    validation_errors = ConfigValidator::validate(load_res.value());
                } else {
                    validation_errors.push_back("JSON parsing error inside display engine");
                }

                if (!validation_errors.empty()) {
                    cleanup_tmp();
                    nlohmann::json err_resp;
                    err_resp["errors"] = validation_errors;
                    send_json_response(client_fd, 400, "Bad Request", err_resp.dump());
                } else {
                    std::error_code rn_ec;
                    std::filesystem::rename(tmp_path, config_path_, rn_ec);
                    if (rn_ec) {
                        cleanup_tmp();
                        send_json_response(client_fd, 500, "Internal Server Error",
                                           make_json_error("Failed to commit validated configuration"));
                    } else {
                        reload_flag_ = true;
                        send_json_response(client_fd, 200, "OK", "{\"status\":\"ok\"}");
                    }
                }
            } catch (const std::exception& e) {
                cleanup_tmp();
                nlohmann::json err_resp;
                err_resp["errors"] = { std::string("JSON Parse Error: ") + e.what() };
                send_json_response(client_fd, 400, "Bad Request", err_resp.dump());
            }
        }
        else if (method == "POST" && path_only == "/api/video/trigger") {
            try {
                auto trigger_json = nlohmann::json::parse(body);
                if (trigger_json.contains("video_index") && trigger_json["video_index"].is_number_integer()) {
                    int video_idx = trigger_json["video_index"];

                    int max_videos = 0;
                    std::ifstream f(config_path_);
                    if (!f.is_open()) {
                        std::filesystem::path p = config_path_;
                        for (int i = 0; i < 4; ++i) {
                            p = "../" + p.string();
                            std::ifstream f2(p);
                            if (f2.is_open()) {
                                f = std::move(f2);
                                break;
                            }
                        }
                    }
                    if (f.is_open()) {
                        nlohmann::json j;
                        f >> j;
                        if (j.contains("videos") && j["videos"].is_array()) {
                            max_videos = static_cast<int>(j["videos"].size());
                        }
                    }

                    if (video_idx >= 0 && video_idx < max_videos) {
                        push_video_trigger(video_idx);
                        send_json_response(client_fd, 200, "OK", "{\"status\":\"ok\"}");
                    } else {
                        send_json_response(client_fd, 400, "Bad Request", make_json_error("Video index out of bounds"));
                    }
                } else {
                    send_json_response(client_fd, 400, "Bad Request",
                                       make_json_error("Missing or invalid video_index field"));
                }
            } catch (const std::exception& e) {
                send_json_response(client_fd, 400, "Bad Request", make_json_error(e.what()));
            }
        }
        else if (method == "POST" && path_only == "/api/control") {
            try {
                auto control_json = nlohmann::json::parse(body);
                if (!input_module_) {
                    send_json_response(client_fd, 503, "Service Unavailable",
                                       make_json_error("Input module unavailable"));
                } else if (control_json.contains("key") && control_json["key"].is_string()) {
                    std::string key_name = control_json["key"];
                    uint16_t code = key_name_to_code(key_name);
                    if (code > 0) {
                        input_module_->inject_key(code, 1);
                        send_json_response(client_fd, 200, "OK", "{\"status\":\"ok\"}");
                    } else {
                        send_json_response(client_fd, 400, "Bad Request", make_json_error("Unknown key name"));
                    }
                } else {
                    send_json_response(client_fd, 400, "Bad Request", make_json_error("Missing key field"));
                }
            } catch (const std::exception& e) {
                send_json_response(client_fd, 400, "Bad Request", make_json_error(e.what()));
            }
        }
        else {
            std::string headers = make_http_headers(404, "Not Found", "text/plain", 0);
            send_all(client_fd, headers.data(), headers.size());
        }

        close(client_fd);
    }

    cleanup_fd();
}

} // namespace nuc_display::modules
