#pragma once

#include "modules/media_module.hpp"
#include <atomic>
#include <chrono>
#include <deque>
#include <expected>
#include <mutex>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/hwcontext_drm.h>
#ifndef PLATFORM_RPI
#include <va/va.h>
#include <va/va_drm.h>
#endif
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <alsa/asoundlib.h>
}

#include "modules/container_reader.hpp"
#include "core/renderer.hpp"

namespace nuc_display::modules {

struct PlaylistItemConfig;

class VideoDecoder : public MediaModule {
public:
    VideoDecoder();
    ~VideoDecoder() override;

    VideoDecoder(const VideoDecoder&) = delete;
    VideoDecoder& operator=(const VideoDecoder&) = delete;
    VideoDecoder(VideoDecoder&&) = delete;
    VideoDecoder& operator=(VideoDecoder&&) = delete;

    std::expected<void, MediaError> load(const std::string& filepath) override;
    std::expected<void, MediaError> process(double time_sec) override;

#ifndef PLATFORM_RPI
    // VA-API specific initialization (NUC only)
    std::expected<void, MediaError> init_vaapi(int drm_fd);
#else
    // V4L2 M2M initialization (Raspberry Pi only)
    std::expected<void, MediaError> init_v4l2(int drm_fd);
#endif

    // Render the current frame to OpenGL via EGLImage zero-copy (or SW fallback)
    bool render(core::Renderer& renderer, EGLDisplay egl_display,
                float src_x, float src_y, float src_w, float src_h,
                float x, float y, float w, float h, double time_sec);

    void rewind_stream();
    void load_playlist(const std::vector<std::string>& files);
    void load_playlist(const std::vector<PlaylistItemConfig>& playlist);
    void next_video();
    void prev_video();
    void jump_playlist(int delta);
    void unload();
    bool is_loaded() const;
    void skip_forward(double seconds = 10.0);
    void skip_backward(double seconds = 10.0);

    void set_audio_enabled(bool enabled);
    void init_audio(const std::string& device_name = "default");
    void set_paused(bool paused, double time_sec);
    bool is_paused() const { return is_paused_.load(); }

    size_t get_current_playlist_index() const { return playlist_index_.load(); }
    size_t get_playlist_size() const;
    double get_current_pos_sec() const;
    double get_duration_sec() const;

private:
    void cleanup_codec_locked();
    void cleanup_gl();
    bool configure_alsa_pcm_locked();
    bool advance_playlist_with_fallback(int direction);
    void drain_video_frames_locked(bool discard_only_pre_target);

    std::vector<std::string> playlist_;
    std::atomic<size_t> playlist_index_{0};

    ContainerReader container_;

    // Video State
    int video_stream_index_ = -1;
    AVCodecContext* codec_ctx_ = nullptr;
    AVCodec* codec_ = nullptr;
    AVBufferRef* hw_device_ctx_ = nullptr;
    double stream_fps_ = 30.0;
    std::atomic<bool> loaded_{false};
    std::atomic<bool> advance_requested_{false};

    // Buffering State
    std::deque<AVPacket*> packet_queue_;
    std::deque<AVFrame*> video_frame_queue_;
    std::deque<AVFrame*> audio_frame_queue_;
#ifdef PLATFORM_RPI
    static constexpr size_t max_packets_ = 30;
    static constexpr size_t max_video_frames_ = 3;
    static constexpr size_t max_audio_frames_ = 8;
    static constexpr double max_spillover_sec_ = 1.0;
#else
    static constexpr size_t max_packets_ = 100;
    static constexpr size_t max_video_frames_ = 4;
    static constexpr size_t max_audio_frames_ = 20;
    static constexpr double max_spillover_sec_ = 2.5;
#endif
    bool eof_reached_ = false;

    // Audio State
    bool audio_enabled_ = false;
    int audio_stream_index_ = -1;
    snd_pcm_t* pcm_handle_ = nullptr;
    AVCodecContext* audio_codec_ctx_ = nullptr;
    AVFrame* audio_frame_ = nullptr;
    SwrContext* swr_ctx_ = nullptr;
    std::vector<uint8_t> audio_spillover_;
    size_t spillover_offset_ = 0;
    std::vector<uint8_t> swr_out_buf_;
    bool audio_prebuffering_ = true;

    AVFrame* hw_frame_ = nullptr;
    AVFrame* drm_frame_ = nullptr;

    // Hardware EGL / GL State (Main/Render thread only)
    uint32_t current_texture_id_ = 0;
    EGLImageKHR current_egl_image_ = EGL_NO_IMAGE_KHR;
    EGLDisplay egl_display_ = EGL_NO_DISPLAY;
    PFNEGLCREATEIMAGEKHRPROC eglCreateImageKHR_ = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC eglDestroyImageKHR_ = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC glEGLImageTargetTexture2DOES_ = nullptr;

    GLuint external_program_ = 0;
    GLint external_pos_loc_ = -1;
    GLint external_tex_coord_loc_ = -1;
    GLint external_sampler_loc_ = -1;
    GLint external_matrix_loc_ = -1;

    // Software Fallback GL State (Main/Render thread only)
    SwsContext* sws_ctx_ = nullptr;
    std::vector<uint8_t> sw_rgb_buffer_;
    int sw_tex_w_ = 0;
    int sw_tex_h_ = 0;
    GLuint sw_texture_id_ = 0;
    GLuint sw_program_ = 0;
    GLint sw_pos_loc_ = -1;
    GLint sw_tex_coord_loc_ = -1;
    GLint sw_sampler_loc_ = -1;
    GLint sw_matrix_loc_ = -1;

    double last_frame_time_ = -1.0;
    double video_start_time_ = -1.0;
    AVRational stream_timebase_ = {1, 1};
    int frames_rendered_ = 0;

    uint32_t negotiated_rate_ = 48000;
    mutable std::mutex decode_mutex_;
    mutable std::mutex queue_mutex_;
    int get_buffer_retry_count_ = 0;
    int decoding_failure_count_ = 0;
    int packets_sent_without_frame_ = 0;

    // ALSA Resilience & Diagnostics
    int alsa_error_count_ = 0;
    int decoded_audio_log_counter_ = 0;
    int written_audio_log_counter_ = 0;
    std::chrono::steady_clock::time_point last_alsa_error_log_ = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point last_alsa_retry_ = std::chrono::steady_clock::now();
    std::string current_audio_device_;
    bool is_seeking_ = false;
    double current_pos_sec_ = 0.0;
    double seek_offset_sec_ = 0.0;
    double seek_target_sec_ = -1.0;   // >=0 while discarding pre-target frames after a seek
    mutable std::mutex skip_mutex_;
    double pending_skip_sec_ = 0.0;   // accumulated, debounced skip
    std::chrono::steady_clock::time_point pending_skip_time_{};
    void apply_pending_skip_locked(double delta);

    std::atomic<double> duration_sec_{0.0};
    std::atomic<bool> is_paused_{false};
    double pause_start_time_ = -1.0;
};

} // namespace nuc_display::modules
