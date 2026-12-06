#include "screenshot_module.hpp"
#include <GLES2/gl2.h>
#include <cstdlib>
#include <iostream>
#include <png.h>

namespace nuc_display::modules {

namespace {

bool write_png_raw(FILE* fp, int width, int height, const uint8_t* pixels) {
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) return false;

    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_write_struct(&png, nullptr);
        return false;
    }

    png_bytep* row_pointers = static_cast<png_bytep*>(std::malloc(static_cast<size_t>(height) * sizeof(png_bytep)));
    if (!row_pointers) {
        png_destroy_write_struct(&png, &info);
        return false;
    }

    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        std::free(row_pointers);
        return false;
    }

    png_init_io(png, fp);

    png_set_IHDR(
        png, info, static_cast<png_uint_32>(width), static_cast<png_uint_32>(height),
        8, PNG_COLOR_TYPE_RGBA, PNG_INTERLACE_NONE,
        PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT
    );

    png_write_info(png, info);

    for (int y = 0; y < height; y++) {
        row_pointers[y] = const_cast<png_bytep>(&pixels[static_cast<size_t>(height - 1 - y) * width * 4]);
    }

    png_write_image(png, row_pointers);
    png_write_end(png, nullptr);

    png_destroy_write_struct(&png, &info);
    std::free(row_pointers);
    return true;
}

} // namespace

std::expected<void, MediaError> ScreenshotModule::capture(int width, int height) {
    if (width <= 0 || height <= 0) {
        return std::unexpected(MediaError::InternalError);
    }

    this->width_ = width;
    this->height_ = height;
    this->pixel_data_.resize(static_cast<size_t>(width) * height * 4);

    // Clear any unrelated pre-existing GL error flags before glReadPixels
    while (glGetError() != GL_NO_ERROR) {}

    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, this->pixel_data_.data());

    GLenum err = glGetError();
    if (err != GL_NO_ERROR) {
        std::cerr << "glReadPixels failed with error: " << err << "\n";
        return std::unexpected(MediaError::InternalError);
    }

    return {};
}

std::expected<void, MediaError> ScreenshotModule::save(const std::string& filepath) {
    if (this->pixel_data_.empty() || this->width_ <= 0 || this->height_ <= 0) {
        return std::unexpected(MediaError::InternalError);
    }

    FILE* fp = std::fopen(filepath.c_str(), "wb");
    if (!fp) return std::unexpected(MediaError::FileNotFound);

    bool ok = write_png_raw(fp, this->width_, this->height_, this->pixel_data_.data());
    std::fclose(fp);

    if (!ok) {
        return std::unexpected(MediaError::InternalError);
    }

    std::cout << "Screenshot saved to: " << filepath << "\n";
    return {};
}

} // namespace nuc_display::modules
