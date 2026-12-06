#pragma once

#include "modules/media_module.hpp"

#include <expected>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <hb.h>
#include <hb-ft.h>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/renderer.hpp"

namespace nuc_display::modules {

class TextRenderer : public MediaModule {
public:
    TextRenderer();
    ~TextRenderer() override;

    TextRenderer(const TextRenderer&) = delete;
    TextRenderer& operator=(const TextRenderer&) = delete;
    TextRenderer(TextRenderer&&) = delete;
    TextRenderer& operator=(TextRenderer&&) = delete;

    std::expected<void, MediaError> load(const std::string& font_filepath) override;
    std::expected<void, MediaError> process(double time_sec) override;

    std::expected<void, MediaError> set_pixel_size(uint32_t width, uint32_t height);
    std::expected<std::vector<GlyphData>, MediaError> shape_text(const std::string& utf8_text);

    // GLES2 helpers
    void clear_cache();

private:
    FT_Library ft_library_ = nullptr;
    FT_Face ft_face_ = nullptr;
    hb_font_t* hb_font_ = nullptr;
    hb_buffer_t* hb_buffer_ = nullptr;

    struct CachedGlyph {
        unsigned int texture_id;
        int width, height;
        int bearing_x, bearing_y;
        long advance;
    };
    static constexpr size_t MAX_CACHED_GLYPHS = 2048;
    std::unordered_map<uint64_t, CachedGlyph> glyph_cache_;

    uint32_t current_width_ = 0;
    uint32_t current_height_ = 0;
};

} // namespace nuc_display::modules
