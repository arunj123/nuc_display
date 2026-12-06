#include "modules/image_loader.hpp"

#include <csetjmp>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <jpeglib.h>
#include <png.h>

namespace nuc_display::modules {

namespace {

constexpr uint32_t MAX_IMAGE_DIM = 16384;

struct JpegErrorMgr {
    struct jpeg_error_mgr pub;
    jmp_buf setjmp_buffer;
};

void jpeg_error_exit_handler(j_common_ptr cinfo) {
    auto* myerr = reinterpret_cast<JpegErrorMgr*>(cinfo->err);
    longjmp(myerr->setjmp_buffer, 1);
}

bool decode_jpeg_file_raw(FILE* file, uint32_t& out_w, uint32_t& out_h, uint32_t& out_c, std::vector<uint8_t>& out_buf) {
    struct jpeg_decompress_struct cinfo{};
    JpegErrorMgr jerr{};

    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpeg_error_exit_handler;

    uint8_t* raw_buf = nullptr;
    if (setjmp(jerr.setjmp_buffer)) {
        jpeg_destroy_decompress(&cinfo);
        std::free(raw_buf);
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, file);

    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    cinfo.out_color_space = JCS_EXT_RGBA;
    jpeg_start_decompress(&cinfo);

    if (cinfo.output_width == 0 || cinfo.output_height == 0 ||
        cinfo.output_width > MAX_IMAGE_DIM || cinfo.output_height > MAX_IMAGE_DIM ||
        cinfo.output_components <= 0 || cinfo.output_components > 4) {
        jpeg_abort_decompress(&cinfo);
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    uint64_t total_bytes = static_cast<uint64_t>(cinfo.output_width) * cinfo.output_height * cinfo.output_components;
    raw_buf = static_cast<uint8_t*>(std::malloc(static_cast<size_t>(total_bytes)));
    if (!raw_buf) {
        jpeg_abort_decompress(&cinfo);
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    size_t row_stride = static_cast<size_t>(cinfo.output_width) * cinfo.output_components;
    while (cinfo.output_scanline < cinfo.output_height) {
        uint8_t* row_pointer = raw_buf + (static_cast<size_t>(cinfo.output_scanline) * row_stride);
        jpeg_read_scanlines(&cinfo, &row_pointer, 1);
    }

    out_w = cinfo.output_width;
    out_h = cinfo.output_height;
    out_c = static_cast<uint32_t>(cinfo.output_components);

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);

    out_buf.assign(raw_buf, raw_buf + total_bytes);
    std::free(raw_buf);
    return true;
}

bool decode_png_file_raw(FILE* file, uint32_t& out_w, uint32_t& out_h, uint32_t& out_c, std::vector<uint8_t>& out_buf) {
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) return false;

    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_read_struct(&png, nullptr, nullptr);
        return false;
    }

    uint8_t* raw_buf = nullptr;
    png_bytep* row_pointers = nullptr;

    if (setjmp(png_jmpbuf(png))) {
        png_destroy_read_struct(&png, &info, nullptr);
        std::free(row_pointers);
        std::free(raw_buf);
        return false;
    }

    png_init_io(png, file);
    png_read_info(png, info);

    uint32_t w = png_get_image_width(png, info);
    uint32_t h = png_get_image_height(png, info);
    if (w == 0 || h == 0 || w > MAX_IMAGE_DIM || h > MAX_IMAGE_DIM) {
        png_destroy_read_struct(&png, &info, nullptr);
        return false;
    }

    png_byte color_type = png_get_color_type(png, info);
    png_byte bit_depth  = png_get_bit_depth(png, info);

    if (bit_depth == 16) png_set_strip_16(png);
    if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (color_type == PNG_COLOR_TYPE_RGB || color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_PALETTE)
        png_set_filler(png, 0xFF, PNG_FILLER_AFTER);
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA)
        png_set_gray_to_rgb(png);

    png_read_update_info(png, info);

    uint32_t c = 4;
    uint64_t total_bytes = static_cast<uint64_t>(w) * h * c;
    raw_buf = static_cast<uint8_t*>(std::malloc(static_cast<size_t>(total_bytes)));
    row_pointers = static_cast<png_bytep*>(std::malloc(static_cast<size_t>(h) * sizeof(png_bytep)));
    if (!raw_buf || !row_pointers) {
        std::free(row_pointers);
        std::free(raw_buf);
        png_destroy_read_struct(&png, &info, nullptr);
        return false;
    }

    for (uint32_t y = 0; y < h; y++) {
        row_pointers[y] = raw_buf + static_cast<size_t>(y) * w * c;
    }

    png_read_image(png, row_pointers);
    png_destroy_read_struct(&png, &info, nullptr);

    out_w = w;
    out_h = h;
    out_c = c;
    out_buf.assign(raw_buf, raw_buf + total_bytes);
    std::free(row_pointers);
    std::free(raw_buf);
    return true;
}

} // namespace

std::expected<void, MediaError> ImageLoader::load(const std::string& filepath) {
    FILE* file = std::fopen(filepath.c_str(), "rb");
    if (!file) {
        std::cerr << "Failed to open image file: " << filepath << "\n";
        return std::unexpected(MediaError::FileNotFound);
    }

    uint8_t header[8];
    if (std::fread(header, 1, 8, file) != 8) {
        std::fclose(file);
        return std::unexpected(MediaError::DecodeFailed);
    }
    std::fclose(file);

    // JPEG: FF D8 FF
    if (header[0] == 0xFF && header[1] == 0xD8 && header[2] == 0xFF) {
        return load_jpeg(filepath);
    }
    // PNG: 89 50 4E 47 0D 0A 1A 0A
    if (header[0] == 0x89 && header[1] == 0x50 && header[2] == 0x4E && header[3] == 0x47) {
        return load_png(filepath);
    }

    std::cerr << "Unsupported image format (signature mismatch): " << filepath << "\n";
    return std::unexpected(MediaError::UnsupportedFormat);
}

std::expected<void, MediaError> ImageLoader::process(double /*time_sec*/) {
    if (this->rgba_data_.empty()) {
        return std::unexpected(MediaError::InternalError);
    }
    return {};
}

std::expected<void, MediaError> ImageLoader::load_jpeg(const std::string& filepath) {
    FILE* file = std::fopen(filepath.c_str(), "rb");
    if (!file) {
        std::cerr << "Failed to open JPEG file: " << filepath << "\n";
        return std::unexpected(MediaError::FileNotFound);
    }

    bool ok = decode_jpeg_file_raw(file, this->width_, this->height_, this->channels_, this->rgba_data_);
    std::fclose(file);

    if (!ok) {
        std::cerr << "Corrupt or invalid JPEG file: " << filepath << "\n";
        return std::unexpected(MediaError::DecodeFailed);
    }

    std::cout << "Loaded JPEG: " << this->width_ << "x" << this->height_ << " (" << this->channels_ << " channels)\n";
    return {};
}

std::expected<void, MediaError> ImageLoader::load_png(const std::string& filepath) {
    FILE* file = std::fopen(filepath.c_str(), "rb");
    if (!file) {
        std::cerr << "Failed to open PNG file: " << filepath << "\n";
        return std::unexpected(MediaError::FileNotFound);
    }

    bool ok = decode_png_file_raw(file, this->width_, this->height_, this->channels_, this->rgba_data_);
    std::fclose(file);

    if (!ok) {
        std::cerr << "Corrupt or invalid PNG file: " << filepath << "\n";
        return std::unexpected(MediaError::DecodeFailed);
    }

    std::cout << "Loaded PNG: " << this->width_ << "x" << this->height_ << " (" << this->channels_ << " channels)\n";
    return {};
}

} // namespace nuc_display::modules
