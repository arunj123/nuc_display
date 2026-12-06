#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#include "modules/config_module.hpp"

namespace nuc_display::core { class Renderer; }

namespace nuc_display::modules {

class CameraModule {
public:
    CameraModule();
    ~CameraModule();

    CameraModule(const CameraModule&) = delete;
    CameraModule& operator=(const CameraModule&) = delete;
    CameraModule(CameraModule&&) = delete;
    CameraModule& operator=(CameraModule&&) = delete;

    // Open camera (from config — handles auto-detect if device is empty)
    bool open(const CameraConfig& config);
    void close();
    bool is_open() const;

    // Non-blocking check/capture for the latest frame from V4L2. Returns false if camera disconnected.
    bool capture_frame();

    // Render latest frame as EGLImage / texture
    void render(core::Renderer& renderer, EGLDisplay egl_display,
                float src_x, float src_y, float src_w, float src_h,
                float x, float y, float w, float h);

    // Info
    std::string device_path() const { return device_path_; }
    std::string device_name() const { return device_name_; }

private:
    bool init_v4l2(const std::string& device, int w, int h, int fps, uint32_t fourcc);
    bool start_streaming();
    void stop_streaming();
    void cleanup_v4l2();
    void capture_loop();

    static std::string find_camera_device();
    static bool is_capture_device(const std::string& path);

    struct V4L2Buffer {
        void* start = nullptr;
        size_t length = 0;
        int dmabuf_fd = -1;
    };

    void init_gl(core::Renderer& renderer, EGLDisplay egl_display);

    // V4L2 state
    int v4l2_fd_ = -1;
    std::vector<V4L2Buffer> buffers_;
    bool streaming_ = false;
    bool use_dmabuf_ = false;
    uint32_t capture_fourcc_ = 0;
    int capture_width_ = 0;
    int capture_height_ = 0;
    int capture_bytesperline_ = 0;
    std::string device_path_;
    std::string device_name_;

    // Frame state (DMA-BUF non-blocking path)
    std::atomic<bool> has_frame_{false};
    int current_buf_index_ = -1;
    std::chrono::steady_clock::time_point last_frame_tp_ = std::chrono::steady_clock::now();

    // Background capture & decode thread (Software upload path)
    std::thread capture_thread_;
    std::atomic<bool> thread_running_{false};
    std::atomic<bool> alive_{false};
    std::mutex frame_mutex_;
    bool frame_dirty_ = false;
    std::vector<uint8_t> rgb_buffer_;

    // EGL/GL state (Render thread only)
    EGLDisplay egl_display_ = EGL_NO_DISPLAY;
    EGLImageKHR current_egl_image_ = EGL_NO_IMAGE_KHR;
    GLuint texture_id_ = 0;
    GLuint program_ = 0;
    GLint pos_loc_ = -1;
    GLint tex_coord_loc_ = -1;
    GLint sampler_loc_ = -1;
    GLint matrix_loc_ = -1;
    bool gl_initialized_ = false;

    // Software fallback texture
    bool sw_upload_ = false;
    GLuint sw_texture_id_ = 0;
    bool sw_tex_allocated_ = false;

    PFNEGLCREATEIMAGEKHRPROC eglCreateImageKHR_ = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC eglDestroyImageKHR_ = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC glEGLImageTargetTexture2DOES_ = nullptr;

    static constexpr int NUM_BUFFERS = 4;
};

} // namespace nuc_display::modules
