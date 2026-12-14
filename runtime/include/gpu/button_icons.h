#pragma once
#include <cstdint>
#include <cstddef>

enum class ControllerLayout : uint32_t {
    PlayStation = 0,
    Xbox        = 1,
    Nintendo    = 2,
    Keyboard    = 3,
};

enum class ButtonGlyph : uint8_t {
    Cross = 0,   // Vita Cross (South)
    Circle,      // Vita Circle (East)
    Square,      // Vita Square (West)
    Triangle,    // Vita Triangle (North)
    L,
    L2,
    R,
    R2,
    L3,
    R3,
    Start,
    Select,
};

namespace ButtonIcons {

inline const char* layout_name(uint32_t layout) {
    switch (layout % 4u) {
        case 0: return "PlayStation";
        case 1: return "Xbox";
        case 2: return "Nintendo";
        case 3: return "Keyboard";
        default: return "PlayStation";
    }
}

// Check if a font atlas matches fontImage_vita_00.gxt (512x256) or fontImage_vita_02.gxt (512x512).
// If matched, patches all controller button cells in-place for the selected layout & swap_ab setting.
// Returns true if the texture is a recognized button font atlas (even if PlayStation/!swap_ab left it unchanged).
bool patch_font_atlas_buttons(uint8_t* rgba, uint32_t w, uint32_t h, uint64_t content_hash,
                              ControllerLayout layout, bool swap_ab);

// Check if a BC3 UI texture matches one of the game's standalone PlayStation button sprites
// (32x32 Cross, Circle, Square, Triangle, L, R, R2, R3, Start, Select from Ui/*.cat) or a
// UI banner with a baked PlayStation button (256x128 action HUD bar). If matched, patches
// the replacement button into rgba. Returns true if the texture is a recognized button asset.
bool patch_standalone_button_sprite(uint8_t* rgba, uint32_t w, uint32_t h,
                                    const uint8_t* raw_bc3, size_t raw_size,
                                    ControllerLayout layout, bool swap_ab);

// Render a single supersampled SDF button glyph directly into an RGBA buffer sub-rectangle.
void render_button_glyph_rgba(uint8_t* dst_rgba, int dst_w, int dst_h,
                              int cell_x, int cell_y, int cell_sz, int icon_sz,
                              ButtonGlyph glyph, ControllerLayout layout, bool swap_ab);

} // namespace ButtonIcons
