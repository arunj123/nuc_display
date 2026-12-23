#include "modules/video_decoder.hpp"
#include "modules/config_module.hpp"

#include <algorithm>
#include <cstdlib>
#include <drm_fourcc.h>
#include <iostream>
#include <xf86drm.h>

#ifndef DRM_FORMAT_MOD_INVALID
#define DRM_FORMAT_MOD_INVALID ((1ULL << 56) - 1)
#endif

namespace nuc_display::modules {

VideoDecoder::VideoDecoder() {
    this->hw_frame_ = av_frame_alloc();
    this->audio_frame_ = av_frame_alloc();
}

VideoDecoder::~VideoDecoder() {
    {
        std::lock_guard<std::mutex> lock(this->decode_mutex_);
        this->cleanup_codec_locked();
        if (this->pcm_handle_) {
            snd_pcm_close(this->pcm_handle_);
            this->pcm_handle_ = nullptr;
        }
    }

    this->cleanup_gl();

    if (this->hw_frame_) {
        av_frame_free(&this->hw_frame_);
    }
    if (this->audio_frame_) {
        av_frame_free(&this->audio_frame_);
    }
    if (this->drm_frame_) {
        av_frame_free(&this->drm_frame_);
    }
    if (this->hw_device_ctx_) {
        av_buffer_unref(&this->hw_device_ctx_);
    }
}

#ifndef PLATFORM_RPI
std::expected<void, MediaError> VideoDecoder::init_vaapi(int drm_fd) {
    std::string render_dev = "/dev/dri/renderD128";
    if (drm_fd >= 0) {
        if (char* node = drmGetRenderDeviceNameFromFd(drm_fd)) {
            render_dev = node;
            std::free(node);
        }
    }
    std::cout << "Initializing FFmpeg VA-API Hardware Device Context (" << render_dev << ")\n";

    int err = av_hwdevice_ctx_create(&this->hw_device_ctx_, AV_HWDEVICE_TYPE_VAAPI, render_dev.c_str(), nullptr, 0);
    if (err < 0) {
        std::cerr << "Failed to create VA-API HW device context. Falling back to software.\n";
        return {};
    }

    std::cout << "VA-API HW device context initialized successfully.\n";
    return {};
}
#else
std::expected<void, MediaError> VideoDecoder::init_v4l2(int drm_fd) {
    (void)drm_fd;
    std::cout << "[VideoDecoder] Initializing V4L2 M2M Hardware Decode Context (Raspberry Pi)\n";

    int err = av_hwdevice_ctx_create(&this->hw_device_ctx_, AV_HWDEVICE_TYPE_DRM, "/dev/dri/card0", nullptr, 0);
    if (err < 0) {
        char errbuf[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(err, errbuf, sizeof(errbuf));
        std::cerr << "[VideoDecoder] Failed to create DRM HW device context: " << errbuf << "\n";
        std::cerr << "[VideoDecoder] V4L2 M2M decode will still work but zero-copy may not be available.\n";
    } else {
        std::cout << "[VideoDecoder] DRM HW device context initialized successfully.\n";
    }
    return {};
}
#endif

void VideoDecoder::rewind_stream() {
    std::lock_guard<std::mutex> decode_lock(this->decode_mutex_);
    this->container_.rewind();
    if (this->codec_ctx_) {
        avcodec_flush_buffers(this->codec_ctx_);
    }
    if (this->audio_codec_ctx_) {
        avcodec_flush_buffers(this->audio_codec_ctx_);
    }
    std::lock_guard<std::mutex> lock(this->queue_mutex_);
    this->last_frame_time_ = -1.0;
}

void VideoDecoder::cleanup_gl() {
    if (this->current_egl_image_ != EGL_NO_IMAGE_KHR && this->egl_display_ != EGL_NO_DISPLAY) {
        if (!this->eglDestroyImageKHR_) {
            this->eglDestroyImageKHR_ = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
        }
        if (this->eglDestroyImageKHR_) {
            this->eglDestroyImageKHR_(this->egl_display_, this->current_egl_image_);
        }
        this->current_egl_image_ = EGL_NO_IMAGE_KHR;
    }
    if (this->current_texture_id_ != 0) {
        glDeleteTextures(1, &this->current_texture_id_);
        this->current_texture_id_ = 0;
    }
    if (this->sw_texture_id_ != 0) {
        glDeleteTextures(1, &this->sw_texture_id_);
        this->sw_texture_id_ = 0;
    }
    if (this->external_program_ != 0) {
        glDeleteProgram(this->external_program_);
        this->external_program_ = 0;
    }
    if (this->sw_program_ != 0) {
        glDeleteProgram(this->sw_program_);
        this->sw_program_ = 0;
    }
    if (this->sws_ctx_) {
        sws_freeContext(this->sws_ctx_);
        this->sws_ctx_ = nullptr;
    }
    this->sw_rgb_buffer_.clear();
    this->sw_tex_w_ = 0;
    this->sw_tex_h_ = 0;
}

void VideoDecoder::cleanup_codec_locked() {
    if (this->hw_frame_) {
        av_frame_unref(this->hw_frame_);
    }
    if (this->drm_frame_) {
        av_frame_unref(this->drm_frame_);
    }

    {
        std::lock_guard<std::mutex> lock(this->queue_mutex_);

        while (!this->packet_queue_.empty()) {
            AVPacket* pkt = this->packet_queue_.front();
            av_packet_free(&pkt);
            this->packet_queue_.pop_front();
        }
        while (!this->video_frame_queue_.empty()) {
            AVFrame* frame = this->video_frame_queue_.front();
            av_frame_free(&frame);
            this->video_frame_queue_.pop_front();
        }
        while (!this->audio_frame_queue_.empty()) {
            AVFrame* frame = this->audio_frame_queue_.front();
            av_frame_free(&frame);
            this->audio_frame_queue_.pop_front();
        }

        this->last_frame_time_ = -1.0;
        this->video_start_time_ = -1.0;
        this->frames_rendered_ = 0;
        this->eof_reached_ = false;
        this->is_seeking_ = false;
        this->seek_target_sec_ = -1.0;
        this->current_pos_sec_ = 0.0;
        this->seek_offset_sec_ = 0.0;
    }
    {
        std::lock_guard<std::mutex> slock(this->skip_mutex_);
        this->pending_skip_sec_ = 0.0;
    }
    this->duration_sec_.store(0.0);

    if (this->codec_ctx_) {
        avcodec_free_context(&this->codec_ctx_);
        this->codec_ctx_ = nullptr;
    }
    if (this->audio_codec_ctx_) {
        avcodec_free_context(&this->audio_codec_ctx_);
        this->audio_codec_ctx_ = nullptr;
    }
    if (this->swr_ctx_) {
        swr_free(&this->swr_ctx_);
        this->swr_ctx_ = nullptr;
    }
    this->container_.close();

    this->codec_ = nullptr;
    this->video_stream_index_ = -1;
    this->audio_stream_index_ = -1;
    this->stream_fps_ = 30.0;
    this->loaded_ = false;
    this->advance_requested_ = false;
    this->get_buffer_retry_count_ = 0;
    this->decoding_failure_count_ = 0;
    this->packets_sent_without_frame_ = 0;
    this->audio_spillover_.clear();
    this->spillover_offset_ = 0;
    this->audio_prebuffering_ = true;
    this->alsa_error_count_ = 0;

    if (this->pcm_handle_) {
        snd_pcm_drop(this->pcm_handle_);
        snd_pcm_hw_free(this->pcm_handle_);
    }
}

bool VideoDecoder::configure_alsa_pcm_locked() {
    if (!this->pcm_handle_ || !this->audio_codec_ctx_) return false;

    if (this->swr_ctx_) {
        swr_free(&this->swr_ctx_);
        this->swr_ctx_ = nullptr;
    }

    int channels = 2;
    unsigned int rate = 48000;
    std::cout << "VideoDecoder: Initializing ALSA PCM for " << rate << "Hz, " << channels << " channels\n";

    snd_pcm_hw_params_t* params = nullptr;
    snd_pcm_hw_params_alloca(&params);
    snd_pcm_hw_params_any(this->pcm_handle_, params);
    snd_pcm_hw_params_set_access(this->pcm_handle_, params, SND_PCM_ACCESS_RW_INTERLEAVED);
    int dir = 0;
    snd_pcm_hw_params_set_format(this->pcm_handle_, params, SND_PCM_FORMAT_S16_LE);
    snd_pcm_hw_params_set_channels(this->pcm_handle_, params, channels);
    snd_pcm_hw_params_set_rate_near(this->pcm_handle_, params, &rate, &dir);

#ifdef PLATFORM_RPI
    snd_pcm_uframes_t buffer_size = rate / 2;
#else
    snd_pcm_uframes_t buffer_size = rate + (rate / 2);
#endif
    snd_pcm_hw_params_set_buffer_size_near(this->pcm_handle_, params, &buffer_size);
    snd_pcm_uframes_t period_size = rate / 10;
    snd_pcm_hw_params_set_period_size_near(this->pcm_handle_, params, &period_size, &dir);

    int hw_err = snd_pcm_hw_params(this->pcm_handle_, params);
    if (hw_err < 0) {
        std::cerr << "ALSA: FATAL: Failed to apply hardware parameters: " << snd_strerror(hw_err) << "\n";
        snd_pcm_close(this->pcm_handle_);
        this->pcm_handle_ = nullptr;
        return false;
    }

    snd_pcm_sw_params_t* sw_params = nullptr;
    snd_pcm_sw_params_alloca(&sw_params);
    snd_pcm_sw_params_current(this->pcm_handle_, sw_params);
    snd_pcm_sw_params_set_start_threshold(this->pcm_handle_, sw_params, 1);
    snd_pcm_sw_params_set_avail_min(this->pcm_handle_, sw_params, period_size);
    snd_pcm_sw_params(this->pcm_handle_, sw_params);

    AVChannelLayout out_layout{};
    av_channel_layout_default(&out_layout, 2);
    int swr_ret = swr_alloc_set_opts2(&this->swr_ctx_,
        &out_layout, AV_SAMPLE_FMT_S16, static_cast<int>(rate),
        &this->audio_codec_ctx_->ch_layout, this->audio_codec_ctx_->sample_fmt, this->audio_codec_ctx_->sample_rate,
        0, nullptr);
    av_channel_layout_uninit(&out_layout);

    if (swr_ret == 0 && this->swr_ctx_) {
        this->negotiated_rate_ = rate;
        if (swr_init(this->swr_ctx_) < 0) {
            swr_free(&this->swr_ctx_);
            this->swr_ctx_ = nullptr;
            return false;
        }
        std::cout << "VideoDecoder: SwrContext initialized for " << av_get_sample_fmt_name(this->audio_codec_ctx_->sample_fmt)
                  << " (" << this->audio_codec_ctx_->sample_rate << "Hz) -> S16 (" << this->negotiated_rate_ << "Hz)\n";
        return true;
    }
    return false;
}

bool VideoDecoder::advance_playlist_with_fallback(int direction) {
    std::vector<std::string> files_copy;
    size_t start_idx = 0;
    {
        std::lock_guard<std::mutex> lock(this->queue_mutex_);
        if (this->playlist_.empty()) return false;
        files_copy = this->playlist_;
        start_idx = this->playlist_index_.load();
        if (start_idx >= files_copy.size()) start_idx = 0;
    }

    size_t count = files_copy.size();
    for (size_t attempt = 0; attempt < count; ++attempt) {
        size_t idx = start_idx;
        if (direction > 0) {
            idx = (start_idx + 1 + attempt) % count;
        } else if (direction < 0) {
            idx = (start_idx + count - ((1 + attempt) % count)) % count;
        } else {
            idx = (start_idx + attempt) % count;
        }

        this->playlist_index_ = idx;
        if (this->load(files_copy[idx])) {
            return true;
        }
        std::cerr << "[VideoDecoder] Skipping unplayable playlist item: " << files_copy[idx] << "\n";
    }
    return false;
}

void VideoDecoder::load_playlist(const std::vector<std::string>& files) {
    if (files.empty()) return;
    {
        std::lock_guard<std::mutex> lock(this->queue_mutex_);
        this->playlist_ = files;
        this->playlist_index_ = 0;
    }
    this->advance_playlist_with_fallback(0);
}

void VideoDecoder::load_playlist(const std::vector<PlaylistItemConfig>& playlist) {
    if (playlist.empty()) return;
    std::vector<std::string> files;
    files.reserve(playlist.size());
    for (const auto& item : playlist) {
        files.push_back(item.path);
    }
    this->load_playlist(files);
}

void VideoDecoder::next_video() {
    this->advance_playlist_with_fallback(1);
}

void VideoDecoder::prev_video() {
    this->advance_playlist_with_fallback(-1);
}

void VideoDecoder::jump_playlist(int delta) {
    if (delta == 0) return;
    std::vector<std::string> files_copy;
    size_t start_idx = 0;
    {
        std::lock_guard<std::mutex> lock(this->queue_mutex_);
        if (this->playlist_.empty()) return;
        files_copy = this->playlist_;
        start_idx = this->playlist_index_.load();
        if (start_idx >= files_copy.size()) start_idx = 0;
    }

    const int count = static_cast<int>(files_copy.size());
    int target = (static_cast<int>(start_idx) + delta) % count;
    if (target < 0) target += count;

    const int step = (delta > 0) ? 1 : -1;
    for (int attempt = 0; attempt < count; ++attempt) {
        int idx = (target + attempt * step) % count;
        if (idx < 0) idx += count;
        this->playlist_index_ = static_cast<size_t>(idx);
        if (this->load(files_copy[static_cast<size_t>(idx)])) {
            return;
        }
        std::cerr << "[VideoDecoder] Skipping unplayable playlist item: " << files_copy[static_cast<size_t>(idx)] << "\n";
    }
}

size_t VideoDecoder::get_playlist_size() const {
    std::lock_guard<std::mutex> lock(this->queue_mutex_);
    return this->playlist_.size();
}

double VideoDecoder::get_current_pos_sec() const {
    std::lock_guard<std::mutex> lock(this->queue_mutex_);
    return this->current_pos_sec_;
}

double VideoDecoder::get_duration_sec() const {
    return this->duration_sec_.load();
}

void VideoDecoder::unload() {
    std::cout << "[VideoDecoder] Unloading all resources and clearing playlist.\n";
    {
        std::lock_guard<std::mutex> lock(this->queue_mutex_);
        this->playlist_.clear();
        this->playlist_index_ = 0;
    }
    {
        std::lock_guard<std::mutex> lock(this->decode_mutex_);
        this->cleanup_codec_locked();
    }
    this->cleanup_gl();
}

bool VideoDecoder::is_loaded() const {
    return this->loaded_.load();
}

void VideoDecoder::skip_forward(double seconds) {
    if (seconds <= 0) return;
    std::lock_guard<std::mutex> skip_lock(this->skip_mutex_);
    this->pending_skip_sec_ += seconds;
    this->pending_skip_time_ = std::chrono::steady_clock::now();
}

void VideoDecoder::skip_backward(double seconds) {
    if (seconds <= 0) return;
    std::lock_guard<std::mutex> skip_lock(this->skip_mutex_);
    this->pending_skip_sec_ -= seconds;
    this->pending_skip_time_ = std::chrono::steady_clock::now();
}

// Performs the actual seek. Caller must hold decode_mutex_.
void VideoDecoder::apply_pending_skip_locked(double delta) {
    if (delta == 0.0) return;
    if (!this->codec_ctx_ || !this->container_.format_ctx()) return;

    double target_sec = std::max(0.0, this->current_pos_sec_ + delta);
    int64_t raw_dur = this->container_.format_ctx()->duration;
    if (raw_dur > 0 && raw_dur != AV_NOPTS_VALUE) {
        double duration = raw_dur / static_cast<double>(AV_TIME_BASE);
        if (target_sec > duration) {
            target_sec = std::max(0.0, duration - 0.5);
        }
    }

    int64_t base_ts = this->container_.format_ctx()->start_time;
    if (base_ts == AV_NOPTS_VALUE) base_ts = 0;
    int64_t seek_target = base_ts + static_cast<int64_t>(target_sec * AV_TIME_BASE);

    std::cout << "[VideoDecoder] Skipping " << delta << "s (from " << this->current_pos_sec_ << "s to " << target_sec << "s)\n";
    {
        std::lock_guard<std::mutex> lock(this->queue_mutex_);
        while (!this->packet_queue_.empty()) { av_packet_free(&this->packet_queue_.front()); this->packet_queue_.pop_front(); }
        while (!this->video_frame_queue_.empty()) { av_frame_free(&this->video_frame_queue_.front()); this->video_frame_queue_.pop_front(); }
        while (!this->audio_frame_queue_.empty()) { av_frame_free(&this->audio_frame_queue_.front()); this->audio_frame_queue_.pop_front(); }

        this->eof_reached_ = false;
        this->video_start_time_ = -1.0;
        this->last_frame_time_ = -1.0;
        this->frames_rendered_ = 0;
        this->seek_offset_sec_ = target_sec;
        this->current_pos_sec_ = target_sec;
        this->seek_target_sec_ = target_sec;  // frames before this are decoded and discarded
        this->is_seeking_ = true;
    }

    this->packets_sent_without_frame_ = 0;
    this->decoding_failure_count_ = 0;
    this->audio_spillover_.clear();
    this->spillover_offset_ = 0;
    this->audio_prebuffering_ = true;

    av_seek_frame(this->container_.format_ctx(), -1, seek_target, AVSEEK_FLAG_BACKWARD);
    avcodec_flush_buffers(this->codec_ctx_);
    if (this->audio_codec_ctx_) {
        avcodec_flush_buffers(this->audio_codec_ctx_);
        if (this->pcm_handle_) {
            snd_pcm_drop(this->pcm_handle_);
            snd_pcm_prepare(this->pcm_handle_);
        }
    }
}

std::expected<void, MediaError> VideoDecoder::load(const std::string& filepath) {
    std::cout << "VideoDecoder: Loading " << filepath << std::endl;

    // Destroy active EGLImage before unreffing underlying DMA-BUF frames (safe on main thread)
    if (this->current_egl_image_ != EGL_NO_IMAGE_KHR && this->egl_display_ != EGL_NO_DISPLAY) {
        if (!this->eglDestroyImageKHR_) {
            this->eglDestroyImageKHR_ = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
        }
        if (this->eglDestroyImageKHR_) {
            this->eglDestroyImageKHR_(this->egl_display_, this->current_egl_image_);
        }
        this->current_egl_image_ = EGL_NO_IMAGE_KHR;
    }

    std::lock_guard<std::mutex> decode_lock(this->decode_mutex_);
    this->cleanup_codec_locked();

    auto open_res = this->container_.open(filepath);
    if (!open_res) return open_res;

    this->video_stream_index_ = this->container_.find_video_stream();
    if (this->video_stream_index_ < 0) {
        return std::unexpected(MediaError::UnsupportedFormat);
    }

    AVCodecParameters* codec_params = this->container_.get_codec_params(this->video_stream_index_);
    this->stream_timebase_ = this->container_.get_stream_timebase(this->video_stream_index_);

#ifdef PLATFORM_RPI
    if (codec_params->codec_id != AV_CODEC_ID_H264) {
        const char* codec_name = avcodec_get_name(codec_params->codec_id);
        std::cerr << "[VideoDecoder] ERROR: Unsupported codec '" << (codec_name ? codec_name : "unknown")
                  << "' — Raspberry Pi hardware only supports H.264. Skipping file: " << filepath << "\n";
        return std::unexpected(MediaError::UnsupportedFormat);
    }
    this->codec_ = const_cast<AVCodec*>(avcodec_find_decoder_by_name("h264_v4l2m2m"));
    if (!this->codec_) {
        std::cerr << "[VideoDecoder] h264_v4l2m2m decoder not found in FFmpeg. Trying generic h264.\n";
        this->codec_ = const_cast<AVCodec*>(avcodec_find_decoder(codec_params->codec_id));
    }
#else
    this->codec_ = const_cast<AVCodec*>(avcodec_find_decoder(codec_params->codec_id));
#endif

    if (!this->codec_) {
        return std::unexpected(MediaError::UnsupportedFormat);
    }

    this->codec_ctx_ = avcodec_alloc_context3(this->codec_);
    if (!this->codec_ctx_) {
        return std::unexpected(MediaError::InternalError);
    }
    avcodec_parameters_to_context(this->codec_ctx_, codec_params);

    if (this->hw_device_ctx_) {
        this->codec_ctx_->hw_device_ctx = av_buffer_ref(this->hw_device_ctx_);
#ifndef PLATFORM_RPI
        this->codec_ctx_->get_format = [](AVCodecContext* ctx, const enum AVPixelFormat* pix_fmts) -> enum AVPixelFormat {
            for (const enum AVPixelFormat* p = pix_fmts; *p != AV_PIX_FMT_NONE; p++) {
                if (*p == AV_PIX_FMT_VAAPI) {
                    return *p;
                }
            }
            std::cerr << "VideoDecoder: VAAPI pixel format not supported by decoder. Falling back to software.\n";
            av_buffer_unref(&ctx->hw_device_ctx);
            return pix_fmts[0];
        };
        this->codec_ctx_->extra_hw_frames = 32;
#else
        this->codec_ctx_->extra_hw_frames = 8;
#endif
    }

    if (avcodec_open2(this->codec_ctx_, this->codec_, nullptr) < 0) {
        avcodec_free_context(&this->codec_ctx_);
        this->codec_ctx_ = nullptr;
        return std::unexpected(MediaError::DecodeFailed);
    }

    AVRational stream_fr = this->container_.get_video_framerate(this->video_stream_index_);
    double fps = (stream_fr.num > 0 && stream_fr.den > 0) ? av_q2d(stream_fr) : 0.0;
    if (fps <= 0.0 && this->codec_ctx_->framerate.num > 0 && this->codec_ctx_->framerate.den > 0) {
        fps = av_q2d(this->codec_ctx_->framerate);
    }
    if (fps <= 0.0 || fps > 240.0) {
        fps = 30.0;
    }
    this->stream_fps_ = fps;

    // Setup audio decoder if enabled
    if (this->audio_enabled_) {
        this->audio_stream_index_ = this->container_.find_audio_stream();
        if (this->audio_stream_index_ >= 0) {
            AVCodecParameters* a_params = this->container_.get_codec_params(this->audio_stream_index_);
            std::cout << "VideoDecoder: Found audio stream at index " << this->audio_stream_index_
                      << " (Codec: " << a_params->codec_id << ")\n";
            const AVCodec* a_codec = avcodec_find_decoder(a_params->codec_id);
            if (a_codec) {
                this->audio_codec_ctx_ = avcodec_alloc_context3(a_codec);
                avcodec_parameters_to_context(this->audio_codec_ctx_, a_params);
                if (avcodec_open2(this->audio_codec_ctx_, a_codec, nullptr) == 0 && this->pcm_handle_) {
                    this->audio_spillover_.clear();
                    this->spillover_offset_ = 0;
                    this->configure_alsa_pcm_locked();
                } else {
                    avcodec_free_context(&this->audio_codec_ctx_);
                    this->audio_codec_ctx_ = nullptr;
                }
            }
        }
    }

    double dur_sec = 0.0;
    if (this->container_.format_ctx()) {
        int64_t raw_dur = this->container_.format_ctx()->duration;
        if (raw_dur > 0 && raw_dur != AV_NOPTS_VALUE) {
            dur_sec = raw_dur / static_cast<double>(AV_TIME_BASE);
        }
    }
    this->duration_sec_.store(dur_sec);

    this->loaded_ = true;
    std::cout << "VideoDecoder: Codec opened (" << this->stream_fps_ << " fps)." << std::endl;
    return {};
}

void VideoDecoder::set_audio_enabled(bool enabled) {
    this->audio_enabled_ = enabled;
}

void VideoDecoder::init_audio(const std::string& device_name) {
    this->current_audio_device_ = device_name;
    if (this->pcm_handle_) {
        snd_pcm_close(this->pcm_handle_);
        this->pcm_handle_ = nullptr;
    }

    std::cout << "Initializing ALSA VideoDecoder Audio Device (Non-blocking): " << device_name << "\n";
    int err = snd_pcm_open(&this->pcm_handle_, device_name.c_str(), SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK);
    if (err < 0) {
        std::cerr << "ALSA: Cannot open audio device " << device_name << ": " << snd_strerror(err) << "\n";
#ifdef PLATFORM_RPI
        std::vector<std::string> fallbacks = {"plughw:0,0", "plughw:1,0", "default"};
#else
        std::vector<std::string> fallbacks = {"plughw:0,3", "plughw:0,7", "plughw:0,8", "plughw:0,0", "default"};
#endif
        for (const auto& fb : fallbacks) {
            if (fb == device_name) continue;
            std::cout << "ALSA: Trying fallback device '" << fb << "'...\n";
            err = snd_pcm_open(&this->pcm_handle_, fb.c_str(), SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK);
            if (err >= 0) {
                std::cout << "ALSA: Successfully opened fallback device '" << fb << "'\n";
                return;
            }
            std::cerr << "ALSA: Fallback to '" << fb << "' failed: " << snd_strerror(err) << "\n";
        }
        this->pcm_handle_ = nullptr;
    }
}

void VideoDecoder::set_paused(bool paused, double time_sec) {
    if (this->is_paused_.load() == paused) return;

    std::lock_guard<std::mutex> decode_lock(this->decode_mutex_);
    if (paused) {
        std::cout << "[VideoDecoder] Pausing playback at " << time_sec << "s\n";
        this->is_paused_ = true;
        this->pause_start_time_ = time_sec;
        {
            std::lock_guard<std::mutex> slock(this->skip_mutex_);
            this->pending_skip_sec_ = 0.0;
        }

        if (this->pcm_handle_) {
            int err = snd_pcm_pause(this->pcm_handle_, 1);
            if (err < 0) {
                std::cout << "[VideoDecoder] ALSA pause not supported (" << snd_strerror(err)
                          << "). Dropping PCM buffer.\n";
                snd_pcm_drop(this->pcm_handle_);
            }
        }
    } else {
        std::cout << "[VideoDecoder] Resuming playback at " << time_sec << "s\n";
        {
            std::lock_guard<std::mutex> qlock(this->queue_mutex_);
            if (this->pause_start_time_ > 0 && this->video_start_time_ > 0) {
                double pause_duration = time_sec - this->pause_start_time_;
                this->video_start_time_ += pause_duration;
                std::cout << "[VideoDecoder] Shifted video_start_time by " << pause_duration << "s\n";
            }
        }
        this->is_paused_ = false;
        this->pause_start_time_ = -1.0;

        if (this->pcm_handle_) {
            int err = snd_pcm_pause(this->pcm_handle_, 0);
            if (err < 0) {
                snd_pcm_prepare(this->pcm_handle_);
                this->audio_prebuffering_ = true;
            }
        }
    }
}

void VideoDecoder::drain_video_frames_locked(bool discard_only_pre_target) {
    while (true) {
        bool space_available = false;
        {
            std::lock_guard<std::mutex> lock(this->queue_mutex_);
            space_available = (this->video_frame_queue_.size() < max_video_frames_);
        }
        if (!space_available) break;

        AVFrame* frame = av_frame_alloc();
        int receive_res = avcodec_receive_frame(this->codec_ctx_, frame);
        if (receive_res == 0) {
            this->packets_sent_without_frame_ = 0;
            this->get_buffer_retry_count_ = 0;
            this->decoding_failure_count_ = 0;
            if (this->seek_target_sec_ >= 0.0) {
                int64_t ts = frame->best_effort_timestamp;
                if (ts != AV_NOPTS_VALUE) {
                    double start = this->container_.format_ctx()->start_time;
                    start = (start == (double)AV_NOPTS_VALUE) ? 0.0 : start / AV_TIME_BASE;
                    double pts_sec = ts * av_q2d(this->stream_timebase_) - start;
                    if (pts_sec < this->seek_target_sec_ - 0.5 / this->stream_fps_) {
                        av_frame_free(&frame);  // pre-target frame: decode but don't show
                        continue;
                    }
                    std::lock_guard<std::mutex> lock(this->queue_mutex_);
                    this->seek_offset_sec_ = std::max(0.0, pts_sec);  // true position of first shown frame
                }
                this->seek_target_sec_ = -1.0;
            }
            std::lock_guard<std::mutex> lock(this->queue_mutex_);
            this->video_frame_queue_.push_back(frame);
            if (discard_only_pre_target) break;
        } else {
            av_frame_free(&frame);
            if (receive_res == AVERROR(EAGAIN) || receive_res == AVERROR_EOF) {
                break;
            }

            if (receive_res == AVERROR(ENOMEM) || receive_res == AVERROR(EINVAL)) {
                this->get_buffer_retry_count_++;
                this->decoding_failure_count_++;
                if (this->get_buffer_retry_count_ > 10) {
                    char err_buf[AV_ERROR_MAX_STRING_SIZE];
                    av_strerror(receive_res, err_buf, sizeof(err_buf));
                    std::cerr << "VideoDecoder: Persistent get_buffer failure (" << err_buf << "). Flushing codec and reclaiming surfaces.\n";
                    avcodec_flush_buffers(this->codec_ctx_);

                    std::lock_guard<std::mutex> lock(this->queue_mutex_);
                    while (!this->video_frame_queue_.empty()) {
                        AVFrame* f = this->video_frame_queue_.front();
                        av_frame_free(&f);
                        this->video_frame_queue_.pop_front();
                    }
                    while (!this->audio_frame_queue_.empty()) {
                        AVFrame* f = this->audio_frame_queue_.front();
                        av_frame_free(&f);
                        this->audio_frame_queue_.pop_front();
                    }
                    this->get_buffer_retry_count_ = 0;
                }
            } else {
                char err_buf[AV_ERROR_MAX_STRING_SIZE];
                av_strerror(receive_res, err_buf, sizeof(err_buf));
                std::cerr << "VideoDecoder: Decoding error: " << err_buf << "\n";
                this->decoding_failure_count_++;
            }

            if (this->decoding_failure_count_ > 50) {
                std::cerr << "VideoDecoder: Critical decoding failure threshold reached. Requesting skip.\n";
                this->advance_requested_ = true;
                return;
            }
            break;
        }
    }
}

std::expected<void, MediaError> VideoDecoder::process(double time_sec) {
    (void)time_sec;
    if (!this->loaded_.load() || this->is_paused_.load()) return {};

    std::lock_guard<std::mutex> decode_lock(this->decode_mutex_);
    if (!this->codec_ctx_ || this->is_paused_.load()) return {};

    // Debounce rapid skips into a single seek (150 ms after the last key)
    double skip_delta = 0.0;
    {
        std::lock_guard<std::mutex> slock(this->skip_mutex_);
        if (this->pending_skip_sec_ != 0.0 &&
            std::chrono::steady_clock::now() - this->pending_skip_time_ >= std::chrono::milliseconds(150)) {
            skip_delta = this->pending_skip_sec_;
            this->pending_skip_sec_ = 0.0;
        }
    }
    if (skip_delta != 0.0) {
        this->apply_pending_skip_locked(skip_delta);
    }

    // 1a. Fill Packet Queue from Container
    while (true) {
        {
            std::lock_guard<std::mutex> lock(this->queue_mutex_);
            if (this->packet_queue_.size() >= max_packets_ || this->eof_reached_) break;
        }

        auto packet_res = this->container_.read_packet();
        if (!packet_res) {
            std::lock_guard<std::mutex> lock(this->queue_mutex_);
            this->eof_reached_ = true;
            break;
        }
        AVPacket* packet = av_packet_clone(packet_res.value());
        {
            std::lock_guard<std::mutex> lock(this->queue_mutex_);
            this->packet_queue_.push_back(packet);
            this->is_seeking_ = false;
        }
    }

    // 1b. Drain decoded video frames from decoder
    this->drain_video_frames_locked(false);
    if (this->advance_requested_.load()) return {};

    // 1c. Send Packets to Decoder
    const bool has_active_audio = (this->audio_enabled_ && this->audio_stream_index_ >= 0 && this->audio_codec_ctx_ != nullptr);
    while (true) {
        AVPacket* packet = nullptr;
        {
            std::lock_guard<std::mutex> lock(this->queue_mutex_);
            if (this->packet_queue_.empty()) break;
            if (this->video_frame_queue_.size() >= max_video_frames_ &&
                (!has_active_audio || this->audio_frame_queue_.size() >= max_audio_frames_)) {
                break;
            }

            packet = this->packet_queue_.front();
            this->packet_queue_.pop_front();
        }

        bool packet_consumed = true;

        if (packet->stream_index == this->video_stream_index_) {
            int send_res = avcodec_send_packet(this->codec_ctx_, packet);
            if (send_res == 0) {
                this->packets_sent_without_frame_++;
                // Drain decoded frames right away while seeking so pre-target frames
                // don't trip packets_sent_without_frame_ > 50 or stall seek completion.
                if (this->seek_target_sec_ >= 0.0) {
                    this->drain_video_frames_locked(true);
                    if (this->advance_requested_.load()) {
                        av_packet_free(&packet);
                        return {};
                    }
                }
                if (this->packets_sent_without_frame_ > 50) {
                    std::cerr << "VideoDecoder: Sent 50 consecutive packets without receiving a frame. Requesting skip.\n";
                    av_packet_free(&packet);
                    this->advance_requested_ = true;
                    return {};
                }
            } else if (send_res == AVERROR(EAGAIN)) {
                std::lock_guard<std::mutex> lock(this->queue_mutex_);
                this->packet_queue_.push_front(packet);
                packet_consumed = false;
                break;
            }
        } else if (has_active_audio && packet->stream_index == this->audio_stream_index_) {
            if (avcodec_send_packet(this->audio_codec_ctx_, packet) == 0) {
                while (true) {
                    AVFrame* frame = av_frame_alloc();
                    if (avcodec_receive_frame(this->audio_codec_ctx_, frame) == 0) {
                        if (this->seek_target_sec_ >= 0.0 && frame->pts != AV_NOPTS_VALUE &&
                            this->audio_codec_ctx_->pkt_timebase.num > 0) {
                            double astart = this->container_.format_ctx()->start_time;
                            astart = (astart == (double)AV_NOPTS_VALUE) ? 0.0 : astart / AV_TIME_BASE;
                            double a_sec = frame->pts * av_q2d(this->audio_codec_ctx_->pkt_timebase) - astart;
                            if (a_sec + frame->nb_samples / (double)this->audio_codec_ctx_->sample_rate < this->seek_target_sec_) {
                                av_frame_free(&frame);
                                continue;
                            }
                        }
                        if (++this->decoded_audio_log_counter_ % 300 == 0) {
                            size_t avail = this->audio_spillover_.size() - this->spillover_offset_;
                            std::cout << "VideoDecoder: Decoded 300 audio frames. Current spillover: "
                                      << avail << " bytes\n";
                        }
                        std::lock_guard<std::mutex> lock(this->queue_mutex_);
                        this->audio_frame_queue_.push_back(frame);
                        if (this->audio_frame_queue_.size() >= max_audio_frames_) break;
                    } else {
                        av_frame_free(&frame);
                        break;
                    }
                }
            }
        }

        if (packet_consumed) {
            av_packet_free(&packet);
        }
    }

    // 1d. Convert Audio Frames to PCM and push to ALSA spillover
    while (true) {
        AVFrame* frame = nullptr;
        {
            std::lock_guard<std::mutex> lock(this->queue_mutex_);
            if (this->audio_frame_queue_.empty()) break;
            frame = this->audio_frame_queue_.front();
            this->audio_frame_queue_.pop_front();
        }

        if (this->pcm_handle_ && this->swr_ctx_) {
            int64_t delay = swr_get_delay(this->swr_ctx_, this->audio_codec_ctx_->sample_rate);
            int out_samples = av_rescale_rnd(delay + frame->nb_samples, this->negotiated_rate_,
                                             this->audio_codec_ctx_->sample_rate, AV_ROUND_UP);
            size_t needed_bytes = static_cast<size_t>(std::max(0, out_samples)) * 4;
            if (this->swr_out_buf_.size() < needed_bytes) {
                this->swr_out_buf_.resize(needed_bytes);
            }
            uint8_t* out_data[1] = { this->swr_out_buf_.data() };
            int converted = swr_convert(this->swr_ctx_, out_data, out_samples,
                                        const_cast<const uint8_t**>(frame->data), frame->nb_samples);

            if (converted > 0) {
                this->audio_spillover_.insert(this->audio_spillover_.end(),
                                              this->swr_out_buf_.data(),
                                              this->swr_out_buf_.data() + (converted * 4));
            } else if (converted < 0) {
                char err_buf[AV_ERROR_MAX_STRING_SIZE];
                av_strerror(converted, err_buf, sizeof(err_buf));
                std::cerr << "VideoDecoder: swr_convert error: " << err_buf << "\n";
            }
        }
        av_frame_free(&frame);
    }

    // 1e. Persistent ALSA recovery
    if (this->audio_enabled_ && this->audio_stream_index_ >= 0 && !this->pcm_handle_ && !this->current_audio_device_.empty()) {
        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::seconds>(now - this->last_alsa_retry_).count() >= 5) {
            std::cout << "ALSA: Retrying to open device '" << this->current_audio_device_ << "'\n";
            this->init_audio(this->current_audio_device_);
            if (this->pcm_handle_ && this->audio_codec_ctx_) {
                this->configure_alsa_pcm_locked();
            }
            this->last_alsa_retry_ = now;
        }
    }

    // 1f. Write spillover to ALSA hardware
    while (this->pcm_handle_) {
        constexpr size_t frame_size = 4; // S16 Stereo
        size_t available = this->audio_spillover_.size() - this->spillover_offset_;
        if (available == 0) {
            this->audio_spillover_.clear();
            this->spillover_offset_ = 0;
            break;
        }

        const size_t max_spillover_bytes = static_cast<size_t>(48000 * max_spillover_sec_ * frame_size);
        if (available > max_spillover_bytes) {
            this->spillover_offset_ = this->audio_spillover_.size() - max_spillover_bytes;
            available = max_spillover_bytes;
        }

        if (available < frame_size) break;

        constexpr size_t prebuffer_threshold = static_cast<size_t>(48000 * 0.2 * frame_size);
        if (this->audio_prebuffering_) {
            if (available < prebuffer_threshold) {
                break;
            }
            this->audio_prebuffering_ = false;
            std::cout << "ALSA: Pre-buffering complete (" << available << " bytes ready)\n";
        }

        size_t bytes_to_grab = std::min(available, static_cast<size_t>(4800 * 2) * frame_size);
        snd_pcm_sframes_t frames_to_write = static_cast<snd_pcm_sframes_t>(bytes_to_grab / frame_size);
        snd_pcm_sframes_t written = snd_pcm_writei(this->pcm_handle_,
                                                   this->audio_spillover_.data() + this->spillover_offset_,
                                                   frames_to_write);

        if (written > 0) {
            this->alsa_error_count_ = 0;
            this->written_audio_log_counter_ += static_cast<int>(written);
            if (this->written_audio_log_counter_ > 48000 * 5) {
                std::cout << "VideoDecoder: ALSA Playback Check: Written " << written
                          << " frames. Total in current run: " << this->written_audio_log_counter_ << "\n";
                this->written_audio_log_counter_ = 0;
            }
            this->spillover_offset_ += static_cast<size_t>(written) * frame_size;
            if (this->spillover_offset_ >= this->audio_spillover_.size()) {
                this->audio_spillover_.clear();
                this->spillover_offset_ = 0;
            } else if (this->spillover_offset_ >= 48000) {
                this->audio_spillover_.erase(this->audio_spillover_.begin(),
                                             this->audio_spillover_.begin() + this->spillover_offset_);
                this->spillover_offset_ = 0;
            }
            if (written < frames_to_write) break;
        } else if (written == -EAGAIN) {
            break;
        } else if (written == -EPIPE) {
            std::cerr << "ALSA: Underrun (EPIPE). Preparing and entering pre-buffering state...\n";
            snd_pcm_prepare(this->pcm_handle_);
            this->audio_prebuffering_ = true;
            break;
        } else if (written == -ESTRPIPE) {
            std::cerr << "ALSA: Suspended (ESTRPIPE). Resuming...\n";
            while ((written = snd_pcm_resume(this->pcm_handle_)) == -EAGAIN) sleep(1);
            if (written < 0) {
                snd_pcm_prepare(this->pcm_handle_);
                this->audio_prebuffering_ = true;
            }
            break;
        } else if (written < 0) {
            auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration_cast<std::chrono::seconds>(now - this->last_alsa_error_log_).count() >= 5) {
                std::cerr << "ALSA: Write error: " << snd_strerror(static_cast<int>(written))
                          << " (" << written << "). Recovering (Count: " << this->alsa_error_count_ << ")...\n";
                this->last_alsa_error_log_ = now;
            }

            int res = snd_pcm_recover(this->pcm_handle_, static_cast<int>(written), 0);
            if (res < 0) {
                if (++this->alsa_error_count_ > 10) {
                    std::cerr << "ALSA: Persistent failure. Forcing device close/reopen.\n";
                    snd_pcm_close(this->pcm_handle_);
                    this->pcm_handle_ = nullptr;
                    this->alsa_error_count_ = 0;
                }
            }
            break;
        }
    }

    return {};
}

bool VideoDecoder::render(core::Renderer& renderer, EGLDisplay egl_display,
                          float src_x, float src_y, float src_w, float src_h,
                          float x, float y, float w, float h, double time_sec) {
    if (!this->loaded_.load()) return false;
    if (this->advance_requested_.exchange(false)) return false;

    // 1. Initialize EGL Extension Pointers and Shaders (Once on render thread)
    if (this->external_program_ == 0) {
        this->egl_display_ = egl_display;
        this->eglCreateImageKHR_ = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
        this->eglDestroyImageKHR_ = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
        this->glEGLImageTargetTexture2DOES_ = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));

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
        const char* fs_oes = R"(
            #extension GL_OES_EGL_image_external : require
            precision mediump float;
            varying vec2 v_texCoord;
            uniform samplerExternalOES s_texture;
            void main() {
                gl_FragColor = texture2D(s_texture, v_texCoord);
            }
        )";
        const char* fs_sw = R"(
            precision mediump float;
            varying vec2 v_texCoord;
            uniform sampler2D s_texture;
            void main() {
                gl_FragColor = texture2D(s_texture, v_texCoord);
            }
        )";

        GLuint vs_id = renderer.compile_shader(GL_VERTEX_SHADER, vs);
        GLuint fs_id = renderer.compile_shader(GL_FRAGMENT_SHADER, fs_oes);
        this->external_program_ = renderer.link_program(vs_id, fs_id);
        glDeleteShader(vs_id);
        glDeleteShader(fs_id);

        this->external_pos_loc_ = glGetAttribLocation(this->external_program_, "a_position");
        this->external_tex_coord_loc_ = glGetAttribLocation(this->external_program_, "a_texCoord");
        this->external_sampler_loc_ = glGetUniformLocation(this->external_program_, "s_texture");
        this->external_matrix_loc_ = glGetUniformLocation(this->external_program_, "u_matrix");

        GLuint sw_vs_id = renderer.compile_shader(GL_VERTEX_SHADER, vs);
        GLuint sw_fs_id = renderer.compile_shader(GL_FRAGMENT_SHADER, fs_sw);
        this->sw_program_ = renderer.link_program(sw_vs_id, sw_fs_id);
        glDeleteShader(sw_vs_id);
        glDeleteShader(sw_fs_id);

        this->sw_pos_loc_ = glGetAttribLocation(this->sw_program_, "a_position");
        this->sw_tex_coord_loc_ = glGetAttribLocation(this->sw_program_, "a_texCoord");
        this->sw_sampler_loc_ = glGetUniformLocation(this->sw_program_, "s_texture");
        this->sw_matrix_loc_ = glGetUniformLocation(this->sw_program_, "u_matrix");

        glGenTextures(1, &this->current_texture_id_);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, this->current_texture_id_);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

        glGenTextures(1, &this->sw_texture_id_);
        glBindTexture(GL_TEXTURE_2D, this->sw_texture_id_);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }

    // 2. Determine if it's time to show a new frame
    AVFrame* frame_to_render = nullptr;
    {
        std::lock_guard<std::mutex> lock(this->queue_mutex_);
        if (!this->loaded_.load() || this->is_paused_.load()) return true;
        if (this->video_frame_queue_.empty()) {
            if (!this->is_seeking_ && this->eof_reached_ && this->packet_queue_.empty()) return false;
            return true;
        }

        AVFrame* first = this->video_frame_queue_.front();
        double frame_pts = this->frames_rendered_ * (1.0 / this->stream_fps_);

        if (this->video_start_time_ < 0) {
            this->video_start_time_ = time_sec - frame_pts;
        }
        if (this->last_frame_time_ < 0) {
            this->last_frame_time_ = time_sec;
        }

        if (time_sec >= this->video_start_time_ + frame_pts) {
            frame_to_render = first;
            this->video_frame_queue_.pop_front();
            this->last_frame_time_ = time_sec;
            this->frames_rendered_++;
            this->current_pos_sec_ = this->seek_offset_sec_ + frame_pts;
        }
    }

    // 3. Map newly arrived frame (Hardware DMA-BUF zero-copy OR Software RGB fallback)
    if (frame_to_render) {
        av_frame_unref(this->hw_frame_);
        av_frame_move_ref(this->hw_frame_, frame_to_render);
        av_frame_free(&frame_to_render);

        if (!this->drm_frame_) this->drm_frame_ = av_frame_alloc();
        av_frame_unref(this->drm_frame_);
        this->drm_frame_->format = AV_PIX_FMT_DRM_PRIME;

        bool is_hw_surface = (this->hw_frame_->format == AV_PIX_FMT_VAAPI ||
                              this->hw_frame_->format == AV_PIX_FMT_DRM_PRIME);

        if (is_hw_surface) {
            // Clear SW path state so we don't accidentally draw stale SW frame
            this->sw_tex_w_ = 0;
            this->sw_tex_h_ = 0;

            int map_result = -1;
            AVDRMFrameDescriptor* desc = nullptr;

            if (this->hw_frame_->format == AV_PIX_FMT_DRM_PRIME) {
                desc = reinterpret_cast<AVDRMFrameDescriptor*>(this->hw_frame_->data[0]);
                map_result = (desc != nullptr) ? 0 : -1;
            } else {
                map_result = av_hwframe_map(this->drm_frame_, this->hw_frame_, AV_HWFRAME_MAP_READ);
                if (map_result == 0) {
                    desc = reinterpret_cast<AVDRMFrameDescriptor*>(this->drm_frame_->data[0]);
                }
            }

            if (map_result == 0 && desc && desc->nb_layers > 0 &&
                this->eglCreateImageKHR_ && this->glEGLImageTargetTexture2DOES_) {

                if (this->current_egl_image_ != EGL_NO_IMAGE_KHR && this->eglDestroyImageKHR_) {
                    this->eglDestroyImageKHR_(this->egl_display_, this->current_egl_image_);
                    this->current_egl_image_ = EGL_NO_IMAGE_KHR;
                }

                uint32_t fourcc = desc->layers[0].format;
                uint32_t import_format = fourcc;
                if (desc->nb_layers > 1 || (desc->nb_layers == 1 && desc->layers[0].nb_planes > 1)) {
                    if (import_format == 0x20203852 || import_format == 0) {
                        import_format = DRM_FORMAT_NV12;
                    }
                }

                static constexpr EGLint plane_fd_keys[4] = {
                    EGL_DMA_BUF_PLANE0_FD_EXT,
                    EGL_DMA_BUF_PLANE1_FD_EXT,
                    EGL_DMA_BUF_PLANE2_FD_EXT,
                    EGL_DMA_BUF_PLANE3_FD_EXT
                };
                static constexpr EGLint plane_offset_keys[4] = {
                    EGL_DMA_BUF_PLANE0_OFFSET_EXT,
                    EGL_DMA_BUF_PLANE1_OFFSET_EXT,
                    EGL_DMA_BUF_PLANE2_OFFSET_EXT,
                    EGL_DMA_BUF_PLANE3_OFFSET_EXT
                };
                static constexpr EGLint plane_pitch_keys[4] = {
                    EGL_DMA_BUF_PLANE0_PITCH_EXT,
                    EGL_DMA_BUF_PLANE1_PITCH_EXT,
                    EGL_DMA_BUF_PLANE2_PITCH_EXT,
                    EGL_DMA_BUF_PLANE3_PITCH_EXT
                };
                static constexpr EGLint plane_mod_lo_keys[4] = {
                    EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
                    EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
                    EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT,
                    EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT
                };
                static constexpr EGLint plane_mod_hi_keys[4] = {
                    EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT,
                    EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT,
                    EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT,
                    EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT
                };

                auto build_attribs = [&](EGLint* attribs, bool with_modifiers) {
                    int ai = 0;
                    int frame_w = this->hw_frame_->width > 0 ? this->hw_frame_->width : (this->codec_ctx_ ? this->codec_ctx_->width : 0);
                    int frame_h = this->hw_frame_->height > 0 ? this->hw_frame_->height : (this->codec_ctx_ ? this->codec_ctx_->height : 0);
                    attribs[ai++] = EGL_WIDTH;  attribs[ai++] = frame_w;
                    attribs[ai++] = EGL_HEIGHT; attribs[ai++] = frame_h;
                    attribs[ai++] = EGL_LINUX_DRM_FOURCC_EXT; attribs[ai++] = static_cast<EGLint>(import_format);

                    int plane_idx = 0;
                    if (desc->nb_layers >= 2) {
                        for (int l = 0; l < desc->nb_layers && plane_idx < 4; ++l) {
                            for (int p = 0; p < desc->layers[l].nb_planes && plane_idx < 4; ++p) {
                                int obj_idx = desc->layers[l].planes[p].object_index;
                                attribs[ai++] = plane_fd_keys[plane_idx];     attribs[ai++] = desc->objects[obj_idx].fd;
                                attribs[ai++] = plane_offset_keys[plane_idx]; attribs[ai++] = static_cast<EGLint>(desc->layers[l].planes[p].offset);
                                attribs[ai++] = plane_pitch_keys[plane_idx];  attribs[ai++] = static_cast<EGLint>(desc->layers[l].planes[p].pitch);
                                uint64_t mod = desc->objects[obj_idx].format_modifier;
                                if (with_modifiers && mod != DRM_FORMAT_MOD_INVALID) {
                                    attribs[ai++] = plane_mod_lo_keys[plane_idx]; attribs[ai++] = static_cast<EGLint>(mod & 0xFFFFFFFFULL);
                                    attribs[ai++] = plane_mod_hi_keys[plane_idx]; attribs[ai++] = static_cast<EGLint>(mod >> 32);
                                }
                                ++plane_idx;
                            }
                        }
                    } else {
                        for (int p = 0; p < desc->layers[0].nb_planes && plane_idx < 4; ++p) {
                            int obj_idx = desc->layers[0].planes[p].object_index;
                            attribs[ai++] = plane_fd_keys[plane_idx];     attribs[ai++] = desc->objects[obj_idx].fd;
                            attribs[ai++] = plane_offset_keys[plane_idx]; attribs[ai++] = static_cast<EGLint>(desc->layers[0].planes[p].offset);
                            attribs[ai++] = plane_pitch_keys[plane_idx];  attribs[ai++] = static_cast<EGLint>(desc->layers[0].planes[p].pitch);
                            uint64_t mod = desc->objects[obj_idx].format_modifier;
                            if (with_modifiers && mod != DRM_FORMAT_MOD_INVALID) {
                                attribs[ai++] = plane_mod_lo_keys[plane_idx]; attribs[ai++] = static_cast<EGLint>(mod & 0xFFFFFFFFULL);
                                attribs[ai++] = plane_mod_hi_keys[plane_idx]; attribs[ai++] = static_cast<EGLint>(mod >> 32);
                            }
                            ++plane_idx;
                        }
                    }
                    attribs[ai++] = EGL_NONE;
                };

                EGLint attribs[64];
                build_attribs(attribs, true);
                this->current_egl_image_ = this->eglCreateImageKHR_(
                    this->egl_display_, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attribs);

                if (this->current_egl_image_ == EGL_NO_IMAGE_KHR) {
                    build_attribs(attribs, false);
                    this->current_egl_image_ = this->eglCreateImageKHR_(
                        this->egl_display_, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attribs);
                }

                if (this->current_egl_image_ != EGL_NO_IMAGE_KHR) {
                    glBindTexture(GL_TEXTURE_EXTERNAL_OES, this->current_texture_id_);
                    this->glEGLImageTargetTexture2DOES_(GL_TEXTURE_EXTERNAL_OES, this->current_egl_image_);
                } else {
                    std::cerr << "VideoDecoder: Failed to create EGLImageKHR from DMA-BUF.\n";
                }
            } else {
                std::cerr << "VideoDecoder: Failed to map HW frame to DRM PRIME or missing EGL extensions.\n";
            }
        } else if (this->hw_frame_->data[0] != nullptr &&
                   this->hw_frame_->width > 0 && this->hw_frame_->height > 0) {
            // Software Fallback Path: convert decoded YUV frame to RGB24 and upload to 2D texture
            if (this->current_egl_image_ != EGL_NO_IMAGE_KHR && this->eglDestroyImageKHR_) {
                this->eglDestroyImageKHR_(this->egl_display_, this->current_egl_image_);
                this->current_egl_image_ = EGL_NO_IMAGE_KHR;
            }

            int fw = this->hw_frame_->width;
            int fh = this->hw_frame_->height;
            this->sws_ctx_ = sws_getCachedContext(
                this->sws_ctx_,
                fw, fh, static_cast<AVPixelFormat>(this->hw_frame_->format),
                fw, fh, AV_PIX_FMT_RGB24,
                SWS_BILINEAR, nullptr, nullptr, nullptr);

            if (this->sws_ctx_) {
                size_t needed = static_cast<size_t>(fw) * fh * 3;
                if (this->sw_rgb_buffer_.size() != needed) {
                    this->sw_rgb_buffer_.resize(needed);
                }
                uint8_t* dst_data[1] = { this->sw_rgb_buffer_.data() };
                int dst_linesize[1] = { fw * 3 };
                sws_scale(this->sws_ctx_, this->hw_frame_->data, this->hw_frame_->linesize,
                          0, fh, dst_data, dst_linesize);

                glBindTexture(GL_TEXTURE_2D, this->sw_texture_id_);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                if (this->sw_tex_w_ != fw || this->sw_tex_h_ != fh) {
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, fw, fh, 0,
                                 GL_RGB, GL_UNSIGNED_BYTE, this->sw_rgb_buffer_.data());
                    this->sw_tex_w_ = fw;
                    this->sw_tex_h_ = fh;
                } else {
                    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, fw, fh,
                                    GL_RGB, GL_UNSIGNED_BYTE, this->sw_rgb_buffer_.data());
                }
            }
        }
    }

    // 4. Draw the Active Texture (Hardware OES or Software RGB)
    float vertices[] = {
        x,     y,     src_x,         src_y,
        x + w, y,     src_x + src_w, src_y,
        x,     y + h, src_x,         src_y + src_h,
        x + w, y + h, src_x + src_w, src_y + src_h,
    };

    if (this->current_texture_id_ > 0 && this->current_egl_image_ != EGL_NO_IMAGE_KHR) {
        glUseProgram(this->external_program_);
        glUniformMatrix4fv(this->external_matrix_loc_, 1, GL_FALSE, renderer.matrix());

        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glVertexAttribPointer(this->external_pos_loc_, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), &vertices[0]);
        glEnableVertexAttribArray(this->external_pos_loc_);
        glVertexAttribPointer(this->external_tex_coord_loc_, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), &vertices[2]);
        glEnableVertexAttribArray(this->external_tex_coord_loc_);

        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, this->current_texture_id_);
        glUniform1i(this->external_sampler_loc_, 1);

        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

        glDisableVertexAttribArray(this->external_pos_loc_);
        glDisableVertexAttribArray(this->external_tex_coord_loc_);

        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, 0);
        glBindBuffer(GL_ARRAY_BUFFER, renderer.vbo());
    } else if (this->sw_texture_id_ > 0 && this->sw_tex_w_ > 0 && this->sw_tex_h_ > 0) {
        glUseProgram(this->sw_program_);
        glUniformMatrix4fv(this->sw_matrix_loc_, 1, GL_FALSE, renderer.matrix());

        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glVertexAttribPointer(this->sw_pos_loc_, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), &vertices[0]);
        glEnableVertexAttribArray(this->sw_pos_loc_);
        glVertexAttribPointer(this->sw_tex_coord_loc_, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), &vertices[2]);
        glEnableVertexAttribArray(this->sw_tex_coord_loc_);

        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, this->sw_texture_id_);
        glUniform1i(this->sw_sampler_loc_, 1);

        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

        glDisableVertexAttribArray(this->sw_pos_loc_);
        glDisableVertexAttribArray(this->sw_tex_coord_loc_);

        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, 0);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, 0);
        glBindBuffer(GL_ARRAY_BUFFER, renderer.vbo());
    }

    return true;
}

} // namespace nuc_display::modules
