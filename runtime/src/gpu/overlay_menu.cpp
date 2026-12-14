#include "gpu/overlay_menu.h"
#include "gpu/button_icons.h"
#if defined(__SWITCH__)
#include <switch.h>
#include <glad/glad.h>
#else
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>
#include <dlfcn.h>
#endif
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>

namespace fs = std::filesystem;

// Public-domain 8x8 bitmap font (ASCII 32..126, 95 glyphs, LSB = leftmost pixel)
static const uint8_t kFont8x8[95][8] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // ' '
    {0x18,0x3C,0x3C,0x18,0x18,0x00,0x18,0x00}, // '!'
    {0x36,0x36,0x00,0x00,0x00,0x00,0x00,0x00}, // '"'
    {0x36,0x36,0x7F,0x36,0x7F,0x36,0x36,0x00}, // '#'
    {0x0C,0x3E,0x03,0x1E,0x30,0x1F,0x0C,0x00}, // '$'
    {0x00,0x63,0x33,0x18,0x0C,0x66,0x63,0x00}, // '%'
    {0x1C,0x36,0x1C,0x6E,0x3B,0x33,0x6E,0x00}, // '&'
    {0x06,0x06,0x03,0x00,0x00,0x00,0x00,0x00}, // '''
    {0x18,0x0C,0x06,0x06,0x06,0x0C,0x18,0x00}, // '('
    {0x06,0x0C,0x18,0x18,0x18,0x0C,0x06,0x00}, // ')'
    {0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00}, // '*'
    {0x00,0x0C,0x0C,0x3F,0x0C,0x0C,0x00,0x00}, // '+'
    {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C,0x06}, // ','
    {0x00,0x00,0x00,0x3F,0x00,0x00,0x00,0x00}, // '-'
    {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C,0x00}, // '.'
    {0x60,0x30,0x18,0x0C,0x06,0x03,0x01,0x00}, // '/'
    {0x3E,0x63,0x73,0x7B,0x6F,0x67,0x3E,0x00}, // '0'
    {0x0C,0x0E,0x0C,0x0C,0x0C,0x0C,0x3F,0x00}, // '1'
    {0x1E,0x33,0x30,0x1C,0x06,0x33,0x3F,0x00}, // '2'
    {0x1E,0x33,0x30,0x1C,0x30,0x33,0x1E,0x00}, // '3'
    {0x38,0x3C,0x36,0x33,0x7F,0x30,0x78,0x00}, // '4'
    {0x3F,0x03,0x1F,0x30,0x30,0x33,0x1E,0x00}, // '5'
    {0x1C,0x06,0x03,0x1F,0x33,0x33,0x1E,0x00}, // '6'
    {0x3F,0x33,0x30,0x18,0x0C,0x0C,0x0C,0x00}, // '7'
    {0x1E,0x33,0x33,0x1E,0x33,0x33,0x1E,0x00}, // '8'
    {0x1E,0x33,0x33,0x3E,0x30,0x18,0x0E,0x00}, // '9'
    {0x00,0x0C,0x0C,0x00,0x00,0x0C,0x0C,0x00}, // ':'
    {0x00,0x0C,0x0C,0x00,0x00,0x0C,0x0C,0x06}, // ';'
    {0x18,0x0C,0x06,0x03,0x06,0x0C,0x18,0x00}, // '<'
    {0x00,0x00,0x3F,0x00,0x00,0x3F,0x00,0x00}, // '='
    {0x06,0x0C,0x18,0x30,0x18,0x0C,0x06,0x00}, // '>'
    {0x1E,0x33,0x30,0x18,0x0C,0x00,0x0C,0x00}, // '?'
    {0x3E,0x63,0x7B,0x7B,0x7B,0x03,0x1E,0x00}, // '@'
    {0x0C,0x1E,0x33,0x33,0x3F,0x33,0x33,0x00}, // 'A'
    {0x3F,0x66,0x66,0x3E,0x66,0x66,0x3F,0x00}, // 'B'
    {0x3C,0x66,0x03,0x03,0x03,0x66,0x3C,0x00}, // 'C'
    {0x1F,0x36,0x66,0x66,0x66,0x36,0x1F,0x00}, // 'D'
    {0x7F,0x46,0x16,0x1E,0x16,0x46,0x7F,0x00}, // 'E'
    {0x7F,0x46,0x16,0x1E,0x16,0x06,0x0F,0x00}, // 'F'
    {0x3C,0x66,0x03,0x03,0x73,0x66,0x7C,0x00}, // 'G'
    {0x33,0x33,0x33,0x3F,0x33,0x33,0x33,0x00}, // 'H'
    {0x1E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, // 'I'
    {0x78,0x30,0x30,0x30,0x33,0x33,0x1E,0x00}, // 'J'
    {0x67,0x66,0x36,0x1E,0x36,0x66,0x67,0x00}, // 'K'
    {0x0F,0x06,0x06,0x06,0x46,0x66,0x7F,0x00}, // 'L'
    {0x63,0x77,0x7F,0x7F,0x6B,0x63,0x63,0x00}, // 'M'
    {0x63,0x67,0x6F,0x7B,0x73,0x63,0x63,0x00}, // 'N'
    {0x1C,0x36,0x63,0x63,0x63,0x36,0x1C,0x00}, // 'O'
    {0x3F,0x66,0x66,0x3E,0x06,0x06,0x0F,0x00}, // 'P'
    {0x1E,0x33,0x33,0x33,0x3B,0x1E,0x38,0x00}, // 'Q'
    {0x3F,0x66,0x66,0x3E,0x36,0x66,0x67,0x00}, // 'R'
    {0x1E,0x33,0x07,0x0E,0x38,0x33,0x1E,0x00}, // 'S'
    {0x3F,0x2D,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, // 'T'
    {0x33,0x33,0x33,0x33,0x33,0x33,0x3F,0x00}, // 'U'
    {0x33,0x33,0x33,0x33,0x33,0x1E,0x0C,0x00}, // 'V'
    {0x63,0x63,0x63,0x6B,0x7F,0x77,0x63,0x00}, // 'W'
    {0x63,0x63,0x36,0x1C,0x1C,0x36,0x63,0x00}, // 'X'
    {0x33,0x33,0x33,0x1E,0x0C,0x0C,0x1E,0x00}, // 'Y'
    {0x7F,0x63,0x31,0x18,0x4C,0x66,0x7F,0x00}, // 'Z'
    {0x1E,0x06,0x06,0x06,0x06,0x06,0x1E,0x00}, // '['
    {0x03,0x06,0x0C,0x18,0x30,0x60,0x40,0x00}, // '\'
    {0x1E,0x18,0x18,0x18,0x18,0x18,0x1E,0x00}, // ']'
    {0x08,0x1C,0x36,0x63,0x00,0x00,0x00,0x00}, // '^'
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF}, // '_'
    {0x0C,0x0C,0x18,0x00,0x00,0x00,0x00,0x00}, // '`'
    {0x00,0x00,0x1E,0x30,0x3E,0x33,0x6E,0x00}, // 'a'
    {0x07,0x06,0x06,0x3E,0x66,0x66,0x3B,0x00}, // 'b'
    {0x00,0x00,0x1E,0x33,0x03,0x33,0x1E,0x00}, // 'c'
    {0x38,0x30,0x30,0x3E,0x33,0x33,0x6E,0x00}, // 'd'
    {0x00,0x00,0x1E,0x33,0x3F,0x03,0x1E,0x00}, // 'e'
    {0x1C,0x36,0x06,0x0F,0x06,0x06,0x0F,0x00}, // 'f'
    {0x00,0x00,0x6E,0x33,0x33,0x3E,0x30,0x1F}, // 'g'
    {0x07,0x06,0x36,0x6E,0x66,0x66,0x67,0x00}, // 'h'
    {0x0C,0x00,0x0E,0x0C,0x0C,0x0C,0x1E,0x00}, // 'i'
    {0x30,0x00,0x30,0x30,0x30,0x33,0x33,0x1E}, // 'j'
    {0x07,0x06,0x66,0x36,0x1E,0x36,0x67,0x00}, // 'k'
    {0x0E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, // 'l'
    {0x00,0x00,0x33,0x7F,0x7F,0x6B,0x63,0x00}, // 'm'
    {0x00,0x00,0x1F,0x33,0x33,0x33,0x33,0x00}, // 'n'
    {0x00,0x00,0x1E,0x33,0x33,0x33,0x1E,0x00}, // 'o'
    {0x00,0x00,0x3B,0x66,0x66,0x3E,0x06,0x0F}, // 'p'
    {0x00,0x00,0x6E,0x33,0x33,0x3E,0x30,0x78}, // 'q'
    {0x00,0x00,0x3B,0x6E,0x66,0x06,0x0F,0x00}, // 'r'
    {0x00,0x00,0x3E,0x03,0x1E,0x30,0x1F,0x00}, // 's'
    {0x08,0x0C,0x3E,0x0C,0x0C,0x2C,0x18,0x00}, // 't'
    {0x00,0x00,0x33,0x33,0x33,0x33,0x6E,0x00}, // 'u'
    {0x00,0x00,0x33,0x33,0x33,0x1E,0x0C,0x00}, // 'v'
    {0x00,0x00,0x63,0x6B,0x7F,0x7F,0x36,0x00}, // 'w'
    {0x00,0x00,0x63,0x36,0x1C,0x36,0x63,0x00}, // 'x'
    {0x00,0x00,0x33,0x33,0x33,0x3E,0x30,0x1F}, // 'y'
    {0x00,0x00,0x3F,0x19,0x0C,0x26,0x3F,0x00}, // 'z'
    {0x38,0x0C,0x0C,0x07,0x0C,0x0C,0x38,0x00}, // '{'
    {0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x00}, // '|'
    {0x07,0x0C,0x0C,0x38,0x0C,0x0C,0x07,0x00}, // '}'
    {0x6E,0x3B,0x00,0x00,0x00,0x00,0x00,0x00}, // '~'
};

struct ResPreset {
    uint32_t w;
    uint32_t h;
    float scale;
};
static const ResPreset kResPresets[] = {
    {960,  544,  1.0f},
    {1280, 720,  1.333f},
    {1600, 900,  1.667f},
    {1920, 1080, 2.0f},
    {2560, 1440, 3.0f},
    {3840, 2160, 4.0f},
};
static constexpr int kNumResPresets = 6;
static const uint32_t kFpsPresets[] = {30, 60, 120, 0};
static constexpr int kNumFpsPresets = 4;
static const char* kAaNames[] = {"Off", "FXAA", "SMAA", "MSAA 4x"};
static constexpr int kNumAaModes = 4;

static const char* kSaveProfilesDir = "savedata_profiles";

// Minimal NVML types for dlopen("libnvidia-ml.so.1") — zero compile/link dependency
struct NvmlUtil { unsigned int gpu; unsigned int memory; };
using FnNvmlInit = int(*)();
using FnNvmlGetHandle = int(*)(unsigned int, void**);
using FnNvmlGetTemp = int(*)(void*, unsigned int, unsigned int*);
using FnNvmlGetUtil = int(*)(void*, NvmlUtil*);

void OverlayMenu::init_gl() {
    if (m_prog != 0) return;

    const char* vs_src = R"(
        #version 330 core
        layout(location = 0) in vec2 aPos;
        layout(location = 1) in vec2 aUV;
        layout(location = 2) in vec4 aCol;
        layout(location = 3) in vec2 aSize;
        layout(location = 4) in vec2 aRadBw;
        layout(location = 5) in vec4 aBorderCol;
        out vec2 vUV;
        out vec4 vCol;
        out vec2 vSize;
        out vec2 vRadBw;
        out vec4 vBorderCol;
        uniform vec2 uScreen;
        void main() {
            vec2 ndc = (aPos / uScreen) * 2.0 - 1.0;
            ndc.y = -ndc.y;
            gl_Position = vec4(ndc, 0.0, 1.0);
            vUV = aUV;
            vCol = aCol;
            vSize = aSize;
            vRadBw = aRadBw;
            vBorderCol = aBorderCol;
        }
    )";

    const char* fs_src = R"(
        #version 330 core
        in vec2 vUV;
        in vec4 vCol;
        in vec2 vSize;
        in vec2 vRadBw;
        in vec4 vBorderCol;
        out vec4 FragColor;
        uniform int uMode; // 0 = SDF rounded rect, 1 = SDF text
        uniform sampler2D uTex;
        void main() {
            if (uMode == 1) {
                float d = texture(uTex, vUV).r;
                float w = max(fwidth(d) * 0.75, 0.045);
                float a = smoothstep(0.5 - w, 0.5 + w, d);
                if (a < 0.01) discard;
                FragColor = vec4(vCol.rgb, vCol.a * a);
            } else {
                vec2 halfSize = vSize * 0.5;
                float r = min(vRadBw.x, min(halfSize.x, halfSize.y));
                vec2 p = vUV - halfSize;
                vec2 q = abs(p) - (halfSize - vec2(r));
                float dist = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
                float aa = 0.85;
                float outerAlpha = 1.0 - smoothstep(-aa, aa, dist);
                if (outerAlpha < 0.005) discard;
                vec4 col = vCol;
                if (vRadBw.y > 0.05) {
                    float borderMix = smoothstep(-vRadBw.y - aa, -vRadBw.y + aa, dist);
                    col = mix(vCol, vBorderCol, borderMix);
                }
                FragColor = vec4(col.rgb, col.a * outerAlpha);
            }
        }
    )";

    auto compile = [](GLenum type, const char* src) -> GLuint {
        GLuint s = glCreateShader(type);
        glShaderSource(s, 1, &src, nullptr);
        glCompileShader(s);
        GLint ok = 0;
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[512];
            glGetShaderInfoLog(s, sizeof(log), nullptr, log);
            std::cerr << "[OverlayMenu] Shader compile error: " << log << "\n";
        }
        return s;
    };
    GLuint vs = compile(GL_VERTEX_SHADER, vs_src);
    GLuint fs = compile(GL_FRAGMENT_SHADER, fs_src);
    m_prog = glCreateProgram();
    glAttachShader(m_prog, vs);
    glAttachShader(m_prog, fs);
    glLinkProgram(m_prog);
    glDeleteShader(vs);
    glDeleteShader(fs);

    m_loc_screen = glGetUniformLocation(m_prog, "uScreen");
    m_loc_mode   = glGetUniformLocation(m_prog, "uMode");
    m_loc_tex    = glGetUniformLocation(m_prog, "uTex");

    glGenVertexArrays(1, &m_vao);
    glGenBuffers(1, &m_vbo);
    glBindVertexArray(m_vao);
    glBindBuffer(GL_ARRAY_BUFFER, m_vbo);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(UiVert), (void*)offsetof(UiVert, x));
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(UiVert), (void*)offsetof(UiVert, u));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(UiVert), (void*)offsetof(UiVert, r));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(3, 2, GL_FLOAT, GL_FALSE, sizeof(UiVert), (void*)offsetof(UiVert, sx));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(4, 2, GL_FLOAT, GL_FALSE, sizeof(UiVert), (void*)offsetof(UiVert, rad));
    glEnableVertexAttribArray(4);
    glVertexAttribPointer(5, 4, GL_FLOAT, GL_FALSE, sizeof(UiVert), (void*)offsetof(UiVert, br));
    glEnableVertexAttribArray(5);
    glBindVertexArray(0);

    // Build crisp 512x256 SDF font atlas (16x8 grid, each cell 32x32) with proportional glyph metrics
    constexpr int kCell = 32;
    constexpr int kAtlasW = 16 * kCell; // 512
    constexpr int kAtlasH = 8 * kCell;  // 256
    std::vector<uint8_t> sdf_atlas(kAtlasW * kAtlasH, 0);

    for (int g = 0; g < 95; ++g) {
        int min_x = 8, max_x = -1;
        for (int row = 0; row < 8; ++row) {
            uint8_t bits = kFont8x8[g][row];
            for (int col = 0; col < 8; ++col) {
                if (bits & (1u << col)) {
                    if (col < min_x) min_x = col;
                    if (col > max_x) max_x = col;
                }
            }
        }
        if (max_x < min_x) {
            m_glyph_x0[g] = 0.0f;
            m_glyph_adv[g] = 4.2f; // Space width
        } else {
            m_glyph_x0[g] = static_cast<float>(min_x);
            m_glyph_adv[g] = static_cast<float>(max_x - min_x + 1) + 1.4f;
        }

        // Rasterize glyph with bilinear smoothing in 32x32 cell (24x24 core + 4px SDF margin)
        // Bilinear interpolation turns jagged 8x8 diagonals/curves into smooth modern strokes.
        auto sample_bit = [&](int ix, int iy) -> float {
            if (ix < 0 || ix >= 8 || iy < 0 || iy >= 8) return 0.0f;
            return (kFont8x8[g][iy] & (1u << ix)) ? 1.0f : 0.0f;
        };
        bool mask[kCell][kCell] = {};
        for (int py = 0; py < kCell; ++py) {
            float fy = (static_cast<float>(py) + 0.5f - 4.0f) / 3.0f - 0.5f;
            int y0 = static_cast<int>(std::floor(fy));
            float ty = fy - static_cast<float>(y0);
            for (int px = 0; px < kCell; ++px) {
                float fx = (static_cast<float>(px) + 0.5f - 4.0f) / 3.0f - 0.5f;
                int x0 = static_cast<int>(std::floor(fx));
                float tx = fx - static_cast<float>(x0);
                float v00 = sample_bit(x0, y0);
                float v10 = sample_bit(x0 + 1, y0);
                float v01 = sample_bit(x0, y0 + 1);
                float v11 = sample_bit(x0 + 1, y0 + 1);
                float v = (v00 * (1.0f - tx) + v10 * tx) * (1.0f - ty)
                        + (v01 * (1.0f - tx) + v11 * tx) * ty;
                mask[py][px] = (v >= 0.42f);
            }
        }
        int gx = (g % 16) * kCell;
        int gy = (g / 16) * kCell;
        constexpr float kSpread = 4.0f;
        for (int py = 0; py < kCell; ++py) {
            for (int px = 0; px < kCell; ++px) {
                bool inside = mask[py][px];
                float best_d2 = (kSpread + 1.0f) * (kSpread + 1.0f);
                int y0 = std::max(0, py - 4);
                int y1 = std::min(kCell - 1, py + 4);
                int x0 = std::max(0, px - 4);
                int x1 = std::min(kCell - 1, px + 4);
                for (int sy = y0; sy <= y1; ++sy) {
                    for (int sx = x0; sx <= x1; ++sx) {
                        if (mask[sy][sx] != inside) {
                            float dx = static_cast<float>(sx - px);
                            float dy = static_cast<float>(sy - py);
                            float d2 = dx * dx + dy * dy;
                            if (d2 < best_d2) best_d2 = d2;
                        }
                    }
                }
                float dist = std::sqrt(best_d2);
                float signed_d = inside ? dist : -dist;
                float norm = std::clamp(0.5f + signed_d / (2.0f * kSpread), 0.0f, 1.0f);
                sdf_atlas[(gy + py) * kAtlasW + (gx + px)] = static_cast<uint8_t>(norm * 255.0f + 0.5f);
            }
        }
    }

    glGenTextures(1, &m_font_tex);
    glBindTexture(GL_TEXTURE_2D, m_font_tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, kAtlasW, kAtlasH, 0, GL_RED, GL_UNSIGNED_BYTE, sdf_atlas.data());
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
}

void OverlayMenu::shutdown_gl() {
    if (m_font_tex) { glDeleteTextures(1, &m_font_tex); m_font_tex = 0; }
    if (m_vbo) { glDeleteBuffers(1, &m_vbo); m_vbo = 0; }
    if (m_vao) { glDeleteVertexArrays(1, &m_vao); m_vao = 0; }
    if (m_prog) { glDeleteProgram(m_prog); m_prog = 0; }
#if !defined(__SWITCH__)
    if (m_nvml_lib) { dlclose(m_nvml_lib); m_nvml_lib = nullptr; m_nvml_dev = nullptr; }
#endif
}

void OverlayMenu::set_settings(const OverlaySettings& s) {
    m_settings = s;
    if (m_settings.active_save.empty()) m_settings.active_save = "Save 1";
}

void OverlayMenu::set_tab(Tab t) {
    m_tab = t;
    m_renaming = false;
    m_delete_confirm_idx = -1;
    m_status_msg.clear();
    if (t == Tab::Mods) refresh_mods();
    else if (t == Tab::Saves) refresh_saves();
}

void OverlayMenu::toggle() {
    if (m_open) {
        close();
    } else {
        m_open = true;
        m_renaming = false;
        m_delete_confirm_idx = -1;
        m_status_msg.clear();
        refresh_mods();
        refresh_saves();
    }
}

void OverlayMenu::close() {
    if (!m_open) return;
    m_open = false;
    m_renaming = false;
    m_delete_confirm_idx = -1;
    save_config_file(m_settings);
}

void OverlayMenu::refresh_mods() {
    ModManager::instance().scan_and_load("mods");
    m_mods = ModManager::instance().list_mods();
    if (m_mod_sel >= static_cast<int>(m_mods.size())) m_mod_sel = std::max(0, static_cast<int>(m_mods.size()) - 1);
}

void OverlayMenu::sync_active_save_to_profile() {
    std::error_code ec;
    fs::create_directories(kSaveProfilesDir, ec);
    if (m_settings.active_save.empty()) m_settings.active_save = "Save 1";
    fs::path prof_dir = fs::path(kSaveProfilesDir) / m_settings.active_save;
    fs::create_directories(prof_dir, ec);
    if (fs::exists("savedata", ec) && !fs::is_empty("savedata", ec)) {
        fs::remove_all(prof_dir, ec);
        fs::create_directories(prof_dir, ec);
        fs::copy("savedata", prof_dir, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    }
}

void OverlayMenu::refresh_saves() {
    std::error_code ec;
    fs::create_directories(kSaveProfilesDir, ec);
    // Ensure active save profile exists and mirrors current savedata/
    sync_active_save_to_profile();

    // Also import any legacy savedata_backups/ folders once if profiles only has 1 entry
    m_saves.clear();
    for (const auto& entry : fs::directory_iterator(kSaveProfilesDir, ec)) {
        if (entry.is_directory()) {
            m_saves.push_back(entry.path().filename().string());
        }
    }
    std::sort(m_saves.begin(), m_saves.end());
    if (m_saves.empty()) {
        fs::create_directories(fs::path(kSaveProfilesDir) / "Save 1", ec);
        m_saves.push_back("Save 1");
        m_settings.active_save = "Save 1";
    }
    if (m_save_sel > static_cast<int>(m_saves.size())) {
        m_save_sel = static_cast<int>(m_saves.size());
    }
}

void OverlayMenu::activate_save_profile(int idx) {
    if (idx < 0 || idx >= static_cast<int>(m_saves.size())) return;
    std::string target = m_saves[idx];
    if (target == m_settings.active_save) {
        m_status_msg = target + " is already active.";
        return;
    }
    std::error_code ec;
    // Save current active slot first so nothing is lost
    sync_active_save_to_profile();
    // Copy target profile into active savedata/
    fs::path src = fs::path(kSaveProfilesDir) / target;
    fs::remove_all("savedata", ec);
    fs::create_directories("savedata", ec);
    if (fs::exists(src, ec) && !fs::is_empty(src, ec)) {
        fs::copy(src, "savedata", fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    }
    m_settings.active_save = target;
    save_config_file(m_settings);
    m_status_msg = "Active save switched to: " + target;
}

void OverlayMenu::delete_save_profile(int idx) {
    if (idx < 0 || idx >= static_cast<int>(m_saves.size())) return;
    if (m_saves.size() <= 1) {
        m_status_msg = "Cannot delete the last save slot.";
        return;
    }
    if (m_delete_confirm_idx != idx) {
        m_delete_confirm_idx = idx;
        m_status_msg = "Press Delete again to confirm removing " + m_saves[idx] + ".";
        return;
    }
    std::error_code ec;
    std::string name = m_saves[idx];
    fs::remove_all(fs::path(kSaveProfilesDir) / name, ec);
    m_delete_confirm_idx = -1;
    if (name == m_settings.active_save) {
        // Pick another remaining save as active
        for (const auto& s : m_saves) {
            if (s != name) {
                m_settings.active_save = s;
                fs::remove_all("savedata", ec);
                fs::create_directories("savedata", ec);
                fs::path src = fs::path(kSaveProfilesDir) / s;
                if (fs::exists(src, ec) && !fs::is_empty(src, ec)) {
                    fs::copy(src, "savedata", fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
                }
                break;
            }
        }
        save_config_file(m_settings);
    }
    m_status_msg = "Deleted save: " + name;
    refresh_saves();
}

void OverlayMenu::create_new_save_profile() {
    std::error_code ec;
    fs::create_directories(kSaveProfilesDir, ec);
    std::string new_name;
    for (int n = 1; n <= 99; ++n) {
        std::string cand = "Save " + std::to_string(n);
        if (!fs::exists(fs::path(kSaveProfilesDir) / cand, ec)) {
            new_name = cand;
            break;
        }
    }
    if (new_name.empty()) return;
    fs::path dst = fs::path(kSaveProfilesDir) / new_name;
    fs::create_directories(dst, ec);
    m_status_msg = "Created empty save slot: " + new_name;
    refresh_saves();
}

void OverlayMenu::apply_rename_save() {
    if (!m_renaming || m_rename_idx < 0 || m_rename_idx >= static_cast<int>(m_saves.size())) {
        m_renaming = false;
        return;
    }
    std::string clean;
    for (char c : m_rename_buf) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == ' ' || c == '_' || c == '-') {
            clean.push_back(c);
        }
    }
    while (!clean.empty() && clean.front() == ' ') clean.erase(clean.begin());
    while (!clean.empty() && clean.back() == ' ') clean.pop_back();
    if (clean.empty()) {
        m_renaming = false;
        m_status_msg = "Rename cancelled (empty name).";
        return;
    }
    std::string old_name = m_saves[m_rename_idx];
    if (clean == old_name) {
        m_renaming = false;
        return;
    }
    std::error_code ec;
    fs::path old_p = fs::path(kSaveProfilesDir) / old_name;
    fs::path new_p = fs::path(kSaveProfilesDir) / clean;
    if (fs::exists(new_p, ec)) {
        m_status_msg = "Name already exists: " + clean;
        return;
    }
    fs::rename(old_p, new_p, ec);
    if (!ec) {
        if (m_settings.active_save == old_name) {
            m_settings.active_save = clean;
            save_config_file(m_settings);
        }
        m_status_msg = "Renamed to: " + clean;
    } else {
        m_status_msg = "Failed to rename save.";
    }
    m_renaming = false;
    refresh_saves();
}

void OverlayMenu::handle_text_char(char c) {
    if (!m_open || !m_renaming) return;
    if (m_rename_buf.size() >= 24) return;
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
        c == ' ' || c == '_' || c == '-') {
        m_rename_buf.push_back(c);
    }
}

void OverlayMenu::handle_text_backspace() {
    if (!m_open || !m_renaming) return;
    if (!m_rename_buf.empty()) m_rename_buf.pop_back();
}

void OverlayMenu::handle_text_commit(bool accept) {
    if (!m_open || !m_renaming) return;
    if (accept) apply_rename_save();
    else {
        m_renaming = false;
        m_status_msg = "Rename cancelled.";
    }
}

void OverlayMenu::apply_graphics_row(int row, int dir) {
    int step = (dir != 0) ? dir : 1;
    switch (row) {
        case 0: { // Resolution (syncs window size + matching internal 3D render_scale)
#if defined(__SWITCH__)
            constexpr int kSwResPresets = 4; // 544p (1.0x), 720p (1.33x), 900p (1.67x), 1080p (2.0x)
            int idx = 0;
            float best_diff = 1e9f;
            for (int i = 0; i < kSwResPresets; ++i) {
                float diff = std::fabs(m_settings.render_scale - kResPresets[i].scale);
                if (diff < best_diff) {
                    best_diff = diff;
                    idx = i;
                }
            }
            idx = (idx + step + kSwResPresets) % kSwResPresets;
            m_settings.render_scale = kResPresets[idx].scale;
            if (m_cbs.on_render_scale) m_cbs.on_render_scale(m_settings.render_scale);
            save_config_file(m_settings);
#else
            int idx = 3; // 1920x1080 default
            for (int i = 0; i < kNumResPresets; ++i) {
                if (m_settings.win_width == kResPresets[i].w && m_settings.win_height == kResPresets[i].h) {
                    idx = i;
                    break;
                }
            }
            idx = (idx + step + kNumResPresets) % kNumResPresets;
            m_settings.win_width = kResPresets[idx].w;
            m_settings.win_height = kResPresets[idx].h;
            m_settings.render_scale = kResPresets[idx].scale;
            if (m_cbs.on_window_res) m_cbs.on_window_res(m_settings.win_width, m_settings.win_height);
            if (m_cbs.on_render_scale) m_cbs.on_render_scale(m_settings.render_scale);
            save_config_file(m_settings);
#endif
            break;
        }
        case 1: { // Framerate
            int idx = 1;
            for (int i = 0; i < kNumFpsPresets; ++i) {
                if (m_settings.fps_limit == kFpsPresets[i]) { idx = i; break; }
            }
            idx = (idx + step + kNumFpsPresets) % kNumFpsPresets;
            m_settings.fps_limit = kFpsPresets[idx];
            if (m_cbs.on_fps_limit) m_cbs.on_fps_limit(m_settings.fps_limit);
            save_config_file(m_settings);
            break;
        }
        case 2: { // Vsync
            m_settings.vsync = !m_settings.vsync;
            if (m_cbs.on_vsync) m_cbs.on_vsync(m_settings.vsync);
            save_config_file(m_settings);
            break;
        }
        case 3: { // Antialiasing (Off / FXAA / SMAA / MSAA 4x)
            int idx = static_cast<int>(m_settings.aa_mode) % kNumAaModes;
            idx = (idx + step + kNumAaModes) % kNumAaModes;
            m_settings.aa_mode = static_cast<uint32_t>(idx);
            if (m_cbs.on_aa_mode) m_cbs.on_aa_mode(m_settings.aa_mode);
            save_config_file(m_settings);
            break;
        }
        case 4: { // Overlay master toggle
            m_settings.show_fps = !m_settings.show_fps;
            save_config_file(m_settings);
            break;
        }
        case 5: { m_settings.ov_fps = !m_settings.ov_fps; save_config_file(m_settings); break; }
        case 6: { m_settings.ov_gpu_temp = !m_settings.ov_gpu_temp; save_config_file(m_settings); break; }
        case 7: { m_settings.ov_cpu_temp = !m_settings.ov_cpu_temp; save_config_file(m_settings); break; }
        case 8: { m_settings.ov_cpu_pct = !m_settings.ov_cpu_pct; save_config_file(m_settings); break; }
        case 9: { m_settings.ov_gpu_pct = !m_settings.ov_gpu_pct; save_config_file(m_settings); break; }
        default: break;
    }
}

void OverlayMenu::apply_controller_row(int row, int dir) {
    int step = (dir < 0) ? -1 : 1;
    switch (row) {
        case 0: { // Button Layout (PlayStation / Xbox / Nintendo / Keyboard)
            int idx = static_cast<int>(m_settings.controller_layout % 4u);
            idx = (idx + step + 4) % 4;
            m_settings.controller_layout = static_cast<uint32_t>(idx);
            if (m_cbs.on_controller_layout) m_cbs.on_controller_layout(m_settings.controller_layout);
            save_config_file(m_settings);
            m_status_msg = std::string("Button Layout : ") + ButtonIcons::layout_name(m_settings.controller_layout);
            break;
        }
        case 1: { // Swap Confirm / Cancel (South <-> East)
            m_settings.swap_ab = !m_settings.swap_ab;
            if (m_cbs.on_swap_ab) m_cbs.on_swap_ab(m_settings.swap_ab);
            save_config_file(m_settings);
            m_status_msg = std::string("Swap Confirm / Cancel : ") + (m_settings.swap_ab ? "on" : "off");
            break;
        }
        default: break;
    }
}

void OverlayMenu::apply_misc_row(int row, int /*dir*/) {
    switch (row) {
        case 0: { // Mode Photo (R3)
            m_settings.photo_mode_enabled = !m_settings.photo_mode_enabled;
            if (m_cbs.on_photo_mode_enabled) m_cbs.on_photo_mode_enabled(m_settings.photo_mode_enabled);
            save_config_file(m_settings);
            m_status_msg = std::string("Mode Photo (Stick D) : ") + (m_settings.photo_mode_enabled ? "active" : "desactive");
            break;
        }
        default: break;
    }
}

void OverlayMenu::handle_input(bool up, bool down, bool left, bool right, bool confirm, bool cancel,
                               bool prev_tab, bool next_tab) {
    if (!m_open) return;

    if (m_renaming) {
        if (cancel) {
            handle_text_commit(false);
        } else if (confirm) {
            handle_text_commit(true);
        } else if (up || down) {
            // Gamepad fallback: cycle clean preset suffixes when renaming without a keyboard
            static const char* kPresets[] = {"Save 1", "Save 2", "Save 3", "Save 4", "Save 5", "Main", "Story", "Backup"};
            static int s_pidx = 0;
            s_pidx = (s_pidx + (down ? 1 : -1) + 8) % 8;
            m_rename_buf = kPresets[s_pidx];
        } else if (left) {
            handle_text_backspace();
        }
        return;
    }

    if (cancel) {
        close();
        return;
    }

    if (prev_tab) {
        int ti = (static_cast<int>(m_tab) + 4) % 5;
        set_tab(static_cast<Tab>(ti));
        return;
    }
    if (next_tab) {
        int ti = (static_cast<int>(m_tab) + 1) % 5;
        set_tab(static_cast<Tab>(ti));
        return;
    }

    int dir = (right ? 1 : 0) - (left ? 1 : 0);

    if (m_tab == Tab::Graphics) {
#if defined(__SWITCH__)
        constexpr int kRows = 10;
#else
        constexpr int kRows = 10;
#endif
        if (up) m_gfx_sel = (m_gfx_sel + kRows - 1) % kRows;
        if (down) m_gfx_sel = (m_gfx_sel + 1) % kRows;
        if (dir != 0 || confirm) {
            apply_graphics_row(m_gfx_sel, dir);
        }
    } else if (m_tab == Tab::Mods) {
        int n = static_cast<int>(m_mods.size());
        if (n > 0) {
            if (up) m_mod_sel = (m_mod_sel + n - 1) % n;
            if (down) m_mod_sel = (m_mod_sel + 1) % n;
            if (dir != 0 || confirm) {
                bool now_on = ModManager::instance().toggle_mod(m_mods[m_mod_sel].name);
                m_mods[m_mod_sel].enabled = now_on;
                m_status_msg = m_mods[m_mod_sel].name + (now_on ? " : on (reload area to apply)" : " : off");
            }
        } else if (confirm) {
            refresh_mods();
            m_status_msg = m_mods.empty() ? "Place rePatch mods in mods/ folder." : "Mods refreshed.";
        }
    } else if (m_tab == Tab::Saves) {
        int total_rows = static_cast<int>(m_saves.size()) + 1; // +1 for "+ New Save"
        if (up) {
            m_save_sel = (m_save_sel + total_rows - 1) % total_rows;
            m_delete_confirm_idx = -1;
        }
        if (down) {
            m_save_sel = (m_save_sel + 1) % total_rows;
            m_delete_confirm_idx = -1;
        }
        if (m_save_sel < static_cast<int>(m_saves.size())) {
            if (dir != 0) {
                m_save_action = (m_save_action + dir + 3) % 3;
                m_delete_confirm_idx = -1;
            }
            if (confirm) {
                if (m_save_action == 0) {
                    delete_save_profile(m_save_sel);
                } else if (m_save_action == 1) {
                    activate_save_profile(m_save_sel);
                } else if (m_save_action == 2) {
                    m_renaming = true;
                    m_rename_idx = m_save_sel;
                    m_rename_buf = m_saves[m_save_sel];
                    m_status_msg = "Type new name & press Enter (or Esc to cancel)";
                }
            }
        } else if (confirm) {
            create_new_save_profile();
        }
    } else if (m_tab == Tab::Controller) {
        constexpr int kRows = 2;
        if (up) m_ctrl_sel = (m_ctrl_sel + kRows - 1) % kRows;
        if (down) m_ctrl_sel = (m_ctrl_sel + 1) % kRows;
        if (dir != 0 || confirm) {
            apply_controller_row(m_ctrl_sel, dir);
        }
    } else if (m_tab == Tab::Misc) {
        m_misc_sel = 0;
        if (dir != 0 || confirm) {
            apply_misc_row(0, dir);
        }
    }
}

void OverlayMenu::handle_mouse_click(int mx, int my, int win_w, int win_h) {
    if (!m_open || win_w <= 0 || win_h <= 0) return;
    float fx = static_cast<float>(mx);
    float fy = static_cast<float>(my);
    for (const auto& hb : m_hitboxes) {
        if (fx >= hb.x && fx <= hb.x + hb.w && fy >= hb.y && fy <= hb.y + hb.h) {
            if (hb.kind == 0) {
                set_tab(static_cast<Tab>(hb.index));
            } else if (hb.kind == 1) {
                m_gfx_sel = hb.index;
                apply_graphics_row(hb.index, 1);
            } else if (hb.kind == 2) {
                if (hb.index >= 0 && hb.index < static_cast<int>(m_mods.size())) {
                    m_mod_sel = hb.index;
                    bool now_on = ModManager::instance().toggle_mod(m_mods[m_mod_sel].name);
                    m_mods[m_mod_sel].enabled = now_on;
                    m_status_msg = m_mods[m_mod_sel].name + (now_on ? " : on (reload area to apply)" : " : off");
                }
            } else if (hb.kind == 3) {
                m_save_sel = hb.index;
                m_save_action = hb.sub;
                if (hb.sub == 0) delete_save_profile(hb.index);
                else if (hb.sub == 1) activate_save_profile(hb.index);
                else if (hb.sub == 2 && hb.index >= 0 && hb.index < static_cast<int>(m_saves.size())) {
                    m_renaming = true;
                    m_rename_idx = hb.index;
                    m_rename_buf = m_saves[hb.index];
                    m_status_msg = "Type new name & press Enter (or Esc to cancel)";
                }
            } else if (hb.kind == 4) {
                create_new_save_profile();
            } else if (hb.kind == 5) {
                m_ctrl_sel = hb.index;
                apply_controller_row(hb.index, 1);
            } else if (hb.kind == 6) {
                m_misc_sel = hb.index;
                apply_misc_row(hb.index, 1);
            }
            return;
        }
    }
}

void OverlayMenu::poll_telemetry() {
    auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration_cast<std::chrono::milliseconds>(now - m_last_telem_poll).count() < 1000) {
        return;
    }
    m_last_telem_poll = now;

#if defined(__SWITCH__)
    if (m_settings.ov_gpu_temp || m_settings.ov_cpu_temp) {
        static bool s_ts_init = false;
        static bool s_ts_ok = false;
        if (!s_ts_init) {
            s_ts_init = true;
            s_ts_ok = R_SUCCEEDED(tsInitialize());
        }
        if (s_ts_ok) {
            s32 soc_c = 0;
            if (R_SUCCEEDED(tsGetTemperature(TsLocation_External, &soc_c))) {
                m_telem.gpu_temp_c = static_cast<int>(soc_c);
                m_telem.cpu_temp_c = static_cast<int>(soc_c);
            }
        }
    }
    return;
#else
    // 1. CPU % from /proc/stat
    if (m_settings.ov_cpu_pct) {
        std::ifstream f("/proc/stat");
        std::string tag;
        uint64_t user = 0, nice = 0, sys = 0, idle = 0, iowait = 0, irq = 0, softirq = 0, steal = 0;
        if (f >> tag >> user >> nice >> sys >> idle >> iowait >> irq >> softirq >> steal) {
            uint64_t idle_all = idle + iowait;
            uint64_t total = user + nice + sys + idle_all + irq + softirq + steal;
            if (m_prev_cpu_total > 0 && total > m_prev_cpu_total) {
                uint64_t dt = total - m_prev_cpu_total;
                uint64_t di = idle_all - m_prev_cpu_idle;
                m_telem.cpu_pct = std::clamp(static_cast<int>((100ULL * (dt - di)) / dt), 0, 100);
            }
            m_prev_cpu_total = total;
            m_prev_cpu_idle = idle_all;
        }
    }

    // 2. CPU Temp from Linux hwmon (coretemp / k10temp / zenpower / acpitz)
    if (m_settings.ov_cpu_temp) {
        std::error_code ec;
        int found_c = -1;
        for (const auto& entry : fs::directory_iterator("/sys/class/hwmon", ec)) {
            std::ifstream nf(entry.path() / "name");
            std::string hname;
            if (!(nf >> hname)) continue;
            if (hname == "coretemp" || hname == "k10temp" || hname == "zenpower" || hname == "cpu_thermal") {
                std::ifstream tf(entry.path() / "temp1_input");
                long mc = 0;
                if (tf >> mc && mc > 1000 && mc < 150000) {
                    found_c = static_cast<int>((mc + 500) / 1000);
                    break;
                }
            }
        }
        if (found_c < 0) {
            std::ifstream tf("/sys/class/thermal/thermal_zone0/temp");
            long mc = 0;
            if (tf >> mc && mc > 1000 && mc < 150000) found_c = static_cast<int>((mc + 500) / 1000);
        }
        m_telem.cpu_temp_c = found_c;
    }

    // 3. GPU Temp & GPU % (NVML via dlopen for NVIDIA, fallback to DRM sysfs for AMD/Intel)
    if (m_settings.ov_gpu_temp || m_settings.ov_gpu_pct) {
        if (!m_nvml_tried) {
            m_nvml_tried = true;
            m_nvml_lib = dlopen("libnvidia-ml.so.1", RTLD_LAZY);
            if (!m_nvml_lib) m_nvml_lib = dlopen("libnvidia-ml.so", RTLD_LAZY);
            if (m_nvml_lib) {
                auto fn_init = reinterpret_cast<FnNvmlInit>(dlsym(m_nvml_lib, "nvmlInit_v2"));
                auto fn_dev  = reinterpret_cast<FnNvmlGetHandle>(dlsym(m_nvml_lib, "nvmlDeviceGetHandleByIndex_v2"));
                if (fn_init && fn_dev && fn_init() == 0) {
                    fn_dev(0, &m_nvml_dev);
                }
            }
        }
        if (m_nvml_lib && m_nvml_dev) {
            if (m_settings.ov_gpu_temp) {
                auto fn_temp = reinterpret_cast<FnNvmlGetTemp>(dlsym(m_nvml_lib, "nvmlDeviceGetTemperature"));
                unsigned int t = 0;
                if (fn_temp && fn_temp(m_nvml_dev, 0, &t) == 0) m_telem.gpu_temp_c = static_cast<int>(t);
            }
            if (m_settings.ov_gpu_pct) {
                auto fn_util = reinterpret_cast<FnNvmlGetUtil>(dlsym(m_nvml_lib, "nvmlDeviceGetUtilizationRates"));
                NvmlUtil u{};
                if (fn_util && fn_util(m_nvml_dev, &u) == 0) m_telem.gpu_pct = static_cast<int>(u.gpu);
            }
        } else {
            // AMD/Intel DRM sysfs fallback
            std::error_code ec;
            for (int c = 0; c < 4; ++c) {
                fs::path dev = fs::path("/sys/class/drm") / ("card" + std::to_string(c)) / "device";
                if (!fs::exists(dev, ec)) continue;
                if (m_settings.ov_gpu_pct) {
                    std::ifstream bf(dev / "gpu_busy_percent");
                    int pct = -1;
                    if (bf >> pct) m_telem.gpu_pct = pct;
                }
                if (m_settings.ov_gpu_temp && fs::exists(dev / "hwmon", ec)) {
                    for (const auto& he : fs::directory_iterator(dev / "hwmon", ec)) {
                        std::ifstream tf(he.path() / "temp1_input");
                        long mc = 0;
                        if (tf >> mc && mc > 1000 && mc < 150000) {
                            m_telem.gpu_temp_c = static_cast<int>((mc + 500) / 1000);
                            break;
                        }
                    }
                }
                if (m_telem.gpu_temp_c >= 0 || m_telem.gpu_pct >= 0) break;
            }
        }
    }
#endif
}

void OverlayMenu::draw_rounded_rect(float x, float y, float w, float h, float radius,
                                    float r, float g, float b, float a,
                                    float border_w,
                                    float br, float bg, float bb, float ba) {
    UiVert v0{x,     y,     0.0f, 0.0f, r, g, b, a, w, h, radius, border_w, br, bg, bb, ba};
    UiVert v1{x + w, y,     w,    0.0f, r, g, b, a, w, h, radius, border_w, br, bg, bb, ba};
    UiVert v2{x + w, y + h, w,    h,    r, g, b, a, w, h, radius, border_w, br, bg, bb, ba};
    UiVert v3{x,     y + h, 0.0f, h,    r, g, b, a, w, h, radius, border_w, br, bg, bb, ba};
    m_shape_verts.push_back(v0); m_shape_verts.push_back(v1); m_shape_verts.push_back(v2);
    m_shape_verts.push_back(v0); m_shape_verts.push_back(v2); m_shape_verts.push_back(v3);
}

void OverlayMenu::draw_rect(float x, float y, float w, float h, float r, float g, float b, float a) {
    draw_rounded_rect(x, y, w, h, 0.0f, r, g, b, a);
}

float OverlayMenu::measure_text(float scale, const std::string& text) const {
    float total = 0.0f;
    for (unsigned char ch : text) {
        if (ch < 32 || ch > 126) ch = '?';
        total += m_glyph_adv[ch - 32] * scale;
    }
    return total;
}

void OverlayMenu::draw_text(float x, float y, float scale, const std::string& text, float r, float g, float b, float a) {
    float cx = x;
    // Each SDF cell is 32x32 with 4px padding around 24x24 (3x scale of 8x8), so draw quad is 10.667*scale
    const float quad_sz = (32.0f / 3.0f) * scale;
    const float pad_off = (4.0f / 3.0f) * scale;
    for (unsigned char ch : text) {
        if (ch < 32 || ch > 126) ch = '?';
        int gi = ch - 32;
        float u0 = static_cast<float>((gi % 16) * 32) / 512.0f;
        float v0 = static_cast<float>((gi / 16) * 32) / 256.0f;
        float u1 = u0 + 32.0f / 512.0f;
        float v1 = v0 + 32.0f / 256.0f;
        float gx = cx - (m_glyph_x0[gi] * scale) - pad_off;
        float gy = y - pad_off;
        UiVert q0{gx,           gy,           u0, v0, r, g, b, a, 0,0,0,0, 0,0,0,0};
        UiVert q1{gx + quad_sz, gy,           u1, v0, r, g, b, a, 0,0,0,0, 0,0,0,0};
        UiVert q2{gx + quad_sz, gy + quad_sz, u1, v1, r, g, b, a, 0,0,0,0, 0,0,0,0};
        UiVert q3{gx,           gy + quad_sz, u0, v1, r, g, b, a, 0,0,0,0, 0,0,0,0};
        m_text_verts.push_back(q0); m_text_verts.push_back(q1); m_text_verts.push_back(q2);
        m_text_verts.push_back(q0); m_text_verts.push_back(q2); m_text_verts.push_back(q3);
        cx += m_glyph_adv[gi] * scale;
    }
}

void OverlayMenu::draw_text_centered(float x, float y, float w, float h, float scale, const std::string& text,
                                     float r, float g, float b, float a) {
    float tw = measure_text(scale, text);
    float th = 8.0f * scale;
    float tx = x + (w - tw) * 0.5f;
    float ty = y + (h - th) * 0.5f;
    draw_text(tx, ty, scale, text, r, g, b, a);
}

void OverlayMenu::flush_shapes(int win_w, int win_h) {
    if (m_shape_verts.empty()) return;
    glUniform2f(m_loc_screen, static_cast<float>(win_w), static_cast<float>(win_h));
    glUniform1i(m_loc_mode, 0);
    glBindVertexArray(m_vao);
    glBindBuffer(GL_ARRAY_BUFFER, m_vbo);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(m_shape_verts.size() * sizeof(UiVert)), m_shape_verts.data(), GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(m_shape_verts.size()));
}

void OverlayMenu::flush_text(int win_w, int win_h) {
    if (m_text_verts.empty()) return;
    glUniform2f(m_loc_screen, static_cast<float>(win_w), static_cast<float>(win_h));
    glUniform1i(m_loc_mode, 1);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_font_tex);
    glUniform1i(m_loc_tex, 0);
    glBindVertexArray(m_vao);
    glBindBuffer(GL_ARRAY_BUFFER, m_vbo);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(m_text_verts.size() * sizeof(UiVert)), m_text_verts.data(), GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(m_text_verts.size()));
}

void OverlayMenu::render(int win_w, int win_h, uint32_t current_fps) {
    if ((!m_open && !m_settings.show_fps) || m_prog == 0 || win_w <= 0 || win_h <= 0) return;

    m_shape_verts.clear();
    m_text_verts.clear();
    m_hitboxes.clear();

    float s = std::clamp(static_cast<float>(win_h) / 600.0f, 0.85f, 2.8f);

    // 1. Compact Performance HUD Overlay (when menu is closed and Overlay is ON)
    if (!m_open) {
        poll_telemetry();
        std::vector<std::string> lines;
        if (m_settings.ov_fps) {
            lines.push_back("FPS: " + std::to_string(current_fps));
#if defined(__SWITCH__)
            char pbuf[96];
            std::snprintf(pbuf, sizeof(pbuf), "CPU:%.1f GL:%.1f SWP:%.1f (%ud)",
                          m_perf_cpu_ms, m_perf_gl_ms, m_perf_swap_ms, m_perf_draws);
            lines.push_back(pbuf);
            char gbuf[96];
            std::snprintf(gbuf, sizeof(gbuf), "V:%.1f U:%.1f D:%.1f M:%.1f",
                          m_perf_vtx_ms, m_perf_unif_ms, m_perf_drw_ms, m_perf_misc_ms);
            lines.push_back(gbuf);
#endif
        }
        if (m_settings.ov_gpu_temp) {
            lines.push_back(m_telem.gpu_temp_c >= 0
                                ? ("GPU: " + std::to_string(m_telem.gpu_temp_c) + " C")
                                : "GPU Temp: N/A");
        }
        if (m_settings.ov_gpu_pct) {
            lines.push_back(m_telem.gpu_pct >= 0
                                ? ("GPU %: " + std::to_string(m_telem.gpu_pct) + "%")
                                : "GPU %: N/A");
        }
        if (m_settings.ov_cpu_temp) {
            lines.push_back(m_telem.cpu_temp_c >= 0
                                ? ("CPU: " + std::to_string(m_telem.cpu_temp_c) + " C")
                                : "CPU Temp: N/A");
        }
        if (m_settings.ov_cpu_pct) {
            lines.push_back(m_telem.cpu_pct >= 0
                                ? ("CPU %: " + std::to_string(m_telem.cpu_pct) + "%")
                                : "CPU %: N/A");
        }
        if (lines.empty()) return;

        float fsz = 1.85f * s;
        float line_h = 18.0f * s;
        float pad_x = 12.0f * s;
        float pad_y = 9.0f * s;
        float max_w = 0.0f;
        for (const auto& ln : lines) max_w = std::max(max_w, measure_text(fsz, ln));
        float bx = 14.0f * s;
        float by = 14.0f * s;
        float bw = max_w + pad_x * 2.0f;
        float bh = static_cast<float>(lines.size()) * line_h + pad_y * 2.0f - 4.0f * s;

        draw_rounded_rect(bx, by, bw, bh, 12.0f * s, 0.96f, 0.96f, 0.97f, 0.90f,
                          1.5f * s, 0.76f, 0.76f, 0.78f, 0.95f);
        for (size_t i = 0; i < lines.size(); ++i) {
            float tr = 0.14f, tg = 0.15f, tb = 0.18f;
            if (i == 0 && m_settings.ov_fps) {
                if (current_fps >= 55) { tr = 0.08f; tg = 0.56f; tb = 0.24f; }
                else if (current_fps >= 30) { tr = 0.78f; tg = 0.46f; tb = 0.04f; }
                else { tr = 0.80f; tg = 0.14f; tb = 0.14f; }
            }
            draw_text(bx + pad_x, by + pad_y + static_cast<float>(i) * line_h, fsz, lines[i], tr, tg, tb, 1.0f);
        }

        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, win_w, win_h);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_STENCIL_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glEnable(GL_BLEND);
        glBlendEquation(GL_FUNC_ADD);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glUseProgram(m_prog);
        flush_shapes(win_w, win_h);
        flush_text(win_w, win_h);
        glBindVertexArray(0);
        return;
    }

    // 2. Full Modern Settings Modal (Light rounded card design matching user mockups)
    float panel_w = std::min(static_cast<float>(win_w) * 0.88f, 860.0f * s);
    float panel_h = std::min(static_cast<float>(win_h) * 0.86f, 490.0f * s);
    float px = (win_w - panel_w) * 0.5f;
    float py = (win_h - panel_h) * 0.5f;
    float outer_r = 22.0f * s;
    float top_h = 44.0f * s;

    // Dimmed background
    draw_rect(0, 0, static_cast<float>(win_w), static_cast<float>(win_h), 0.0f, 0.0f, 0.02f, 0.48f);

    // Outer grey-bordered rounded shell (#D8D8D8 top header + #FFFFFF inner body)
    draw_rounded_rect(px, py, panel_w, panel_h, outer_r, 0.84f, 0.84f, 0.84f, 0.98f,
                      2.0f * s, 0.76f, 0.76f, 0.76f, 1.0f);
    // White inner body starting right below top tab bar
    draw_rounded_rect(px + 3.0f * s, py + top_h, panel_w - 6.0f * s, panel_h - top_h - 3.0f * s,
                      18.0f * s, 0.99f, 0.99f, 0.99f, 0.99f);

    // Top pill tabs: Graphics | Mods | Saves | Controller | Divers
    const char* tab_labels[5] = {"Graphics", "Mods", "Saves", "Controller", "Divers"};
    float tab_w = 114.0f * s;
    float tab_h = 30.0f * s;
    float tab_gap = 8.0f * s;
    float tab_x0 = px + 22.0f * s;
    float tab_y = py + (top_h - tab_h) * 0.5f;
    float f_tab = 1.45f * s;
    for (int i = 0; i < 5; ++i) {
        float tx = tab_x0 + static_cast<float>(i) * (tab_w + tab_gap);
        bool active = (static_cast<int>(m_tab) == i);
        if (active) {
            draw_rounded_rect(tx, tab_y, tab_w, tab_h, tab_h * 0.5f,
                              1.0f, 1.0f, 1.0f, 1.0f,
                              2.0f * s, 0.22f, 0.50f, 0.96f, 1.0f);
        } else {
            draw_rounded_rect(tx, tab_y, tab_w, tab_h, tab_h * 0.5f,
                              0.95f, 0.95f, 0.95f, 0.95f,
                              1.0f * s, 0.82f, 0.82f, 0.82f, 1.0f);
        }
        draw_text_centered(tx, tab_y, tab_w, tab_h, f_tab, tab_labels[i],
                           active ? 0.08f : 0.35f, active ? 0.08f : 0.35f, active ? 0.10f : 0.38f, 1.0f);
        m_hitboxes.push_back(HitBox{tx, tab_y, tab_w, tab_h, 0, i, 0});
    }

    // Dynamic hint on top-right of tab bar matching active controller layout
    float f_hint = 1.20f * s;
    std::string tab_hint = "L/R: Tabs   -: Close";
    if (m_settings.controller_layout == 1) tab_hint = "LB/RB: Tabs  View: Close";
    else if (m_settings.controller_layout == 3) tab_hint = "Q/E: Tabs   F1: Close";
    float hw = measure_text(f_hint, tab_hint);
    draw_text(px + panel_w - hw - 18.0f * s, py + (top_h - 8.0f * f_hint) * 0.5f, f_hint, tab_hint,
              0.30f, 0.30f, 0.32f, 1.0f);

    // Section title pill ("Graphics" / "Mods" / "Saves" / "Controller" / "Divers")
    float content_x = px + 18.0f * s;
    float content_w = panel_w - 36.0f * s;
    float sec_y = py + top_h + 12.0f * s;
    const char* sec_lbl = tab_labels[static_cast<int>(m_tab) % 5];
    float sec_f = 1.95f * s;
    float sec_w = std::max(142.0f * s, measure_text(sec_f, sec_lbl) + 28.0f * s);
    float sec_h = 30.0f * s;
    draw_rounded_rect(content_x, sec_y, sec_w, sec_h, 6.0f * s, 0.84f, 0.84f, 0.84f, 1.0f);
    draw_text(content_x + 14.0f * s, sec_y + (sec_h - 8.0f * sec_f) * 0.5f, sec_f,
              sec_lbl, 0.10f, 0.10f, 0.12f, 1.0f);

    float body_y = sec_y + sec_h + 12.0f * s;
    float f_lbl = 1.75f * s;
    float f_val = 1.60f * s;
    float f_sm  = 1.45f * s;

    // Focus blue accent color
    const float kFocusR = 0.20f, kFocusG = 0.48f, kFocusB = 0.96f;

    if (m_tab == Tab::Graphics) {
        // Top 4 bars: Resolution, Framerate, Vsync, Antialiasing
        char res_buf[48];
#if defined(__SWITCH__)
        uint32_t int_w = static_cast<uint32_t>(960.0f * m_settings.render_scale + 0.5f);
        uint32_t int_h = static_cast<uint32_t>(544.0f * m_settings.render_scale + 0.5f);
        std::snprintf(res_buf, sizeof(res_buf), "%u * %u", int_w, int_h);
#else
        std::snprintf(res_buf, sizeof(res_buf), "%u * %u", m_settings.win_width, m_settings.win_height);
#endif
        std::string fps_str = (m_settings.fps_limit == 0) ? "Unlimited" : (std::to_string(m_settings.fps_limit) + " fps");
        std::string vs_str  = m_settings.vsync ? "on" : "off";
        std::string aa_str  = kAaNames[m_settings.aa_mode % kNumAaModes];

        const std::pair<const char*, std::string> top_rows[4] = {
            {"Resolution :",   res_buf},
            {"Framerate :",    fps_str},
            {"Vsync :",        vs_str},
            {"Antialiasing :", aa_str},
        };

        float row_h = 31.0f * s;
        float row_gap = 7.0f * s;
        float pill_w = 195.0f * s;
        float pill_h = 25.0f * s;

        for (int i = 0; i < 4; ++i) {
            float ry = body_y + static_cast<float>(i) * (row_h + row_gap);
            bool sel = (m_gfx_sel == i);
            draw_rounded_rect(content_x, ry, content_w, row_h, 6.0f * s,
                              0.84f, 0.84f, 0.84f, 1.0f,
                              sel ? 2.2f * s : 0.0f, kFocusR, kFocusG, kFocusB, 1.0f);
            draw_text(content_x + 12.0f * s, ry + (row_h - 8.0f * f_lbl) * 0.5f, f_lbl,
                      top_rows[i].first, 0.10f, 0.10f, 0.12f, 1.0f);

            float vx = content_x + content_w - pill_w - 6.0f * s;
            float vy = ry + (row_h - pill_h) * 0.5f;
            draw_rounded_rect(vx, vy, pill_w, pill_h, 5.0f * s,
                              1.0f, 1.0f, 1.0f, 1.0f,
                              sel ? 1.8f * s : 1.0f * s,
                              sel ? kFocusR : 0.78f, sel ? kFocusG : 0.78f, sel ? kFocusB : 0.78f, 1.0f);
            draw_text_centered(vx, vy, pill_w, pill_h, f_val, top_rows[i].second,
                               0.10f, 0.10f, 0.12f, 1.0f);
            m_hitboxes.push_back(HitBox{content_x, ry, content_w, row_h, 1, i, 0});
        }

        // Grouped Overlay Card: "Overlay :" [on/off] + 5 nested white rows
        float ov_y = body_y + 4.0f * (row_h + row_gap) + 2.0f * s;
#if defined(__SWITCH__)
        float sub_h = 22.0f * s;
        float sub_gap = 4.0f * s;
        float ov_hdr_h = 27.0f * s;
#else
        float sub_h = 24.0f * s;
        float sub_gap = 5.0f * s;
        float ov_hdr_h = 30.0f * s;
#endif
        float ov_card_h = ov_hdr_h + 5.0f * (sub_h + sub_gap) + 8.0f * s;

        draw_rounded_rect(content_x, ov_y, content_w, ov_card_h, 7.0f * s, 0.84f, 0.84f, 0.84f, 1.0f);

        // Master Overlay header row (row 4)
        {
            bool sel = (m_gfx_sel == 4);
            if (sel) {
                draw_rounded_rect(content_x, ov_y, content_w, ov_hdr_h, 7.0f * s,
                                  0.80f, 0.84f, 0.90f, 0.65f,
                                  2.2f * s, kFocusR, kFocusG, kFocusB, 1.0f);
            }
            draw_text(content_x + 12.0f * s, ov_y + (ov_hdr_h - 8.0f * f_lbl) * 0.5f, f_lbl,
                      "Overlay :", 0.10f, 0.10f, 0.12f, 1.0f);
            float vx = content_x + content_w - 105.0f * s - 6.0f * s;
            float vy = ov_y + (ov_hdr_h - 22.0f * s) * 0.5f;
            draw_rounded_rect(vx, vy, 105.0f * s, 22.0f * s, 5.0f * s,
                              1.0f, 1.0f, 1.0f, 1.0f,
                              sel ? 1.8f * s : 1.0f * s,
                              sel ? kFocusR : 0.78f, sel ? kFocusG : 0.78f, sel ? kFocusB : 0.78f, 1.0f);
            draw_text_centered(vx, vy, 105.0f * s, 22.0f * s, f_val, m_settings.show_fps ? "on" : "off",
                               0.10f, 0.10f, 0.12f, 1.0f);
            m_hitboxes.push_back(HitBox{content_x, ov_y, content_w, ov_hdr_h, 1, 4, 0});
        }

        // 5 nested white rows (rows 5..9)
        const std::pair<const char*, bool> ov_sub[5] = {
            {"FPS",         m_settings.ov_fps},
            {"GPU Temps :", m_settings.ov_gpu_temp},
            {"CPU Temps :", m_settings.ov_cpu_temp},
            {"CPU % :",     m_settings.ov_cpu_pct},
            {"GPU % :",     m_settings.ov_gpu_pct},
        };
        float sub_x = content_x + 26.0f * s;
        float sub_w = content_w - 34.0f * s;
        float tog_w = 98.0f * s;
        float tog_h = 18.0f * s;
        for (int i = 0; i < 5; ++i) {
            int row_id = 5 + i;
            float sy = ov_y + ov_hdr_h + 2.0f * s + static_cast<float>(i) * (sub_h + sub_gap);
            bool sel = (m_gfx_sel == row_id);
            draw_rounded_rect(sub_x, sy, sub_w, sub_h, 5.0f * s,
                              1.0f, 1.0f, 1.0f, m_settings.show_fps ? 1.0f : 0.65f,
                              sel ? 2.0f * s : 0.0f, kFocusR, kFocusG, kFocusB, 1.0f);
            draw_text(sub_x + 10.0f * s, sy + (sub_h - 8.0f * f_sm) * 0.5f, f_sm,
                      ov_sub[i].first, 0.12f, 0.12f, 0.14f, m_settings.show_fps ? 1.0f : 0.55f);

            float tx = sub_x + sub_w - tog_w - 6.0f * s;
            float ty = sy + (sub_h - tog_h) * 0.5f;
            bool is_on = ov_sub[i].second;
            draw_rounded_rect(tx, ty, tog_w, tog_h, 5.0f * s,
                              is_on ? 0.80f : 0.86f, is_on ? 0.88f : 0.86f, is_on ? 0.82f : 0.86f, 1.0f,
                              sel ? 1.5f * s : 0.0f, kFocusR, kFocusG, kFocusB, 1.0f);
            draw_text_centered(tx, ty, tog_w, tog_h, f_sm, is_on ? "on" : "off",
                               0.10f, 0.10f, 0.12f, m_settings.show_fps ? 1.0f : 0.55f);
            m_hitboxes.push_back(HitBox{sub_x, sy, sub_w, sub_h, 1, row_id, 0});
        }
    } else if (m_tab == Tab::Mods) {
        float box_h = panel_h - (body_y - py) - 24.0f * s;
        draw_rounded_rect(content_x, body_y, content_w, box_h, 7.0f * s, 0.84f, 0.84f, 0.84f, 1.0f);
        draw_text(content_x + 12.0f * s, body_y + 10.0f * s, f_lbl, "Installed Mods :", 0.10f, 0.10f, 0.12f, 1.0f);

        float list_x = content_x + 26.0f * s;
        float list_w = content_w - 36.0f * s;
        float list_y = body_y + 34.0f * s;
        float row_h = 26.0f * s;
        float row_gap = 6.0f * s;
        int max_vis = std::max(1, static_cast<int>((box_h - 46.0f * s) / (row_h + row_gap)));

        if (m_mods.empty()) {
            draw_rounded_rect(list_x, list_y, list_w, row_h, 5.0f * s, 1.0f, 1.0f, 1.0f, 0.92f);
            draw_text(list_x + 12.0f * s, list_y + (row_h - 8.0f * f_sm) * 0.5f, f_sm,
                      "No mods installed (put rePatch mods inside mods/ folder)", 0.42f, 0.42f, 0.45f, 1.0f);
        } else {
            if (m_mod_sel < m_mod_scroll) m_mod_scroll = m_mod_sel;
            if (m_mod_sel >= m_mod_scroll + max_vis) m_mod_scroll = m_mod_sel - max_vis + 1;
            float tog_w = 98.0f * s;
            float tog_h = 19.0f * s;
            for (int v = 0; v < max_vis && (m_mod_scroll + v) < static_cast<int>(m_mods.size()); ++v) {
                int idx = m_mod_scroll + v;
                float ry = list_y + static_cast<float>(v) * (row_h + row_gap);
                bool sel = (idx == m_mod_sel);
                draw_rounded_rect(list_x, ry, list_w, row_h, 5.0f * s,
                                  1.0f, 1.0f, 1.0f, 1.0f,
                                  sel ? 2.2f * s : 0.0f, kFocusR, kFocusG, kFocusB, 1.0f);
                std::string mname = m_mods[idx].name + " :";
                if (mname.size() > 42) mname = mname.substr(0, 39) + "...";
                draw_text(list_x + 10.0f * s, ry + (row_h - 8.0f * f_sm) * 0.5f, f_sm,
                          mname, 0.10f, 0.10f, 0.12f, 1.0f);

                float tx = list_x + list_w - tog_w - 6.0f * s;
                float ty = ry + (row_h - tog_h) * 0.5f;
                bool is_on = m_mods[idx].enabled;
                draw_rounded_rect(tx, ty, tog_w, tog_h, 5.0f * s,
                                  is_on ? 0.80f : 0.86f, is_on ? 0.88f : 0.86f, is_on ? 0.82f : 0.86f, 1.0f,
                                  sel ? 1.5f * s : 0.0f, kFocusR, kFocusG, kFocusB, 1.0f);
                draw_text_centered(tx, ty, tog_w, tog_h, f_sm, is_on ? "on" : "off",
                                   0.10f, 0.10f, 0.12f, 1.0f);
                m_hitboxes.push_back(HitBox{list_x, ry, list_w, row_h, 2, idx, 0});
            }
        }
    } else if (m_tab == Tab::Saves) {
        // Top grey bar: Active Save Name : [ Save 1 ]
        float hdr_h = 32.0f * s;
        float pill_w = 195.0f * s;
        float pill_h = 24.0f * s;
        draw_rounded_rect(content_x, body_y, content_w, hdr_h, 6.0f * s, 0.84f, 0.84f, 0.84f, 1.0f);
        draw_text(content_x + 12.0f * s, body_y + (hdr_h - 8.0f * f_lbl) * 0.5f, f_lbl,
                  "Active Save Name :", 0.10f, 0.10f, 0.12f, 1.0f);
        float vx = content_x + content_w - pill_w - 6.0f * s;
        float vy = body_y + (hdr_h - pill_h) * 0.5f;
        draw_rounded_rect(vx, vy, pill_w, pill_h, 5.0f * s, 1.0f, 1.0f, 1.0f, 1.0f,
                          1.0f * s, 0.78f, 0.78f, 0.78f, 1.0f);
        draw_text_centered(vx, vy, pill_w, pill_h, f_sm, m_settings.active_save, 0.10f, 0.10f, 0.12f, 1.0f);

        // Saves list grey container
        float box_y = body_y + hdr_h + 10.0f * s;
        float box_h = panel_h - (box_y - py) - 24.0f * s;
        draw_rounded_rect(content_x, box_y, content_w, box_h, 7.0f * s, 0.84f, 0.84f, 0.84f, 1.0f);

        float list_x = content_x + 14.0f * s;
        float list_w = content_w - 28.0f * s;
        float list_y = box_y + 12.0f * s;
        float row_h = 26.0f * s;
        float row_gap = 6.0f * s;
        int total_rows = static_cast<int>(m_saves.size()) + 1;
        int max_vis = std::max(1, static_cast<int>((box_h - 24.0f * s) / (row_h + row_gap)));

        if (m_save_sel < m_save_scroll) m_save_scroll = m_save_sel;
        if (m_save_sel >= m_save_scroll + max_vis) m_save_scroll = m_save_sel - max_vis + 1;

        float btn_h = 20.0f * s;
        float btn_gap = 6.0f * s;
        float w_ren = 104.0f * s;
        float w_act = 176.0f * s;
        float w_del = 88.0f * s;

        for (int v = 0; v < max_vis && (m_save_scroll + v) < total_rows; ++v) {
            int idx = m_save_scroll + v;
            float ry = list_y + static_cast<float>(v) * (row_h + row_gap);
            bool row_sel = (idx == m_save_sel);

            if (idx == static_cast<int>(m_saves.size())) {
                // "+ New Save" button row
                draw_rounded_rect(list_x, ry, list_w, row_h, 5.0f * s,
                                  0.95f, 0.96f, 0.98f, 1.0f,
                                  row_sel ? 2.2f * s : 1.0f * s,
                                  row_sel ? kFocusR : 0.76f, row_sel ? kFocusG : 0.76f, row_sel ? kFocusB : 0.76f, 1.0f);
                draw_text_centered(list_x, ry, list_w, row_h, f_sm, "+ Create New Save Slot",
                                   0.15f, 0.35f, 0.72f, 1.0f);
                m_hitboxes.push_back(HitBox{list_x, ry, list_w, row_h, 4, idx, 0});
                continue;
            }

            bool is_active = (m_saves[idx] == m_settings.active_save);
            draw_rounded_rect(list_x, ry, list_w, row_h, 5.0f * s,
                              1.0f, 1.0f, 1.0f, 1.0f,
                              row_sel ? 1.8f * s : 0.0f, kFocusR, kFocusG, kFocusB, 1.0f);

            std::string label;
            if (m_renaming && m_rename_idx == idx) {
                label = m_rename_buf + "_";
            } else {
                label = is_active ? (m_saves[idx] + " (active)") : (m_saves[idx] + " :");
            }
            draw_text(list_x + 10.0f * s, ry + (row_h - 8.0f * f_sm) * 0.5f, f_sm, label,
                      (m_renaming && m_rename_idx == idx) ? kFocusR : 0.10f,
                      (m_renaming && m_rename_idx == idx) ? kFocusG : 0.10f,
                      (m_renaming && m_rename_idx == idx) ? kFocusB : 0.12f, 1.0f);

            // 3 right-aligned pill buttons: [Delete] [Define as active] [Rename]
            float x_ren = list_x + list_w - w_ren - 5.0f * s;
            float x_act = x_ren - w_act - btn_gap;
            float x_del = x_act - w_del - btn_gap;
            float by_btn = ry + (row_h - btn_h) * 0.5f;

            struct BtnDef { float x, w; const char* txt; int sub; bool danger; };
            BtnDef btns[3] = {
                {x_del, w_del, (m_delete_confirm_idx == idx) ? "Confirm?" : "Delete", 0, (m_delete_confirm_idx == idx)},
                {x_act, w_act, "Define as active", 1, false},
                {x_ren, w_ren, "Rename", 2, false},
            };
            for (int b = 0; b < 3; ++b) {
                bool bsel = (row_sel && m_save_action == btns[b].sub);
                float br = btns[b].danger ? 0.96f : (bsel ? 0.88f : 0.85f);
                float bg = btns[b].danger ? 0.78f : (bsel ? 0.92f : 0.85f);
                float bb = btns[b].danger ? 0.78f : (bsel ? 0.99f : 0.85f);
                draw_rounded_rect(btns[b].x, by_btn, btns[b].w, btn_h, 5.0f * s,
                                  br, bg, bb, 1.0f,
                                  bsel ? 2.0f * s : 0.0f,
                                  btns[b].danger ? 0.85f : kFocusR,
                                  btns[b].danger ? 0.15f : kFocusG,
                                  btns[b].danger ? 0.15f : kFocusB, 1.0f);
                draw_text_centered(btns[b].x, by_btn, btns[b].w, btn_h, f_sm * 0.92f, btns[b].txt,
                                   btns[b].danger ? 0.65f : 0.10f,
                                   btns[b].danger ? 0.08f : 0.10f,
                                   btns[b].danger ? 0.08f : 0.12f, 1.0f);
                m_hitboxes.push_back(HitBox{btns[b].x, by_btn, btns[b].w, btn_h, 3, idx, btns[b].sub});
            }
        }
    } else if (m_tab == Tab::Controller) {
        // Large grey rounded container matching the Controller mockup
        float box_h = panel_h - (body_y - py) - 24.0f * s;
        draw_rounded_rect(content_x, body_y, content_w, box_h, 7.0f * s, 0.84f, 0.84f, 0.84f, 1.0f);

        float list_x = content_x + 14.0f * s;
        float list_w = content_w - 28.0f * s;
        float list_y = body_y + 12.0f * s;
        float row_h  = 30.0f * s;
        float row_gap = 8.0f * s;
        float pill_w = 154.0f * s;
        float pill_h = 22.0f * s;

        const std::pair<const char*, std::string> ctrl_rows[2] = {
            {"Button Layout :",          ButtonIcons::layout_name(m_settings.controller_layout)},
            {"Swap Confirm / Cancel :",  m_settings.swap_ab ? "on" : "off"},
        };

        for (int i = 0; i < 2; ++i) {
            float ry = list_y + static_cast<float>(i) * (row_h + row_gap);
            bool sel = (m_ctrl_sel == i);
            draw_rounded_rect(list_x, ry, list_w, row_h, 5.0f * s,
                              1.0f, 1.0f, 1.0f, 1.0f,
                              sel ? 2.2f * s : 0.0f, kFocusR, kFocusG, kFocusB, 1.0f);
            draw_text(list_x + 12.0f * s, ry + (row_h - 8.0f * f_lbl) * 0.5f, f_lbl,
                      ctrl_rows[i].first, 0.10f, 0.10f, 0.12f, 1.0f);

            float vx = list_x + list_w - pill_w - 8.0f * s;
            float vy = ry + (row_h - pill_h) * 0.5f;
            bool is_on_pill = (i == 1 && m_settings.swap_ab);
            draw_rounded_rect(vx, vy, pill_w, pill_h, 5.0f * s,
                              is_on_pill ? 0.80f : 0.84f, is_on_pill ? 0.88f : 0.84f, is_on_pill ? 0.82f : 0.84f, 1.0f,
                              sel ? 1.6f * s : 0.0f, kFocusR, kFocusG, kFocusB, 1.0f);
            draw_text_centered(vx, vy, pill_w, pill_h, f_sm, ctrl_rows[i].second,
                               0.10f, 0.10f, 0.12f, 1.0f);
            m_hitboxes.push_back(HitBox{list_x, ry, list_w, row_h, 5, i, 0});
        }

        // Clean active mapping summary card inside the grey box
        float leg_y = list_y + 2.0f * (row_h + row_gap) + 10.0f * s;
        float leg_h = box_h - (leg_y - body_y) - 14.0f * s;
        draw_rounded_rect(list_x, leg_y, list_w, leg_h, 6.0f * s, 0.94f, 0.94f, 0.95f, 1.0f,
                          1.0f * s, 0.78f, 0.78f, 0.80f, 1.0f);
        draw_text(list_x + 14.0f * s, leg_y + 12.0f * s, f_val,
                  "Active In-Game Prompts Preview :", 0.18f, 0.18f, 0.22f, 1.0f);

        bool sw = m_settings.swap_ab;
        uint32_t lay = m_settings.controller_layout % 4u;
        const char* p_confirm  = (lay == 0) ? (sw ? "Circle" : "Cross") :
                                 (lay == 1) ? (sw ? "B" : "A") :
                                 (lay == 2) ? (sw ? "A" : "B") : (sw ? "L" : "K / Space");
        const char* p_cancel   = (lay == 0) ? (sw ? "Cross" : "Circle") :
                                 (lay == 1) ? (sw ? "A" : "B") :
                                 (lay == 2) ? (sw ? "B" : "A") : (sw ? "K" : "L / Backspace");
        const char* p_light    = (lay == 0) ? "Square" : (lay == 1) ? "X" : (lay == 2) ? "Y" : "J";
        const char* p_heavy    = (lay == 0) ? "Triangle" : (lay == 1) ? "Y" : (lay == 2) ? "X" : "I";
        const char* p_guard    = (lay == 0) ? "L" : (lay == 1) ? "LB" : (lay == 2) ? "L" : "Q";
        const char* p_skill    = (lay == 0) ? "R" : (lay == 1) ? "RB" : (lay == 2) ? "R" : "E";
        const char* p_start    = (lay == 0) ? "START" : (lay == 1) ? "Menu" : (lay == 2) ? "+" : "Enter";
        const char* p_settings = (lay == 1) ? "View / F1" : (lay == 2) ? "- / F1" : (lay == 3) ? "F1 / Home" : "Select / F1";

        const std::pair<const char*, const char*> legend[8] = {
            {"Confirm / Jump :",   p_confirm},
            {"Cancel / Dash :",    p_cancel},
            {"Light Attack :",     p_light},
            {"Heavy Attack :",     p_heavy},
            {"Guard / Lock-On :",  p_guard},
            {"Dash / Ninja Art :", p_skill},
            {"Pause Menu :",       p_start},
            {"Settings Menu :",    p_settings},
        };
        float col_w = (list_w - 36.0f * s) * 0.5f;
        float row_step = 28.0f * s;
        float start_y = leg_y + 42.0f * s;
        for (int i = 0; i < 8; ++i) {
            int col = i / 4;
            int r   = i % 4;
            float rx = list_x + 14.0f * s + static_cast<float>(col) * (col_w + 12.0f * s);
            float ry = start_y + static_cast<float>(r) * row_step;
            draw_text(rx, ry, f_sm, legend[i].first, 0.28f, 0.28f, 0.32f, 1.0f);
            float bw_p = 112.0f * s;
            float bh_p = 20.0f * s;
            float bx_p = rx + col_w - bw_p - 6.0f * s;
            draw_rounded_rect(bx_p, ry - 4.0f * s, bw_p, bh_p, 5.0f * s, 1.0f, 1.0f, 1.0f, 1.0f,
                              1.0f * s, 0.78f, 0.78f, 0.82f, 1.0f);
            draw_text_centered(bx_p, ry - 4.0f * s, bw_p, bh_p, f_sm * 0.92f, legend[i].second,
                               0.10f, 0.10f, 0.12f, 1.0f);
        }
        draw_text(list_x + 14.0f * s, leg_y + leg_h - 22.0f * s, f_hint,
                  "Updates in-game menu, HUD & tutorial button icons immediately.", 0.36f, 0.38f, 0.44f, 1.0f);
    } else if (m_tab == Tab::Misc) {
        float list_x = content_x + 10.0f * s;
        float list_w = content_w - 20.0f * s;
        float row_h = 46.0f * s;

        const bool on = m_settings.photo_mode_enabled;
        float ry = body_y + 8.0f * s;
        draw_rounded_rect(list_x, ry, list_w, row_h, 12.0f * s,
                          0.93f, 0.96f, 1.0f, 1.0f,
                          2.0f * s, 0.22f, 0.50f, 0.96f, 1.0f);
        draw_text(list_x + 16.0f * s, ry + (row_h - 8.0f * f_lbl) * 0.5f, f_lbl,
                  "Mode Photo (Clic Stick Droit) :", 0.10f, 0.10f, 0.12f, 1.0f);

        float pw = 110.0f * s;
        float ph = 30.0f * s;
        float pxx = list_x + list_w - pw - 14.0f * s;
        float pyy = ry + (row_h - ph) * 0.5f;
        draw_rounded_rect(pxx, pyy, pw, ph, ph * 0.5f,
                          on ? 0.90f : 0.98f, on ? 0.97f : 0.98f, on ? 0.92f : 0.99f, 1.0f,
                          1.6f * s,
                          on ? 0.18f : 0.78f, on ? 0.68f : 0.78f, on ? 0.36f : 0.80f, 1.0f);
        draw_text_centered(pxx, pyy, pw, ph, 1.50f * s, on ? "On" : "Off",
                           on ? 0.08f : 0.36f, on ? 0.46f : 0.36f, on ? 0.20f : 0.40f, 1.0f);
        m_hitboxes.push_back(HitBox{list_x, ry, list_w, row_h, 6, 0, 0});

        // Info card matching Controller tab style
        float info_y = ry + row_h + 18.0f * s;
        float info_h = 84.0f * s;
        draw_rounded_rect(list_x, info_y, list_w, info_h, 12.0f * s, 0.96f, 0.96f, 0.97f, 1.0f,
                          1.0f * s, 0.85f, 0.85f, 0.88f, 1.0f);
        draw_text(list_x + 16.0f * s, info_y + 16.0f * s, 1.45f * s,
                  "Mode Photo : cliquez sur le Stick Droit (R3) en jeu pour figer la scene.", 0.16f, 0.18f, 0.22f, 1.0f);
        draw_text(list_x + 16.0f * s, info_y + 46.0f * s, 1.45f * s,
                  "Camera libre, zoom, filtres couleur et flou d'arriere-plan (Bokeh).", 0.34f, 0.36f, 0.42f, 1.0f);
    }

    // Subtle status bar at very bottom inside white panel
    if (!m_status_msg.empty()) {
        draw_text(content_x + 4.0f * s, py + panel_h - 19.0f * s, 1.30f * s, m_status_msg,
                  0.16f, 0.42f, 0.82f, 1.0f);
    }

    // Render cleanly to default FB 0
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, win_w, win_h);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    glUseProgram(m_prog);
    flush_shapes(win_w, win_h);
    flush_text(win_w, win_h);
    glBindVertexArray(0);
}

void OverlayMenu::render_photo_hud(int win_w, int win_h, const PhotoHudState& st) {
    if (!m_prog || win_w <= 0 || win_h <= 0) return;
    if (!st.show_help && st.toast_msg.empty() && st.flash_alpha <= 0.001f) return;

    m_shape_verts.clear();
    m_text_verts.clear();
    float s = std::clamp(static_cast<float>(win_h) / 720.0f, 0.70f, 2.0f);

    if (st.flash_alpha > 0.001f) {
        draw_rect(0.0f, 0.0f, static_cast<float>(win_w), static_cast<float>(win_h),
                  1.0f, 1.0f, 1.0f, std::clamp(st.flash_alpha, 0.0f, 0.85f));
    }

    if (!st.toast_msg.empty()) {
        float tw = std::min(static_cast<float>(win_w) - 40.0f * s, 540.0f * s);
        float th = 36.0f * s;
        float tx = (static_cast<float>(win_w) - tw) * 0.5f;
        float ty = 20.0f * s;
        draw_rounded_rect(tx, ty, tw, th, th * 0.5f, 0.98f, 0.99f, 0.98f, 0.95f,
                          2.0f * s, 0.16f, 0.68f, 0.34f, 1.0f);
        draw_text_centered(tx, ty, tw, th, 1.50f * s, st.toast_msg, 0.08f, 0.46f, 0.20f, 1.0f);
    }

    if (st.show_help) {
        static const char* kFilterNames[9] = {
            "Normal", "Eclatant", "Chaud", "Froid", "Sepia",
            "Noir & Blanc", "Pastel", "Neon", "Vintage"
        };
        static const char* kBlurNames[5] = {"Off", "25%", "50%", "75%", "100%"};

        // Unified light rounded card on the right side (matching Settings Modal design)
        constexpr int kRows = 6;
        float panel_w = std::min(static_cast<float>(win_w) * 0.34f, 385.0f * s);
        float top_h = 40.0f * s;
        float row_h = 34.0f * s;
        float row_gap = 5.0f * s;
        float body_pad = 12.0f * s;
        float panel_h = top_h + body_pad * 2.0f + kRows * row_h + (kRows - 1) * row_gap + 6.0f * s;
        float px = static_cast<float>(win_w) - panel_w - 16.0f * s;
        float py = 18.0f * s;
        float outer_r = 18.0f * s;

        // Outer grey shell (#D8D8D8) + white inner card (#FCFCFD)
        draw_rounded_rect(px, py, panel_w, panel_h, outer_r, 0.84f, 0.84f, 0.84f, 0.94f,
                          1.8f * s, 0.74f, 0.74f, 0.76f, 0.98f);
        draw_rounded_rect(px + 3.0f * s, py + top_h, panel_w - 6.0f * s, panel_h - top_h - 3.0f * s,
                          14.0f * s, 0.98f, 0.98f, 0.99f, 0.93f);

        // Top header pill
        float pill_w = 136.0f * s;
        float pill_h = 26.0f * s;
        draw_rounded_rect(px + 12.0f * s, py + (top_h - pill_h) * 0.5f, pill_w, pill_h, pill_h * 0.5f,
                          1.0f, 1.0f, 1.0f, 1.0f, 1.8f * s, 0.22f, 0.50f, 0.96f, 1.0f);
        draw_text_centered(px + 12.0f * s, py + (top_h - pill_h) * 0.5f, pill_w, pill_h, 1.40f * s,
                           "Mode Photo", 0.08f, 0.08f, 0.12f, 1.0f);
        draw_text(px + panel_w - 134.0f * s, py + (top_h - 8.0f * 1.15f * s) * 0.5f, 1.15f * s,
                  "Croix: Reglages", 0.32f, 0.34f, 0.40f, 1.0f);

        char val_zoom[24], val_roll[24], val_focus[24];
        std::snprintf(val_zoom, sizeof(val_zoom), "%.2fx", st.fov_scale);
        std::snprintf(val_roll, sizeof(val_roll), "%+.0f deg", st.roll_deg);
        if (st.focus_level <= 0) std::snprintf(val_focus, sizeof(val_focus), "Auto");
        else std::snprintf(val_focus, sizeof(val_focus), "Dist %d", st.focus_level);

        const char* labels[kRows] = {
            "Zoom (FOV)",
            "Inclinaison",
            "Filtre Couleur",
            "Flou Arriere",
            "Mise au Point",
            "HUD du Jeu"
        };
        std::string values[kRows] = {
            val_zoom,
            val_roll,
            kFilterNames[std::clamp(st.filter_mode, 0, 8)],
            kBlurNames[std::clamp(st.blur_level, 0, 4)],
            val_focus,
            st.hide_hud ? "Masque" : "Visible"
        };

        float rx = px + body_pad;
        float rw = panel_w - body_pad * 2.0f;
        float ry0 = py + top_h + body_pad;
        float val_pill_w = 138.0f * s;
        float val_pill_h = row_h - 6.0f * s;

        for (int i = 0; i < kRows; ++i) {
            float ry = ry0 + static_cast<float>(i) * (row_h + row_gap);
            bool sel = (st.selected_row == i);
            if (sel) {
                draw_rounded_rect(rx, ry, rw, row_h, 10.0f * s, 0.93f, 0.96f, 1.0f, 0.98f,
                                  1.8f * s, 0.22f, 0.50f, 0.96f, 1.0f);
            } else {
                draw_rounded_rect(rx, ry, rw, row_h, 10.0f * s, 0.96f, 0.96f, 0.97f, 0.90f,
                                  1.0f * s, 0.86f, 0.86f, 0.88f, 0.95f);
            }
            draw_text(rx + 12.0f * s, ry + (row_h - 8.0f * 1.32f * s) * 0.5f, 1.32f * s, labels[i],
                      sel ? 0.08f : 0.20f, sel ? 0.16f : 0.22f, sel ? 0.36f : 0.26f, 1.0f);

            float vpx = rx + rw - val_pill_w - 6.0f * s;
            float vpy = ry + 3.0f * s;
            draw_rounded_rect(vpx, vpy, val_pill_w, val_pill_h, val_pill_h * 0.5f,
                              1.0f, 1.0f, 1.0f, 0.98f,
                              sel ? 1.5f * s : 1.0f * s,
                              sel ? 0.22f : 0.80f, sel ? 0.50f : 0.80f, sel ? 0.96f : 0.82f, 1.0f);
            std::string vtxt = sel ? ("< " + values[i] + " >") : values[i];
            draw_text_centered(vpx, vpy, val_pill_w, val_pill_h, 1.24f * s, vtxt,
                               sel ? 0.14f : 0.26f, sel ? 0.38f : 0.28f, sel ? 0.84f : 0.32f, 1.0f);
        }

        // Unified light bottom controls bar
        float bar_w = static_cast<float>(win_w) - 32.0f * s;
        float bar_h = 34.0f * s;
        float bx = 16.0f * s;
        float by = static_cast<float>(win_h) - bar_h - 12.0f * s;
        draw_rounded_rect(bx, by, bar_w, bar_h, bar_h * 0.5f, 0.97f, 0.97f, 0.98f, 0.92f,
                          1.5f * s, 0.76f, 0.76f, 0.78f, 0.98f);
        draw_text_centered(bx, by, bar_w, bar_h, 1.25f * s,
                           "Stick G: Deplacer   Stick D: Camera   L/R: Hauteur   [A] Photo   [X] UI   [+] Reset   [B] Quitter",
                           0.14f, 0.16f, 0.22f, 1.0f);
    }

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, win_w, win_h);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    glUseProgram(m_prog);
    flush_shapes(win_w, win_h);
    flush_text(win_w, win_h);
    glBindVertexArray(0);
}

OverlaySettings OverlayMenu::load_config_file(const std::string& path) {
    OverlaySettings s;
    std::ifstream f(path);
    if (!f) return s;
    std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    auto get_num = [&](const std::string& key, double def) -> double {
        auto pos = content.find("\"" + key + "\"");
        if (pos == std::string::npos) return def;
        pos = content.find(':', pos);
        if (pos == std::string::npos) return def;
        try { return std::stod(content.substr(pos + 1)); } catch (...) { return def; }
    };
    auto get_bool = [&](const std::string& key, bool def) -> bool {
        auto pos = content.find("\"" + key + "\"");
        if (pos == std::string::npos) return def;
        pos = content.find(':', pos);
        if (pos == std::string::npos) return def;
        auto sub = content.substr(pos + 1, 16);
        if (sub.find("true") != std::string::npos) return true;
        if (sub.find("false") != std::string::npos) return false;
        return def;
    };
    auto get_str = [&](const std::string& key, const std::string& def) -> std::string {
        auto pos = content.find("\"" + key + "\"");
        if (pos == std::string::npos) return def;
        pos = content.find(':', pos);
        if (pos == std::string::npos) return def;
        auto q1 = content.find('"', pos + 1);
        if (q1 == std::string::npos) return def;
        auto q2 = content.find('"', q1 + 1);
        if (q2 == std::string::npos) return def;
        return content.substr(q1 + 1, q2 - q1 - 1);
    };
    s.render_scale = static_cast<float>(get_num("render_scale", s.render_scale));
    if (s.render_scale < 1.0f || s.render_scale > 4.0f) s.render_scale = 2.0f;
    s.win_width  = static_cast<uint32_t>(get_num("width", s.win_width));
    s.win_height = static_cast<uint32_t>(get_num("height", s.win_height));
    s.fullscreen = get_bool("fullscreen", s.fullscreen);
    s.fps_limit  = static_cast<uint32_t>(get_num("fps_limit", s.fps_limit));
    s.vsync      = get_bool("vsync", s.vsync);
    s.aa_mode    = static_cast<uint32_t>(get_num("aa_mode", s.aa_mode)) % kNumAaModes;
    s.show_fps   = get_bool("show_fps", s.show_fps);
    s.ov_fps      = get_bool("ov_fps", s.ov_fps);
    s.ov_gpu_temp = get_bool("ov_gpu_temp", s.ov_gpu_temp);
    s.ov_cpu_temp = get_bool("ov_cpu_temp", s.ov_cpu_temp);
    s.ov_cpu_pct  = get_bool("ov_cpu_pct", s.ov_cpu_pct);
    s.ov_gpu_pct  = get_bool("ov_gpu_pct", s.ov_gpu_pct);
    s.controller_layout = static_cast<uint32_t>(get_num("controller_layout", s.controller_layout)) % 4u;
    s.swap_ab     = get_bool("swap_ab", s.swap_ab);
    s.cpu_boost   = get_bool("cpu_boost", s.cpu_boost);
    s.photo_mode_enabled = get_bool("photo_mode_enabled", s.photo_mode_enabled);
    s.active_save = get_str("active_save", s.active_save);
    if (s.active_save.empty()) s.active_save = "Save 1";
    return s;
}

void OverlayMenu::save_config_file(const OverlaySettings& s, const std::string& path) {
    std::ofstream f(path);
    if (!f) return;
    f << "{\n"
      << "  \"render_scale\": " << s.render_scale << ",\n"
      << "  \"width\": " << s.win_width << ",\n"
      << "  \"height\": " << s.win_height << ",\n"
      << "  \"fullscreen\": " << (s.fullscreen ? "true" : "false") << ",\n"
      << "  \"fps_limit\": " << s.fps_limit << ",\n"
      << "  \"vsync\": " << (s.vsync ? "true" : "false") << ",\n"
      << "  \"aa_mode\": " << s.aa_mode << ",\n"
      << "  \"show_fps\": " << (s.show_fps ? "true" : "false") << ",\n"
      << "  \"ov_fps\": " << (s.ov_fps ? "true" : "false") << ",\n"
      << "  \"ov_gpu_temp\": " << (s.ov_gpu_temp ? "true" : "false") << ",\n"
      << "  \"ov_cpu_temp\": " << (s.ov_cpu_temp ? "true" : "false") << ",\n"
      << "  \"ov_cpu_pct\": " << (s.ov_cpu_pct ? "true" : "false") << ",\n"
      << "  \"ov_gpu_pct\": " << (s.ov_gpu_pct ? "true" : "false") << ",\n"
      << "  \"controller_layout\": " << (s.controller_layout % 4u) << ",\n"
      << "  \"swap_ab\": " << (s.swap_ab ? "true" : "false") << ",\n"
      << "  \"cpu_boost\": " << (s.cpu_boost ? "true" : "false") << ",\n"
      << "  \"photo_mode_enabled\": " << (s.photo_mode_enabled ? "true" : "false") << ",\n"
      << "  \"active_save\": \"" << s.active_save << "\"\n"
      << "}\n";
}
