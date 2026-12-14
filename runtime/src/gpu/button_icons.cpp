#include "gpu/button_icons.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace ButtonIcons {
namespace {

constexpr float kPi = 3.14159265358979323846f;

struct Vec2 {
    float x, y;
};

struct Color {
    float r, g, b, a;
};

inline float clamp01(float v) { return std::clamp(v, 0.0f, 1.0f); }

inline float smoothstep(float e0, float e1, float x) {
    float t = clamp01((x - e0) / (e1 - e0));
    return t * t * (3.0f - 2.0f * t);
}

inline Color lerp_col(const Color& a, const Color& b, float t) {
    return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t};
}

// Signed distance to a line segment from a to b
inline float sd_seg(Vec2 p, Vec2 a, Vec2 b) {
    Vec2 pa{p.x - a.x, p.y - a.y};
    Vec2 ba{b.x - a.x, b.y - a.y};
    float denom = ba.x * ba.x + ba.y * ba.y;
    float h = (denom > 1e-8f) ? clamp01((pa.x * ba.x + pa.y * ba.y) / denom) : 0.0f;
    float dx = pa.x - ba.x * h;
    float dy = pa.y - ba.y * h;
    return std::sqrt(dx * dx + dy * dy);
}

// Signed distance to rounded box centered at (0,0) with half-extents (bx, by) and corner radius r
inline float sd_rbox(Vec2 p, float bx, float by, float r) {
    float qx = std::fabs(p.x) - (bx - r);
    float qy = std::fabs(p.y) - (by - r);
    float out_x = std::max(qx, 0.0f);
    float out_y = std::max(qy, 0.0f);
    return std::sqrt(out_x * out_x + out_y * out_y) + std::min(std::max(qx, qy), 0.0f) - r;
}

// Signed distance to hollow circle ring centered at c with radius r
inline float sd_ring(Vec2 p, Vec2 c, float r) {
    float dx = p.x - c.x, dy = p.y - c.y;
    return std::fabs(std::sqrt(dx * dx + dy * dy) - r);
}

// Signed distance to right-facing semicircle centered at c with radius r (x >= c.x)
inline float sd_semi_right(Vec2 p, Vec2 c, float r) {
    float dx = p.x - c.x, dy = p.y - c.y;
    if (dx >= 0.0f) return std::fabs(std::sqrt(dx * dx + dy * dy) - r);
    float d_top = std::sqrt(dx * dx + (dy + r) * (dy + r));
    float d_bot = std::sqrt(dx * dx + (dy - r) * (dy - r));
    return std::min(d_top, d_bot);
}

// Signed distance to a vector character centered in [-1, 1] x [-1, 1] (y down).
// Returns distance to the stroke centerline (caller subtracts half stroke width).
float sd_char(Vec2 p, char ch) {
    float d = 1e6f;
    auto seg = [&](float x0, float y0, float x1, float y1) {
        d = std::min(d, sd_seg(p, {x0, y0}, {x1, y1}));
    };
    switch (ch) {
        case 'A':
            seg(-0.68f,  0.76f,  0.00f, -0.78f);
            seg( 0.68f,  0.76f,  0.00f, -0.78f);
            seg(-0.42f,  0.22f,  0.42f,  0.22f);
            break;
        case 'B':
            seg(-0.52f, -0.76f, -0.52f,  0.76f);
            seg(-0.52f, -0.76f,  0.14f, -0.76f);
            seg(-0.52f, -0.02f,  0.18f, -0.02f);
            seg(-0.52f,  0.76f,  0.18f,  0.76f);
            d = std::min(d, sd_semi_right(p, {0.14f, -0.39f}, 0.37f));
            d = std::min(d, sd_semi_right(p, {0.18f,  0.37f}, 0.39f));
            break;
        case 'X':
            seg(-0.62f, -0.74f,  0.62f,  0.74f);
            seg( 0.62f, -0.74f, -0.62f,  0.74f);
            break;
        case 'Y':
            seg(-0.64f, -0.76f,  0.00f,  0.00f);
            seg( 0.64f, -0.76f,  0.00f,  0.00f);
            seg( 0.00f,  0.00f,  0.00f,  0.78f);
            break;
        case 'L':
            seg(-0.44f, -0.76f, -0.44f,  0.76f);
            seg(-0.44f,  0.76f,  0.54f,  0.76f);
            break;
        case 'R':
            seg(-0.52f, -0.76f, -0.52f,  0.76f);
            seg(-0.52f, -0.76f,  0.14f, -0.76f);
            seg(-0.52f,  0.04f,  0.14f,  0.04f);
            d = std::min(d, sd_semi_right(p, {0.14f, -0.36f}, 0.40f));
            seg( 0.08f,  0.04f,  0.58f,  0.76f);
            break;
        case 'T':
            seg(-0.62f, -0.76f,  0.62f, -0.76f);
            seg( 0.00f, -0.76f,  0.00f,  0.76f);
            break;
        case 'S':
            seg( 0.48f, -0.62f,  0.14f, -0.76f);
            seg( 0.14f, -0.76f, -0.26f, -0.76f);
            seg(-0.26f, -0.76f, -0.52f, -0.46f);
            seg(-0.52f, -0.46f, -0.38f, -0.10f);
            seg(-0.38f, -0.10f,  0.38f,  0.10f);
            seg( 0.38f,  0.10f,  0.52f,  0.46f);
            seg( 0.52f,  0.46f,  0.24f,  0.76f);
            seg( 0.24f,  0.76f, -0.22f,  0.76f);
            seg(-0.22f,  0.76f, -0.52f,  0.58f);
            break;
        case 'Z':
            seg(-0.56f, -0.76f,  0.56f, -0.76f);
            seg( 0.56f, -0.76f, -0.56f,  0.76f);
            seg(-0.56f,  0.76f,  0.56f,  0.76f);
            break;
        case '+':
            seg(-0.64f,  0.00f,  0.64f,  0.00f);
            seg( 0.00f, -0.64f,  0.00f,  0.64f);
            break;
        case '-':
            seg(-0.62f,  0.00f,  0.62f,  0.00f);
            break;
        case 'K':
            seg(-0.48f, -0.76f, -0.48f,  0.76f);
            seg( 0.54f, -0.76f, -0.44f,  0.06f);
            seg(-0.18f, -0.16f,  0.58f,  0.76f);
            break;
        case 'J':
            seg( 0.36f, -0.76f,  0.36f,  0.36f);
            seg( 0.36f,  0.36f,  0.16f,  0.74f);
            seg( 0.16f,  0.74f, -0.24f,  0.74f);
            seg(-0.24f,  0.74f, -0.46f,  0.46f);
            break;
        case 'I':
            seg(-0.34f, -0.76f,  0.34f, -0.76f);
            seg( 0.00f, -0.76f,  0.00f,  0.76f);
            seg(-0.34f,  0.76f,  0.34f,  0.76f);
            break;
        case 'Q':
            d = std::min(d, sd_ring({p.x * 1.15f, p.y}, {0.0f, -0.04f}, 0.68f) / 1.15f);
            seg( 0.16f,  0.30f,  0.66f,  0.80f);
            break;
        case 'E':
            seg(-0.46f, -0.76f, -0.46f,  0.76f);
            seg(-0.46f, -0.76f,  0.52f, -0.76f);
            seg(-0.46f,  0.00f,  0.36f,  0.00f);
            seg(-0.46f,  0.76f,  0.52f,  0.76f);
            break;
        case 'U':
            seg(-0.48f, -0.76f, -0.48f,  0.30f);
            seg( 0.48f, -0.76f,  0.48f,  0.30f);
            seg(-0.48f,  0.30f, -0.24f,  0.74f);
            seg(-0.24f,  0.74f,  0.24f,  0.74f);
            seg( 0.24f,  0.74f,  0.48f,  0.30f);
            break;
        case 'O':
            d = std::min(d, sd_ring({p.x * 1.15f, p.y}, {0.0f, 0.0f}, 0.72f) / 1.15f);
            break;
        case 'F':
            seg(-0.46f, -0.76f, -0.46f,  0.76f);
            seg(-0.46f, -0.76f,  0.52f, -0.76f);
            seg(-0.46f,  0.00f,  0.34f,  0.00f);
            break;
        case 'H':
            seg(-0.48f, -0.76f, -0.48f,  0.76f);
            seg( 0.48f, -0.76f,  0.48f,  0.76f);
            seg(-0.48f,  0.00f,  0.48f,  0.00f);
            break;
        case 'N':
            seg(-0.48f,  0.76f, -0.48f, -0.76f);
            seg(-0.48f, -0.76f,  0.48f,  0.76f);
            seg( 0.48f,  0.76f,  0.48f, -0.76f);
            break;
        case 'M': // Xbox Menu (3 horizontal bars)
            seg(-0.62f, -0.48f,  0.62f, -0.48f);
            seg(-0.62f,  0.00f,  0.62f,  0.00f);
            seg(-0.62f,  0.48f,  0.62f,  0.48f);
            break;
        case 'V': { // Xbox View (two overlapping window outlines)
            float b1 = std::fabs(sd_rbox({p.x + 0.18f, p.y + 0.14f}, 0.42f, 0.36f, 0.06f));
            float b2 = std::fabs(sd_rbox({p.x - 0.18f, p.y - 0.14f}, 0.42f, 0.36f, 0.06f));
            d = std::min(b1, b2);
            break;
        }
        case 'x': // PlayStation Cross
            seg(-0.62f, -0.62f,  0.62f,  0.62f);
            seg( 0.62f, -0.62f, -0.62f,  0.62f);
            break;
        case 'o': // PlayStation Circle
            d = sd_ring(p, {0.0f, 0.0f}, 0.66f);
            break;
        default:
            break;
    }
    return d;
}

// Evaluate distance to a 1-, 2-, or 3-character centered string in normalized label coordinates
float sd_label(Vec2 p, const char* text, float scale_x, float scale_y) {
    size_t len = std::strlen(text);
    if (len == 0) return 1e6f;
    if (len == 1) {
        return sd_char({p.x / scale_x, p.y / scale_y}, text[0]) * std::min(scale_x, scale_y);
    }
    float pitch = (len == 2) ? 1.32f : 1.18f;
    float sx = scale_x * ((len == 2) ? 0.60f : 0.43f);
    float sy = scale_y * ((len == 2) ? 0.78f : 0.64f);
    float d = 1e6f;
    for (size_t i = 0; i < len; ++i) {
        float cx = (static_cast<float>(i) - 0.5f * static_cast<float>(len - 1)) * pitch * sx;
        float cd = sd_char({(p.x - cx) / sx, p.y / sy}, text[i]) * std::min(sx, sy);
        d = std::min(d, cd);
    }
    return d;
}

enum class ShapeKind {
    Circle,      // Round face/stick button
    Bumper,      // Wide shoulder pill (LB/RB/L/R)
    Trigger,     // Taller trigger pill (LT/RT/ZL/ZR)
    Pill,        // Horizontal pill (Start/Select)
    Keycap,      // 3D keyboard keycap
};

struct GlyphSpec {
    ShapeKind shape = ShapeKind::Circle;
    const char* label = "";
    Color top_col{0.26f, 0.28f, 0.33f, 1.0f};
    Color bot_col{0.12f, 0.13f, 0.17f, 1.0f};
    Color rim_col{0.58f, 0.62f, 0.70f, 1.0f};
    Color txt_col{0.98f, 0.99f, 1.00f, 1.0f};
    bool glossy_sphere = false;
};

GlyphSpec get_glyph_spec(ButtonGlyph glyph, ControllerLayout layout, bool swap_ab) {
    // Apply Confirm/Cancel swap (Vita Cross <-> Circle) when enabled
    ButtonGlyph g = glyph;
    if (swap_ab) {
        if (g == ButtonGlyph::Cross) g = ButtonGlyph::Circle;
        else if (g == ButtonGlyph::Circle) g = ButtonGlyph::Cross;
    }

    GlyphSpec sp;
    if (layout == ControllerLayout::Xbox) {
        switch (g) {
            case ButtonGlyph::Cross: // South = Green A
                sp.shape = ShapeKind::Circle; sp.label = "A"; sp.glossy_sphere = true;
                sp.top_col = {0.22f, 0.82f, 0.36f, 1.0f}; sp.bot_col = {0.07f, 0.44f, 0.16f, 1.0f};
                sp.rim_col = {0.58f, 0.96f, 0.66f, 1.0f};
                break;
            case ButtonGlyph::Circle: // East = Red B
                sp.shape = ShapeKind::Circle; sp.label = "B"; sp.glossy_sphere = true;
                sp.top_col = {0.94f, 0.28f, 0.28f, 1.0f}; sp.bot_col = {0.56f, 0.08f, 0.09f, 1.0f};
                sp.rim_col = {1.00f, 0.62f, 0.62f, 1.0f};
                break;
            case ButtonGlyph::Square: // West = Blue X
                sp.shape = ShapeKind::Circle; sp.label = "X"; sp.glossy_sphere = true;
                sp.top_col = {0.24f, 0.56f, 0.98f, 1.0f}; sp.bot_col = {0.08f, 0.25f, 0.64f, 1.0f};
                sp.rim_col = {0.62f, 0.80f, 1.00f, 1.0f};
                break;
            case ButtonGlyph::Triangle: // North = Yellow Y
                sp.shape = ShapeKind::Circle; sp.label = "Y"; sp.glossy_sphere = true;
                sp.top_col = {0.98f, 0.80f, 0.14f, 1.0f}; sp.bot_col = {0.66f, 0.42f, 0.03f, 1.0f};
                sp.rim_col = {1.00f, 0.94f, 0.58f, 1.0f};
                break;
            case ButtonGlyph::L:      sp.shape = ShapeKind::Bumper;  sp.label = "LB"; break;
            case ButtonGlyph::R:      sp.shape = ShapeKind::Bumper;  sp.label = "RB"; break;
            case ButtonGlyph::L2:     sp.shape = ShapeKind::Trigger; sp.label = "LT"; break;
            case ButtonGlyph::R2:     sp.shape = ShapeKind::Trigger; sp.label = "RT"; break;
            case ButtonGlyph::L3:     sp.shape = ShapeKind::Circle;  sp.label = "LS"; break;
            case ButtonGlyph::R3:     sp.shape = ShapeKind::Circle;  sp.label = "RS"; break;
            case ButtonGlyph::Start:  sp.shape = ShapeKind::Circle;  sp.label = "M";  break;
            case ButtonGlyph::Select: sp.shape = ShapeKind::Circle;  sp.label = "V";  break;
        }
    } else if (layout == ControllerLayout::Nintendo) {
        // Authentic Switch Pro / Joy-Con charcoal circles with crisp bright white glyphs
        sp.top_col = {0.27f, 0.29f, 0.34f, 1.0f};
        sp.bot_col = {0.11f, 0.12f, 0.16f, 1.0f};
        sp.rim_col = {0.62f, 0.66f, 0.74f, 1.0f};
        switch (g) {
            case ButtonGlyph::Cross:    sp.shape = ShapeKind::Circle;  sp.label = "B";  break; // South
            case ButtonGlyph::Circle:   sp.shape = ShapeKind::Circle;  sp.label = "A";  break; // East
            case ButtonGlyph::Square:   sp.shape = ShapeKind::Circle;  sp.label = "Y";  break; // West
            case ButtonGlyph::Triangle: sp.shape = ShapeKind::Circle;  sp.label = "X";  break; // North
            case ButtonGlyph::L:        sp.shape = ShapeKind::Bumper;  sp.label = "L";  break;
            case ButtonGlyph::R:        sp.shape = ShapeKind::Bumper;  sp.label = "R";  break;
            case ButtonGlyph::L2:       sp.shape = ShapeKind::Trigger; sp.label = "ZL"; break;
            case ButtonGlyph::R2:       sp.shape = ShapeKind::Trigger; sp.label = "ZR"; break;
            case ButtonGlyph::L3:       sp.shape = ShapeKind::Circle;  sp.label = "LS"; break;
            case ButtonGlyph::R3:       sp.shape = ShapeKind::Circle;  sp.label = "RS"; break;
            case ButtonGlyph::Start:    sp.shape = ShapeKind::Circle;  sp.label = "+";  break;
            case ButtonGlyph::Select:   sp.shape = ShapeKind::Circle;  sp.label = "-";  break;
        }
    } else if (layout == ControllerLayout::Keyboard) {
        sp.shape = ShapeKind::Keycap;
        sp.top_col = {0.28f, 0.31f, 0.38f, 1.0f};
        sp.bot_col = {0.15f, 0.17f, 0.22f, 1.0f};
        sp.rim_col = {0.58f, 0.64f, 0.74f, 1.0f};
        switch (g) {
            case ButtonGlyph::Cross:    sp.label = "K";   break;
            case ButtonGlyph::Circle:   sp.label = "L";   break;
            case ButtonGlyph::Square:   sp.label = "J";   break;
            case ButtonGlyph::Triangle: sp.label = "I";   break;
            case ButtonGlyph::L:        sp.label = "Q";   break;
            case ButtonGlyph::R:        sp.label = "E";   break;
            case ButtonGlyph::L2:       sp.label = "U";   break;
            case ButtonGlyph::R2:       sp.label = "O";   break;
            case ButtonGlyph::L3:       sp.label = "F";   break;
            case ButtonGlyph::R3:       sp.label = "H";   break;
            case ButtonGlyph::Start:    sp.label = "ENT"; sp.shape = ShapeKind::Pill; break;
            case ButtonGlyph::Select:   sp.label = "TAB"; sp.shape = ShapeKind::Pill; break;
        }
    } else {
        // PlayStation fallback (used when swap_ab replaces standalone Circle with Cross)
        sp.shape = ShapeKind::Circle;
        sp.top_col = {0.30f, 0.31f, 0.34f, 1.0f};
        sp.bot_col = {0.14f, 0.15f, 0.17f, 1.0f};
        sp.rim_col = {0.62f, 0.64f, 0.68f, 1.0f};
        sp.label = (g == ButtonGlyph::Cross) ? "x" : "o";
    }
    return sp;
}

uint64_t fnv1a_bytes(const uint8_t* data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

void swap_rgba_cells(uint8_t* rgba, int img_w, int x1, int y1, int x2, int y2, int cell_sz) {
    for (int row = 0; row < cell_sz; ++row) {
        uint8_t* p1 = rgba + ((y1 + row) * img_w + x1) * 4;
        uint8_t* p2 = rgba + ((y2 + row) * img_w + x2) * 4;
        for (int b = 0; b < cell_sz * 4; ++b) {
            std::swap(p1[b], p2[b]);
        }
    }
}

} // namespace

void render_button_glyph_rgba(uint8_t* dst_rgba, int dst_w, int dst_h,
                              int cell_x, int cell_y, int cell_sz, int icon_sz,
                              ButtonGlyph glyph, ControllerLayout layout, bool swap_ab) {
    if (!dst_rgba || cell_sz <= 0 || icon_sz <= 0) return;

    // Clear the full target cell to transparent before rendering
    for (int ly = 0; ly < cell_sz; ++ly) {
        int gy = cell_y + ly;
        if (gy < 0 || gy >= dst_h) continue;
        for (int lx = 0; lx < cell_sz; ++lx) {
            int gx = cell_x + lx;
            if (gx < 0 || gx >= dst_w) continue;
            size_t off = (static_cast<size_t>(gy) * dst_w + gx) * 4;
            dst_rgba[off + 0] = 0;
            dst_rgba[off + 1] = 0;
            dst_rgba[off + 2] = 0;
            dst_rgba[off + 3] = 0;
        }
    }

    GlyphSpec sp = get_glyph_spec(glyph, layout, swap_ab);
    const float half_icon = static_cast<float>(icon_sz) * 0.5f;
    // Match original font atlas centering (icons sit in [0..icon_sz) of the cell)
    const float cx = half_icon;
    const float cy = half_icon;
    const float inv_r = 1.0f / (half_icon * 0.92f);

    const float px_norm = 2.0f / static_cast<float>(icon_sz);
    const size_t label_len = std::strlen(sp.label);

    // 4x4 supersampling for crisp anti-aliased silhouettes and typography
    constexpr int kSS = 4;
    constexpr float kInvSS = 1.0f / static_cast<float>(kSS);
    constexpr float kInvSamples = 1.0f / static_cast<float>(kSS * kSS);

    for (int ly = 0; ly < icon_sz; ++ly) {
        int gy = cell_y + ly;
        if (gy < 0 || gy >= dst_h) continue;
        for (int lx = 0; lx < icon_sz; ++lx) {
            int gx = cell_x + lx;
            if (gx < 0 || gx >= dst_w) continue;

            float acc_r = 0.0f, acc_g = 0.0f, acc_b = 0.0f, acc_a = 0.0f;
            for (int sy = 0; sy < kSS; ++sy) {
                float fy = static_cast<float>(ly) + (static_cast<float>(sy) + 0.5f) * kInvSS;
                float ny = (fy - cy) * inv_r;
                for (int sx = 0; sx < kSS; ++sx) {
                    float fx = static_cast<float>(lx) + (static_cast<float>(sx) + 0.5f) * kInvSS;
                    float nx = (fx - cx) * inv_r;

                    float sd_shape = 0.0f;
                    switch (sp.shape) {
                        case ShapeKind::Circle:
                            sd_shape = std::sqrt(nx * nx + ny * ny) - 0.96f;
                            break;
                        case ShapeKind::Bumper:
                            sd_shape = sd_rbox({nx, ny}, 0.96f, 0.70f, 0.30f);
                            break;
                        case ShapeKind::Trigger:
                            sd_shape = sd_rbox({nx, ny}, 0.92f, 0.86f, 0.28f);
                            break;
                        case ShapeKind::Pill:
                            sd_shape = sd_rbox({nx, ny}, 1.00f, 0.66f, 0.30f);
                            break;
                        case ShapeKind::Keycap:
                            sd_shape = sd_rbox({nx, ny}, 0.92f, 0.92f, 0.24f);
                            break;
                    }

                    if (sd_shape > px_norm) continue;

                    // Outer dark border (for crisp readability over bright/busy anime backgrounds)
                    float alpha = 1.0f - smoothstep(-px_norm * 0.4f, px_norm * 0.5f, sd_shape);
                    if (alpha <= 0.001f) continue;

                    Color col{0.06f, 0.07f, 0.09f, 1.0f};
                    float border_t = (sp.shape == ShapeKind::Keycap) ? 0.12f : 0.13f;
                    if (sd_shape < -border_t) {
                        // Body fill gradient
                        float gy_t = clamp01((ny + 0.9f) * 0.55f);
                        col = lerp_col(sp.top_col, sp.bot_col, gy_t);

                        // Inner rim highlight ring
                        float rim_band = 1.0f - smoothstep(0.0f, 0.10f, std::fabs(sd_shape + border_t + 0.05f));
                        float rim_strength = sp.glossy_sphere ? 0.35f : 0.48f;
                        if (ny < 0.15f) col = lerp_col(col, sp.rim_col, rim_band * rim_strength);

                        // Glossy top specular sheen on spheres
                        if (sp.glossy_sphere) {
                            float spec_d = std::sqrt(nx * nx * 0.7f + (ny + 0.42f) * (ny + 0.42f) * 1.9f);
                            float spec = (1.0f - smoothstep(0.15f, 0.62f, spec_d)) * 0.30f;
                            col.r = clamp01(col.r + spec);
                            col.g = clamp01(col.g + spec);
                            col.b = clamp01(col.b + spec);
                        } else if (sp.shape == ShapeKind::Keycap && ny > 0.58f) {
                            // Subtle 3D bottom lip on keyboard keycaps
                            col = lerp_col(col, {0.07f, 0.08f, 0.11f, 1.0f}, 0.55f);
                        }
                    }

                    // Render vector glyph + subtle dark outline/shadow inside the button
                    float l_sx = (sp.shape == ShapeKind::Bumper || sp.shape == ShapeKind::Pill)
                                     ? ((label_len == 1) ? 0.50f : 0.74f)
                                     : 0.60f;
                    float l_sy = (sp.shape == ShapeKind::Bumper || sp.shape == ShapeKind::Pill) ? 0.50f : 0.60f;
                    if (sp.shape == ShapeKind::Trigger) { l_sx = 0.70f; l_sy = 0.62f; }
                    if (sp.shape == ShapeKind::Keycap)  { l_sx = 0.56f; l_sy = 0.54f; }
                    float stroke = (label_len == 1) ? ((sp.label[0] == 'V') ? 0.085f : 0.130f)
                                                    : ((label_len == 2) ? 0.098f : 0.076f);
                    Vec2 lp{nx, ny + ((sp.shape == ShapeKind::Keycap) ? 0.05f : 0.0f)};

                    float d_txt = sd_label(lp, sp.label, l_sx, l_sy) - stroke;
                    float d_shd = sd_label({lp.x, lp.y - 0.06f}, sp.label, l_sx, l_sy) - (stroke + 0.065f);

                    if (d_shd < px_norm) {
                        float shd_a = (1.0f - smoothstep(-px_norm * 0.5f, px_norm * 0.6f, d_shd)) * (sp.glossy_sphere ? 0.72f : 0.45f);
                        col = lerp_col(col, {0.04f, 0.05f, 0.07f, 1.0f}, shd_a);
                    }
                    if (d_txt < px_norm) {
                        float txt_a = 1.0f - smoothstep(-px_norm * 0.45f, px_norm * 0.45f, d_txt);
                        col = lerp_col(col, sp.txt_col, txt_a);
                    }

                    // Premultiply during accumulation for clean edge blending
                    acc_r += col.r * alpha;
                    acc_g += col.g * alpha;
                    acc_b += col.b * alpha;
                    acc_a += alpha;
                }
            }

            float final_a = acc_a * kInvSamples;
            if (final_a > 0.002f) {
                float inv_a = 1.0f / acc_a;
                size_t off = (static_cast<size_t>(gy) * dst_w + gx) * 4;
                dst_rgba[off + 0] = static_cast<uint8_t>(clamp01(acc_r * inv_a) * 255.0f + 0.5f);
                dst_rgba[off + 1] = static_cast<uint8_t>(clamp01(acc_g * inv_a) * 255.0f + 0.5f);
                dst_rgba[off + 2] = static_cast<uint8_t>(clamp01(acc_b * inv_a) * 255.0f + 0.5f);
                dst_rgba[off + 3] = static_cast<uint8_t>(clamp01(final_a) * 255.0f + 0.5f);
            }
        }
    }
}

bool patch_font_atlas_buttons(uint8_t* rgba, uint32_t w, uint32_t h, uint64_t content_hash,
                              ControllerLayout layout, bool swap_ab) {
    struct CellMap {
        ButtonGlyph glyph;
        int cx, cy;
    };

    bool is_vita_00 = (w == 512 && h == 256 && content_hash == 0xc16e19308f01844eULL);
    bool is_vita_02 = (w == 512 && h == 512 && content_hash == 0x10d232d16e263985ULL);
    if (!is_vita_00 && !is_vita_02) return false;

    static const CellMap kCells00[] = {
        {ButtonGlyph::Cross,    12, 4},
        {ButtonGlyph::Circle,   13, 4},
        {ButtonGlyph::Square,   14, 4},
        {ButtonGlyph::Triangle, 15, 4},
        {ButtonGlyph::L,        18, 4},
        {ButtonGlyph::L2,       19, 4},
        {ButtonGlyph::R,        20, 4},
        {ButtonGlyph::R2,        0, 5},
        {ButtonGlyph::L3,        3, 5},
        {ButtonGlyph::R3,        4, 5},
        {ButtonGlyph::Start,     5, 5},
        {ButtonGlyph::Select,   10, 5},
    };
    static const CellMap kCells02[] = {
        {ButtonGlyph::Cross,     7, 6},
        {ButtonGlyph::Circle,    8, 6},
        {ButtonGlyph::Square,    9, 6},
        {ButtonGlyph::Triangle, 10, 6},
        {ButtonGlyph::L,        13, 6},
        {ButtonGlyph::L2,       14, 6},
        {ButtonGlyph::R,        15, 6},
        {ButtonGlyph::R2,        0, 7},
        {ButtonGlyph::L3,        3, 7},
        {ButtonGlyph::R3,        4, 7},
        {ButtonGlyph::Start,     5, 7},
        {ButtonGlyph::Select,   10, 7},
    };

    const int cell_sz = is_vita_00 ? 24 : 32;
    const int icon_sz = is_vita_00 ? 22 : 30;
    const CellMap* cells = is_vita_00 ? kCells00 : kCells02;
    constexpr size_t kNumCells = sizeof(kCells00) / sizeof(kCells00[0]);

    if (layout == ControllerLayout::PlayStation) {
        if (swap_ab) {
            // Preserve authentic Vita PlayStation art, simply swapping Cross <-> Circle cells
            swap_rgba_cells(rgba, static_cast<int>(w),
                            cells[0].cx * cell_sz, cells[0].cy * cell_sz,
                            cells[1].cx * cell_sz, cells[1].cy * cell_sz, cell_sz);
        }
        return true;
    }

    for (size_t i = 0; i < kNumCells; ++i) {
        render_button_glyph_rgba(rgba, static_cast<int>(w), static_cast<int>(h),
                                 cells[i].cx * cell_sz, cells[i].cy * cell_sz,
                                 cell_sz, icon_sz, cells[i].glyph, layout, swap_ab);
    }
    return true;
}

bool patch_standalone_button_sprite(uint8_t* rgba, uint32_t w, uint32_t h,
                                    const uint8_t* raw_bc3, size_t raw_size,
                                    ControllerLayout layout, bool swap_ab) {
    if (!rgba || !raw_bc3) return false;

    // 256x128 combat HUD banner (Ui/action.cat#26[1] & #38[6]) with baked PS Triangle icon at (174, 102)
    if (w == 256 && h == 128 && raw_size == 32768) {
        if (fnv1a_bytes(raw_bc3, raw_size) != 0xa5d922f327e238b7ULL) return false;
        if (layout == ControllerLayout::PlayStation) return true;

        constexpr int kBtnSz = 28;
        uint8_t tmp[kBtnSz * kBtnSz * 4];
        render_button_glyph_rgba(tmp, kBtnSz, kBtnSz, 0, 0, kBtnSz, kBtnSz,
                                 ButtonGlyph::Triangle, layout, swap_ab);
        constexpr int dst_x0 = 160;
        constexpr int dst_y0 = 88;
        for (int ly = 0; ly < kBtnSz; ++ly) {
            int gy = dst_y0 + ly;
            if (gy < 0 || gy >= static_cast<int>(h)) continue;
            for (int lx = 0; lx < kBtnSz; ++lx) {
                int gx = dst_x0 + lx;
                if (gx < 0 || gx >= static_cast<int>(w)) continue;
                const uint8_t* s = tmp + (ly * kBtnSz + lx) * 4;
                if (s[3] == 0) continue;
                uint8_t* d = rgba + (gy * static_cast<int>(w) + gx) * 4;
                float sa = static_cast<float>(s[3]) / 255.0f;
                float da = static_cast<float>(d[3]) / 255.0f;
                float out_a = sa + da * (1.0f - sa);
                if (out_a > 1e-4f) {
                    for (int c = 0; c < 3; ++c) {
                        float sr = static_cast<float>(s[c]) / 255.0f;
                        float dr = static_cast<float>(d[c]) / 255.0f;
                        float oc = (sr * sa + dr * da * (1.0f - sa)) / out_a;
                        d[c] = static_cast<uint8_t>(clamp01(oc) * 255.0f + 0.5f);
                    }
                    d[3] = static_cast<uint8_t>(clamp01(out_a) * 255.0f + 0.5f);
                }
            }
        }
        return true;
    }

    if (w != 32 || h != 32 || raw_size != 1024) return false;

    uint64_t h64 = fnv1a_bytes(raw_bc3, raw_size);
    ButtonGlyph glyph;
    switch (h64) {
        case 0x0c0fa572c9831cebULL: glyph = ButtonGlyph::Cross;    break; // ic_batu_64
        case 0x886e9813172302b3ULL: glyph = ButtonGlyph::Circle;   break; // ic_maru_64
        case 0x4e445767d21cdf90ULL: glyph = ButtonGlyph::Square;   break; // ic_sikaku_64
        case 0x8ebd83db1c9715e8ULL: glyph = ButtonGlyph::Triangle; break; // ic_sankaku_64
        case 0x39bde889cc02b3f4ULL: glyph = ButtonGlyph::L;        break; // ic_l1_64
        case 0x7a4ce49429593382ULL: glyph = ButtonGlyph::R;        break; // ic_r1_64
        case 0xbab1b377d8dae598ULL: glyph = ButtonGlyph::R2;       break; // ic_r2_64
        case 0x3056b011296e030eULL: glyph = ButtonGlyph::Select;   break; // ic_select_64
        case 0xc792f5efa044937bULL: glyph = ButtonGlyph::Start;    break; // ic_start_64
        case 0xf179d666179295feULL: glyph = ButtonGlyph::Select;   break; // ic_select_64_efe
        case 0x0570e1bed9074cf9ULL: glyph = ButtonGlyph::Start;    break; // ic_start_64_efe
        case 0xac972c64f7725ff6ULL: glyph = ButtonGlyph::R3;       break; // ic_sticr_64_efe
        default: return false;
    }

    if (layout == ControllerLayout::PlayStation) {
        if (swap_ab && (glyph == ButtonGlyph::Circle || glyph == ButtonGlyph::Cross)) {
            render_button_glyph_rgba(rgba, 32, 32, 0, 0, 32, 32, glyph, layout, true);
        }
        return true;
    }

    render_button_glyph_rgba(rgba, 32, 32, 0, 0, 32, 32, glyph, layout, swap_ab);
    return true;
}

} // namespace ButtonIcons
