#pragma once

#include <expected>
#include <memory>
#include <string>
#include <vector>
#include "modules/media_module.hpp"

extern "C" {
#include <libavformat/avformat.h>
}

namespace nuc_display::modules {

class ContainerReader {
public:
    ContainerReader();
    ~ContainerReader();

    ContainerReader(const ContainerReader&) = delete;
    ContainerReader& operator=(const ContainerReader&) = delete;
    ContainerReader(ContainerReader&&) = delete;
    ContainerReader& operator=(ContainerReader&&) = delete;

    std::expected<void, MediaError> open(const std::string& filepath);
    void close();

    int find_video_stream() const;
    int find_audio_stream() const;
    AVCodecParameters* get_codec_params(int stream_index) const;
    AVRational get_stream_timebase(int stream_index) const;
    AVRational get_video_framerate(int stream_index) const;
    std::expected<AVPacket*, MediaError> read_packet();

    void rewind();

    AVFormatContext* format_ctx() const { return format_ctx_; }

private:
    AVFormatContext* format_ctx_ = nullptr;
    AVPacket* packet_ = nullptr;
};

} // namespace nuc_display::modules
