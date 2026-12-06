#include "modules/camera_module.hpp"
#include "core/renderer.hpp"

#include <algorithm>
#include <cerrno>
#include <csetjmp>
#include <cstring>
#include <dirent.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <jpeglib.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace nuc_display::modules {

namespace {

uint32_t pixel_format_from_string(const std::string& fmt) {
    if (fmt == "MJPG" || fmt == "mjpg") return V4L2_PIX_FMT_MJPEG;
    if (fmt == "YUYV" || fmt == "yuyv") return V4L2_PIX_FMT_YUYV;
    if (fmt == "NV12" || fmt == "nv12") return V4L2_PIX_FMT_NV12;
    if (fmt == "H264" || fmt == "h264") return V4L2_PIX_FMT_H264;
    return V4L2_PIX_FMT_MJPEG;
}

std::string fourcc_to_string(uint32_t fourcc) {
    char buf[5];
    buf[0] = static_cast<char>(fourcc & 0xFF);
    buf[1] = static_cast<char>((fourcc >> 8) & 0xFF);
    buf[2] = static_cast<char>((fourcc >> 16) & 0xFF);
    buf[3] = static_cast<char>((fourcc >> 24) & 0xFF);
    buf[4] = '\0';
    return std::string(buf);
}

struct CamJpegErrorMgr {
    struct jpeg_error_mgr pub;
    jmp_buf setjmp_buffer;
};

void cam_jpeg_error_exit(j_common_ptr cinfo) {
    auto* myerr = reinterpret_cast<CamJpegErrorMgr*>(cinfo->err);
    longjmp(myerr->setjmp_buffer, 1);
}

bool decode_mjpeg_to_rgb(const uint8_t* mjpeg_data, size_t mjpeg_size,
                         uint8_t* rgb_out, int expected_w, int expected_h) {
    if (!mjpeg_data || mjpeg_size == 0 || !rgb_out || expected_w <= 0 || expected_h <= 0) {
        return false;
    }

    struct jpeg_decompress_struct cinfo{};
    CamJpegErrorMgr jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = cam_jpeg_error_exit;

    if (setjmp(jerr.setjmp_buffer)) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, mjpeg_data, static_cast<unsigned long>(mjpeg_size));
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    cinfo.out_color_space = JCS_RGB;
    jpeg_start_decompress(&cinfo);

    if (static_cast<int>(cinfo.output_width) != expected_w ||
        static_cast<int>(cinfo.output_height) != expected_h) {
        jpeg_abort_decompress(&cinfo);
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    int row_stride = static_cast<int>(cinfo.output_width) * 3;
    while (cinfo.output_scanline < cinfo.output_height) {
        uint8_t* row = rgb_out + static_cast<size_t>(cinfo.output_scanline) * row_stride;
        jpeg_read_scanlines(&cinfo, &row, 1);
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    return true;
}

void convert_yuyv_to_rgb(const uint8_t* src, uint8_t* dst, int w, int h) {
    int pixels = w * h;
    for (int i = 0; i < pixels; i += 2) {
        int y0 = src[0];
        int u = src[1];
        int y1 = src[2];
        int v = src[3];
        src += 4;
        int c0 = y0 - 16, c1 = y1 - 16, d = u - 128, e = v - 128;
        dst[0] = static_cast<uint8_t>(std::clamp((298 * c0 + 409 * e + 128) >> 8, 0, 255));
        dst[1] = static_cast<uint8_t>(std::clamp((298 * c0 - 100 * d - 208 * e + 128) >> 8, 0, 255));
        dst[2] = static_cast<uint8_t>(std::clamp((298 * c0 + 516 * d + 128) >> 8, 0, 255));
        dst[3] = static_cast<uint8_t>(std::clamp((298 * c1 + 409 * e + 128) >> 8, 0, 255));
        dst[4] = static_cast<uint8_t>(std::clamp((298 * c1 - 100 * d - 208 * e + 128) >> 8, 0, 255));
        dst[5] = static_cast<uint8_t>(std::clamp((298 * c1 + 516 * d + 128) >> 8, 0, 255));
        dst += 6;
    }
}

void convert_nv12_to_rgb(const uint8_t* src, uint8_t* dst, int w, int h, int stride) {
    const uint8_t* y_plane = src;
    const uint8_t* uv_plane = src + static_cast<size_t>(stride) * h;
    for (int j = 0; j < h; ++j) {
        const uint8_t* y_row = y_plane + static_cast<size_t>(j) * stride;
        const uint8_t* uv_row = uv_plane + static_cast<size_t>(j / 2) * stride;
        for (int i = 0; i < w; ++i) {
            int y = y_row[i] - 16;
            int uv_idx = (i & ~1);
            int u = uv_row[uv_idx] - 128;
            int v = uv_row[uv_idx + 1] - 128;
            dst[0] = static_cast<uint8_t>(std::clamp((298 * y + 409 * v + 128) >> 8, 0, 255));
            dst[1] = static_cast<uint8_t>(std::clamp((298 * y - 100 * u - 208 * v + 128) >> 8, 0, 255));
            dst[2] = static_cast<uint8_t>(std::clamp((298 * y + 516 * u + 128) >> 8, 0, 255));
            dst += 3;
        }
    }
}

} // namespace

CameraModule::CameraModule() {}

CameraModule::~CameraModule() {
    close();
}

bool CameraModule::is_capture_device(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return false;

    struct v4l2_capability cap{};
    if (ioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) {
        ::close(fd);
        return false;
    }

    bool is_capture = (cap.capabilities & V4L2_CAP_VIDEO_CAPTURE) &&
                      (cap.capabilities & V4L2_CAP_STREAMING);
    ::close(fd);
    return is_capture;
}

std::string CameraModule::find_camera_device() {
    DIR* dir = opendir("/sys/class/video4linux");
    if (!dir) return "";

    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        if (strncmp(entry->d_name, "video", 5) != 0) continue;

        std::string name_path = "/sys/class/video4linux/" + std::string(entry->d_name) + "/name";
        std::string dev_path = "/dev/" + std::string(entry->d_name);

        std::ifstream name_file(name_path);
        if (name_file) {
            std::string name;
            std::getline(name_file, name);
            if (name.find("Metadata") != std::string::npos ||
                name.find("metadata") != std::string::npos) {
                continue;
            }
        }

        if (is_capture_device(dev_path)) {
            closedir(dir);
            std::cout << "[Camera] Auto-detected camera: " << dev_path << "\n";
            return dev_path;
        }
    }
    closedir(dir);
    return "";
}

bool CameraModule::open(const CameraConfig& config) {
    if (v4l2_fd_ >= 0) close();

    std::string device = config.device;
    if (device.empty()) {
        device = find_camera_device();
        if (device.empty()) {
            std::cerr << "[Camera] No camera device found for auto-detect.\n";
            return false;
        }
    }

    uint32_t fourcc = pixel_format_from_string(config.pixel_format);
    if (!init_v4l2(device, config.width, config.height, config.fps, fourcc)) {
        return false;
    }

    if (!start_streaming()) {
        cleanup_v4l2();
        return false;
    }

    last_frame_tp_ = std::chrono::steady_clock::now();
    alive_ = true;

    if (sw_upload_) {
        thread_running_ = true;
        capture_thread_ = std::thread(&CameraModule::capture_loop, this);
    }

    std::cout << "[Camera] Opened " << device_name_ << " (" << device_path_
              << ") @ " << capture_width_ << "x" << capture_height_
              << " " << fourcc_to_string(capture_fourcc_)
              << (use_dmabuf_ ? " [DMA-BUF zero-copy]" : " [background software upload]") << "\n";
    return true;
}

bool CameraModule::init_v4l2(const std::string& device, int w, int h, int fps, uint32_t fourcc) {
    v4l2_fd_ = ::open(device.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (v4l2_fd_ < 0) {
        std::cerr << "[Camera] Failed to open " << device << ": " << strerror(errno) << "\n";
        return false;
    }
    device_path_ = device;

    struct v4l2_capability cap{};
    if (ioctl(v4l2_fd_, VIDIOC_QUERYCAP, &cap) == 0) {
        device_name_ = reinterpret_cast<const char*>(cap.card);
    }

    if (!(cap.capabilities & V4L2_CAP_VIDEO_CAPTURE) || !(cap.capabilities & V4L2_CAP_STREAMING)) {
        std::cerr << "[Camera] " << device << " does not support capture + streaming.\n";
        cleanup_v4l2();
        return false;
    }

    struct v4l2_format fmt{};
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = static_cast<uint32_t>(w);
    fmt.fmt.pix.height = static_cast<uint32_t>(h);
    fmt.fmt.pix.pixelformat = fourcc;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;

    if (ioctl(v4l2_fd_, VIDIOC_S_FMT, &fmt) == 0) {
        capture_fourcc_ = fmt.fmt.pix.pixelformat;
        capture_width_ = static_cast<int>(fmt.fmt.pix.width);
        capture_height_ = static_cast<int>(fmt.fmt.pix.height);
        capture_bytesperline_ = static_cast<int>(fmt.fmt.pix.bytesperline);

        if (capture_width_ != w || capture_height_ != h) {
            std::cerr << "[Camera] Warning: Kernel adjusted resolution for " << device
                      << " from " << w << "x" << h << " to "
                      << capture_width_ << "x" << capture_height_ << "\n";
        }
        if (capture_fourcc_ != fourcc) {
            std::cerr << "[Camera] Warning: Kernel ignored requested format " << fourcc_to_string(fourcc)
                      << " and chose " << fourcc_to_string(capture_fourcc_) << "\n";
        }
    } else {
        std::cerr << "[Camera] Failed to set format " << fourcc_to_string(fourcc)
                  << " at " << w << "x" << h << " on " << device << "\n";
        cleanup_v4l2();
        return false;
    }

    struct v4l2_streamparm parm{};
    parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    parm.parm.capture.timeperframe.numerator = 1;
    parm.parm.capture.timeperframe.denominator = static_cast<uint32_t>(fps);
    ioctl(v4l2_fd_, VIDIOC_S_PARM, &parm);

    struct v4l2_requestbuffers req{};
    req.count = NUM_BUFFERS;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;

    if (ioctl(v4l2_fd_, VIDIOC_REQBUFS, &req) < 0) {
        std::cerr << "[Camera] VIDIOC_REQBUFS failed: " << strerror(errno) << "\n";
        cleanup_v4l2();
        return false;
    }

    buffers_.resize(req.count);

    const bool is_compressed = (capture_fourcc_ == V4L2_PIX_FMT_MJPEG ||
                                capture_fourcc_ == V4L2_PIX_FMT_JPEG ||
                                capture_fourcc_ == V4L2_PIX_FMT_H264);
    use_dmabuf_ = !is_compressed;

    for (unsigned int i = 0; i < req.count; ++i) {
        struct v4l2_buffer buf{};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;

        if (ioctl(v4l2_fd_, VIDIOC_QUERYBUF, &buf) < 0) {
            std::cerr << "[Camera] VIDIOC_QUERYBUF failed for buffer " << i << "\n";
            cleanup_v4l2();
            return false;
        }

        buffers_[i].length = buf.length;
        buffers_[i].start = mmap(nullptr, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, v4l2_fd_, buf.m.offset);

        if (buffers_[i].start == MAP_FAILED) {
            std::cerr << "[Camera] mmap failed for buffer " << i << "\n";
            buffers_[i].start = nullptr;
            cleanup_v4l2();
            return false;
        }

        buffers_[i].dmabuf_fd = -1;
        if (use_dmabuf_) {
            struct v4l2_exportbuffer expbuf{};
            expbuf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            expbuf.index = i;
            expbuf.flags = O_RDONLY | O_CLOEXEC;

            if (ioctl(v4l2_fd_, VIDIOC_EXPBUF, &expbuf) == 0) {
                buffers_[i].dmabuf_fd = expbuf.fd;
            } else {
                use_dmabuf_ = false;
            }
        }
    }

    if (!use_dmabuf_) {
        sw_upload_ = true;
        std::lock_guard<std::mutex> lock(frame_mutex_);
        rgb_buffer_.resize(static_cast<size_t>(capture_width_) * capture_height_ * 3);
        frame_dirty_ = false;
    }

    return true;
}

bool CameraModule::start_streaming() {
    for (unsigned int i = 0; i < buffers_.size(); ++i) {
        struct v4l2_buffer buf{};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;

        if (ioctl(v4l2_fd_, VIDIOC_QBUF, &buf) < 0) {
            std::cerr << "[Camera] VIDIOC_QBUF failed: " << strerror(errno) << "\n";
            return false;
        }
    }

    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(v4l2_fd_, VIDIOC_STREAMON, &type) < 0) {
        std::cerr << "[Camera] VIDIOC_STREAMON failed: " << strerror(errno) << "\n";
        return false;
    }

    streaming_ = true;
    return true;
}

void CameraModule::stop_streaming() {
    if (streaming_ && v4l2_fd_ >= 0) {
        enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ioctl(v4l2_fd_, VIDIOC_STREAMOFF, &type);
        streaming_ = false;
    }
}

void CameraModule::cleanup_v4l2() {
    thread_running_ = false;
    if (capture_thread_.joinable()) {
        capture_thread_.join();
    }

    stop_streaming();

    for (auto& buf : buffers_) {
        if (buf.start && buf.start != MAP_FAILED) {
            munmap(buf.start, buf.length);
        }
        if (buf.dmabuf_fd >= 0) {
            ::close(buf.dmabuf_fd);
        }
    }
    buffers_.clear();

    if (v4l2_fd_ >= 0) {
        ::close(v4l2_fd_);
        v4l2_fd_ = -1;
    }

    if (current_egl_image_ != EGL_NO_IMAGE_KHR && eglDestroyImageKHR_) {
        eglDestroyImageKHR_(egl_display_, current_egl_image_);
        current_egl_image_ = EGL_NO_IMAGE_KHR;
    }
    if (texture_id_ != 0) {
        glDeleteTextures(1, &texture_id_);
        texture_id_ = 0;
    }
    if (sw_texture_id_ != 0) {
        glDeleteTextures(1, &sw_texture_id_);
        sw_texture_id_ = 0;
    }
    if (program_ != 0) {
        glDeleteProgram(program_);
        program_ = 0;
    }

    use_dmabuf_ = false;
    sw_upload_ = false;
    sw_tex_allocated_ = false;
    has_frame_ = false;
    alive_ = false;
    current_buf_index_ = -1;
    gl_initialized_ = false;
    device_path_.clear();
    device_name_.clear();
    capture_fourcc_ = 0;
    capture_width_ = 0;
    capture_height_ = 0;
    capture_bytesperline_ = 0;
    {
        std::lock_guard<std::mutex> lock(frame_mutex_);
        rgb_buffer_.clear();
        frame_dirty_ = false;
    }
}

void CameraModule::close() {
    cleanup_v4l2();
}

bool CameraModule::is_open() const {
    return v4l2_fd_ >= 0 && streaming_;
}

void CameraModule::capture_loop() {
    std::vector<uint8_t> decode_buf(static_cast<size_t>(capture_width_) * capture_height_ * 3);
    int consecutive_timeouts = 0;

    while (thread_running_) {
        struct pollfd pfd{};
        pfd.fd = v4l2_fd_;
        pfd.events = POLLIN;

        int ret = poll(&pfd, 1, 100);
        if (!thread_running_) break;

        if (ret < 0) {
            if (errno == EINTR) continue;
            std::cerr << "[Camera] poll() error: " << strerror(errno) << "\n";
            alive_ = false;
            break;
        }
        if (ret == 0) {
            if (access(device_path_.c_str(), F_OK) != 0) {
                std::cerr << "[Camera] Device node " << device_path_ << " vanished.\n";
                alive_ = false;
                break;
            }
            if (++consecutive_timeouts >= 25) {
                std::cerr << "[Camera] Device " << device_path_
                          << " is frozen (2.5s timeout). Triggering reset...\n";
                alive_ = false;
                break;
            }
            continue;
        }

        consecutive_timeouts = 0;
        if (pfd.revents & (POLLERR | POLLHUP)) {
            std::cerr << "[Camera] Device disconnected (" << device_path_ << ")\n";
            alive_ = false;
            break;
        }
        if (!(pfd.revents & POLLIN)) {
            continue;
        }

        struct v4l2_buffer buf{};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;

        if (ioctl(v4l2_fd_, VIDIOC_DQBUF, &buf) < 0) {
            if (errno == EAGAIN) continue;
            if (errno == EIO || errno == ENODEV) {
                std::cerr << "[Camera] I/O error on " << device_path_ << " — disconnected.\n";
                alive_ = false;
                break;
            }
            std::cerr << "[Camera] VIDIOC_DQBUF error: " << strerror(errno) << "\n";
            alive_ = false;
            break;
        }

        bool decoded_ok = false;
        const uint8_t* src = static_cast<const uint8_t*>(buffers_[buf.index].start);
        if (src && buf.index < buffers_.size()) {
            if (capture_fourcc_ == V4L2_PIX_FMT_MJPEG || capture_fourcc_ == V4L2_PIX_FMT_JPEG) {
                decoded_ok = decode_mjpeg_to_rgb(src, buf.bytesused, decode_buf.data(), capture_width_, capture_height_);
            } else if (capture_fourcc_ == V4L2_PIX_FMT_YUYV) {
                size_t needed = static_cast<size_t>(capture_width_) * capture_height_ * 2;
                if (buf.bytesused >= needed) {
                    convert_yuyv_to_rgb(src, decode_buf.data(), capture_width_, capture_height_);
                    decoded_ok = true;
                }
            } else if (capture_fourcc_ == V4L2_PIX_FMT_NV12) {
                int stride = (capture_bytesperline_ > 0) ? capture_bytesperline_ : capture_width_;
                size_t needed = static_cast<size_t>(stride) * capture_height_ * 3 / 2;
                if (buf.bytesused >= needed) {
                    convert_nv12_to_rgb(src, decode_buf.data(), capture_width_, capture_height_, stride);
                    decoded_ok = true;
                }
            }
        }

        struct v4l2_buffer qbuf{};
        qbuf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        qbuf.memory = V4L2_MEMORY_MMAP;
        qbuf.index = buf.index;
        ioctl(v4l2_fd_, VIDIOC_QBUF, &qbuf);

        if (decoded_ok) {
            std::lock_guard<std::mutex> lock(frame_mutex_);
            rgb_buffer_.swap(decode_buf);
            frame_dirty_ = true;
            has_frame_ = true;
        }
    }
}

bool CameraModule::capture_frame() {
    if (v4l2_fd_ < 0 || !streaming_) return false;

    if (sw_upload_) {
        return alive_.load();
    }

    // DMA-BUF non-blocking poll (0ms timeout so main 60Hz loop never stalls)
    struct pollfd pfd{};
    pfd.fd = v4l2_fd_;
    pfd.events = POLLIN;

    int ret = poll(&pfd, 1, 0);
    if (ret < 0) {
        if (errno == EINTR) return true;
        std::cerr << "[Camera] poll() error: " << strerror(errno) << "\n";
        return false;
    }

    auto now = std::chrono::steady_clock::now();
    if (ret == 0) {
        if (access(device_path_.c_str(), F_OK) != 0) {
            std::cerr << "[Camera] Device node " << device_path_ << " vanished.\n";
            return false;
        }
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_frame_tp_).count() >= 3000) {
            std::cerr << "[Camera] Device " << device_path_ << " timed out (>3s without frame). Triggering reset...\n";
            return false;
        }
        return true;
    }

    if (pfd.revents & (POLLERR | POLLHUP)) {
        std::cerr << "[Camera] Device disconnected (" << device_path_ << ")\n";
        return false;
    }
    if (!(pfd.revents & POLLIN)) {
        return true;
    }

    if (current_buf_index_ >= 0) {
        struct v4l2_buffer qbuf{};
        qbuf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        qbuf.memory = V4L2_MEMORY_MMAP;
        qbuf.index = static_cast<uint32_t>(current_buf_index_);
        ioctl(v4l2_fd_, VIDIOC_QBUF, &qbuf);
        current_buf_index_ = -1;
    }

    struct v4l2_buffer buf{};
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_MMAP;

    if (ioctl(v4l2_fd_, VIDIOC_DQBUF, &buf) < 0) {
        if (errno == EAGAIN) return true;
        if (errno == EIO || errno == ENODEV) {
            std::cerr << "[Camera] I/O error on " << device_path_ << " — camera likely disconnected.\n";
            return false;
        }
        std::cerr << "[Camera] VIDIOC_DQBUF error: " << strerror(errno) << "\n";
        return false;
    }

    current_buf_index_ = static_cast<int>(buf.index);
    last_frame_tp_ = now;
    has_frame_ = true;
    return true;
}

void CameraModule::init_gl(core::Renderer& renderer, EGLDisplay egl_display) {
    egl_display_ = egl_display;

    eglCreateImageKHR_ = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
    eglDestroyImageKHR_ = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
    glEGLImageTargetTexture2DOES_ = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));

    const char* vs = R"(
        attribute vec4 a_position;
        attribute vec2 a_texCoord;
        varying vec2 v_texCoord;
        uniform mat4 u_matrix;
        void main() {
            gl_Position = u_matrix * a_position;
            v_texCoord = a_texCoord;
        }
    )";

    if (use_dmabuf_ && eglCreateImageKHR_ && glEGLImageTargetTexture2DOES_) {
        const char* fs = R"(
            #extension GL_OES_EGL_image_external : require
            precision mediump float;
            varying vec2 v_texCoord;
            uniform samplerExternalOES s_texture;
            void main() {
                gl_FragColor = texture2D(s_texture, v_texCoord);
            }
        )";

        GLuint vs_id = renderer.compile_shader(GL_VERTEX_SHADER, vs);
        GLuint fs_id = renderer.compile_shader(GL_FRAGMENT_SHADER, fs);
        program_ = renderer.link_program(vs_id, fs_id);
        glDeleteShader(vs_id);
        glDeleteShader(fs_id);

        glGenTextures(1, &texture_id_);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, texture_id_);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    } else {
        const char* fs = R"(
            precision mediump float;
            varying vec2 v_texCoord;
            uniform sampler2D s_texture;
            void main() {
                gl_FragColor = texture2D(s_texture, v_texCoord);
            }
        )";

        GLuint vs_id = renderer.compile_shader(GL_VERTEX_SHADER, vs);
        GLuint fs_id = renderer.compile_shader(GL_FRAGMENT_SHADER, fs);
        program_ = renderer.link_program(vs_id, fs_id);
        glDeleteShader(vs_id);
        glDeleteShader(fs_id);

        glGenTextures(1, &sw_texture_id_);
        glBindTexture(GL_TEXTURE_2D, sw_texture_id_);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }

    pos_loc_ = glGetAttribLocation(program_, "a_position");
    tex_coord_loc_ = glGetAttribLocation(program_, "a_texCoord");
    sampler_loc_ = glGetUniformLocation(program_, "s_texture");
    matrix_loc_ = glGetUniformLocation(program_, "u_matrix");

    gl_initialized_ = true;
}

void CameraModule::render(core::Renderer& renderer, EGLDisplay egl_display,
                          float src_x, float src_y, float src_w, float src_h,
                          float x, float y, float w, float h) {
    if (!has_frame_.load()) return;

    if (!gl_initialized_) {
        init_gl(renderer, egl_display);
    }

    if (use_dmabuf_ && current_buf_index_ >= 0) {
        if (current_egl_image_ != EGL_NO_IMAGE_KHR && eglDestroyImageKHR_) {
            eglDestroyImageKHR_(egl_display_, current_egl_image_);
            current_egl_image_ = EGL_NO_IMAGE_KHR;
        }

        uint32_t drm_fourcc = DRM_FORMAT_NV12;
        if (capture_fourcc_ == V4L2_PIX_FMT_NV12) drm_fourcc = DRM_FORMAT_NV12;
        else if (capture_fourcc_ == V4L2_PIX_FMT_YUYV) drm_fourcc = DRM_FORMAT_YUYV;

        int default_pitch = capture_width_ * ((drm_fourcc == DRM_FORMAT_YUYV) ? 2 : 1);
        int pitch = (capture_bytesperline_ > 0) ? capture_bytesperline_ : default_pitch;

        if (drm_fourcc == DRM_FORMAT_NV12) {
            EGLint nv12_attribs[] = {
                EGL_WIDTH, capture_width_,
                EGL_HEIGHT, capture_height_,
                EGL_LINUX_DRM_FOURCC_EXT, static_cast<EGLint>(DRM_FORMAT_NV12),
                EGL_DMA_BUF_PLANE0_FD_EXT, buffers_[current_buf_index_].dmabuf_fd,
                EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
                EGL_DMA_BUF_PLANE0_PITCH_EXT, pitch,
                EGL_DMA_BUF_PLANE1_FD_EXT, buffers_[current_buf_index_].dmabuf_fd,
                EGL_DMA_BUF_PLANE1_OFFSET_EXT, pitch * capture_height_,
                EGL_DMA_BUF_PLANE1_PITCH_EXT, pitch,
                EGL_NONE
            };
            current_egl_image_ = eglCreateImageKHR_(
                egl_display_, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, nv12_attribs);
        } else {
            EGLint attribs[] = {
                EGL_WIDTH, capture_width_,
                EGL_HEIGHT, capture_height_,
                EGL_LINUX_DRM_FOURCC_EXT, static_cast<EGLint>(drm_fourcc),
                EGL_DMA_BUF_PLANE0_FD_EXT, buffers_[current_buf_index_].dmabuf_fd,
                EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
                EGL_DMA_BUF_PLANE0_PITCH_EXT, pitch,
                EGL_NONE
            };
            current_egl_image_ = eglCreateImageKHR_(
                egl_display_, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attribs);
        }

        if (current_egl_image_ != EGL_NO_IMAGE_KHR) {
            glBindTexture(GL_TEXTURE_EXTERNAL_OES, texture_id_);
            glEGLImageTargetTexture2DOES_(GL_TEXTURE_EXTERNAL_OES, current_egl_image_);
        } else {
            return;
        }
    } else if (sw_upload_) {
        std::lock_guard<std::mutex> lock(frame_mutex_);
        if (rgb_buffer_.empty()) return;
        if (frame_dirty_) {
            glBindTexture(GL_TEXTURE_2D, sw_texture_id_);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            if (!sw_tex_allocated_) {
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, capture_width_, capture_height_, 0,
                             GL_RGB, GL_UNSIGNED_BYTE, rgb_buffer_.data());
                sw_tex_allocated_ = true;
            } else {
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, capture_width_, capture_height_,
                                GL_RGB, GL_UNSIGNED_BYTE, rgb_buffer_.data());
            }
            frame_dirty_ = false;
        }
    } else {
        return;
    }

    glUseProgram(program_);
    glUniformMatrix4fv(matrix_loc_, 1, GL_FALSE, renderer.matrix());

    float vertices[] = {
        x,     y,     src_x,         src_y,
        x + w, y,     src_x + src_w, src_y,
        x,     y + h, src_x,         src_y + src_h,
        x + w, y + h, src_x + src_w, src_y + src_h,
    };

    glBindBuffer(GL_ARRAY_BUFFER, 0);

    glVertexAttribPointer(pos_loc_, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), &vertices[0]);
    glEnableVertexAttribArray(pos_loc_);

    glVertexAttribPointer(tex_coord_loc_, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), &vertices[2]);
    glEnableVertexAttribArray(tex_coord_loc_);

    glActiveTexture(GL_TEXTURE2);
    if (use_dmabuf_) {
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, texture_id_);
    } else {
        glBindTexture(GL_TEXTURE_2D, sw_texture_id_);
    }
    glUniform1i(sampler_loc_, 2);

    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    glDisableVertexAttribArray(pos_loc_);
    glDisableVertexAttribArray(tex_coord_loc_);

    glActiveTexture(GL_TEXTURE2);
    if (use_dmabuf_) {
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
    } else {
        glBindTexture(GL_TEXTURE_2D, 0);
    }

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, 0);

    glBindBuffer(GL_ARRAY_BUFFER, renderer.vbo());
}

} // namespace nuc_display::modules
