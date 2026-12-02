#include "gpu/overlay_menu.h"
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>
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

static const float kScales[] = {1.0f, 1.5f, 2.0f, 3.0f, 4.0f};
static const uint32_t kResW[] = {960, 1280, 1600, 1920, 2560, 3840};
static const uint32_t kResH[] = {544, 720,  900,  1080, 1440, 2160};
static const uint32_t kFps[]  = {30, 60, 120, 0};

static constexpr int kMenuItemCount = 14;

void OverlayMenu::init_gl() {
    if (m_prog != 0) return;

    const char* vs_src = R"(
        #version 330 core
        layout(location = 0) in vec2 aPos;
        layout(location = 1) in vec2 aUV;
        layout(location = 2) in vec4 aCol;
        out vec2 vUV;
        out vec4 vCol;
        uniform vec2 uScreen;
        void main() {
            vec2 ndc = (aPos / uScreen) * 2.0 - 1.0;
            ndc.y = -ndc.y;
            gl_Position = vec4(ndc, 0.0, 1.0);
            vUV = aUV;
            vCol = aCol;
        }
    )";
    const char* fs_src = R"(
        #version 330 core
        in vec2 vUV;
        in vec4 vCol;
        out vec4 FragColor;
        uniform int uUseTex;
        uniform sampler2D uTex;
        void main() {
            if (uUseTex != 0) {
                float a = texture(uTex, vUV).a;
                if (a < 0.1) discard;
                FragColor = vec4(vCol.rgb, vCol.a * a);
            } else {
                FragColor = vCol;
            }
        }
    )";

    auto compile = [](GLenum type, const char* src) -> GLuint {
        GLuint s = glCreateShader(type);
        glShaderSource(s, 1, &src, nullptr);
        glCompileShader(s);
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

    m_loc_screen  = glGetUniformLocation(m_prog, "uScreen");
    m_loc_use_tex = glGetUniformLocation(m_prog, "uUseTex");
    m_loc_tex     = glGetUniformLocation(m_prog, "uTex");

    glGenVertexArrays(1, &m_vao);
    glGenBuffers(1, &m_vbo);
    glBindVertexArray(m_vao);
    glBindBuffer(GL_ARRAY_BUFFER, m_vbo);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(QuadVert), (void*)offsetof(QuadVert, x));
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(QuadVert), (void*)offsetof(QuadVert, u));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(QuadVert), (void*)offsetof(QuadVert, r));
    glEnableVertexAttribArray(2);
    glBindVertexArray(0);

    // Build 128x64 RGBA8 font atlas (16x8 grid of 8x8 glyphs)
    std::vector<uint8_t> atlas(128 * 64 * 4, 0);
    for (int g = 0; g < 95; ++g) {
        int gx = (g % 16) * 8;
        int gy = (g / 16) * 8;
        for (int row = 0; row < 8; ++row) {
            uint8_t bits = kFont8x8[g][row];
            for (int col = 0; col < 8; ++col) {
                if (bits & (1u << col)) {
                    size_t idx = ((gy + row) * 128 + (gx + col)) * 4;
                    atlas[idx + 0] = 255;
                    atlas[idx + 1] = 255;
                    atlas[idx + 2] = 255;
                    atlas[idx + 3] = 255;
                }
            }
        }
    }
    glGenTextures(1, &m_font_tex);
    glBindTexture(GL_TEXTURE_2D, m_font_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 128, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, atlas.data());
}

void OverlayMenu::shutdown_gl() {
    if (m_font_tex) { glDeleteTextures(1, &m_font_tex); m_font_tex = 0; }
    if (m_vbo) { glDeleteBuffers(1, &m_vbo); m_vbo = 0; }
    if (m_vao) { glDeleteVertexArrays(1, &m_vao); m_vao = 0; }
    if (m_prog) { glDeleteProgram(m_prog); m_prog = 0; }
}

void OverlayMenu::set_settings(const OverlaySettings& s) {
    m_settings = s;
}

void OverlayMenu::toggle() {
    if (m_open) {
        close();
    } else {
        m_open = true;
        m_confirm_reset = false;
        m_status_msg.clear();
        refresh_backups();
        refresh_mods();
    }
}

void OverlayMenu::refresh_mods() {
    ModManager::instance().scan_and_load("mods");
    m_mods = ModManager::instance().list_mods();
    if (m_mod_idx >= static_cast<int>(m_mods.size())) m_mod_idx = 0;
}

void OverlayMenu::close() {
    if (!m_open) return;
    m_open = false;
    m_confirm_reset = false;
    save_config_file(m_settings);
}

void OverlayMenu::refresh_backups() {
    m_backups.clear();
    std::error_code ec;
    fs::create_directories("savedata_backups", ec);
    for (const auto& entry : fs::directory_iterator("savedata_backups", ec)) {
        if (entry.is_directory()) {
            m_backups.push_back(entry.path().filename().string());
        }
    }
    std::sort(m_backups.begin(), m_backups.end(), std::greater<std::string>());
    if (m_backup_idx >= static_cast<int>(m_backups.size())) m_backup_idx = 0;

    // Active save summary
    int nfiles = 0;
    uintmax_t total_b = 0;
    if (fs::exists("savedata", ec)) {
        for (const auto& e : fs::recursive_directory_iterator("savedata", ec)) {
            if (e.is_regular_file()) {
                nfiles++;
                total_b += e.file_size(ec);
            }
        }
    }
    if (nfiles == 0) {
        m_active_save_info = "Aucune sauvegarde active";
    } else {
        std::ostringstream oss;
        oss << nfiles << " fichier(s) (" << (total_b / 1024) << " Ko)";
        m_active_save_info = oss.str();
    }
}

void OverlayMenu::create_backup() {
    std::error_code ec;
    if (!fs::exists("savedata", ec) || fs::is_empty("savedata", ec)) {
        m_status_msg = "Aucune sauvegarde active a copier.";
        return;
    }
    fs::create_directories("savedata_backups", ec);
    auto t = std::time(nullptr);
    std::tm tm_buf{};
    localtime_r(&t, &tm_buf);
    char name[64];
    std::snprintf(name, sizeof(name), "backup_%04d-%02d-%02d_%02d-%02d-%02d",
                  tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
                  tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec);
    fs::path dst = fs::path("savedata_backups") / name;
    fs::copy("savedata", dst, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    if (!ec) {
        m_status_msg = std::string("Backup cree: ") + name;
        refresh_backups();
        m_backup_idx = 0;
    } else {
        m_status_msg = "Erreur creation backup.";
    }
}

void OverlayMenu::restore_selected_backup() {
    if (m_backups.empty() || m_backup_idx < 0 || m_backup_idx >= static_cast<int>(m_backups.size())) {
        m_status_msg = "Aucun backup selectionne.";
        return;
    }
    std::error_code ec;
    fs::path src = fs::path("savedata_backups") / m_backups[m_backup_idx];
    fs::remove_all("savedata", ec);
    fs::copy(src, "savedata", fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    if (!ec) {
        m_status_msg = "Restaure: " + m_backups[m_backup_idx];
        refresh_backups();
    } else {
        m_status_msg = "Erreur restauration backup.";
    }
}

void OverlayMenu::delete_selected_backup() {
    if (m_backups.empty() || m_backup_idx < 0 || m_backup_idx >= static_cast<int>(m_backups.size())) {
        m_status_msg = "Aucun backup a supprimer.";
        return;
    }
    std::error_code ec;
    std::string del_name = m_backups[m_backup_idx];
    fs::remove_all(fs::path("savedata_backups") / del_name, ec);
    m_status_msg = "Supprime: " + del_name;
    refresh_backups();
}

void OverlayMenu::reset_savedata() {
    if (!m_confirm_reset) {
        m_confirm_reset = true;
        m_status_msg = "Appuyez encore sur Confirmer pour effacer savedata/ !";
        return;
    }
    std::error_code ec;
    fs::remove_all("savedata", ec);
    fs::create_directories("savedata", ec);
    m_confirm_reset = false;
    m_status_msg = "Sauvegarde active reinitialisee.";
    refresh_backups();
}

void OverlayMenu::handle_input(bool up, bool down, bool left, bool right, bool confirm, bool cancel) {
    if (!m_open) return;
    if (cancel) {
        close();
        return;
    }
    if (up) {
        m_selected = (m_selected + kMenuItemCount - 1) % kMenuItemCount;
        m_confirm_reset = false;
    }
    if (down) {
        m_selected = (m_selected + 1) % kMenuItemCount;
        m_confirm_reset = false;
    }

    int dir = (right ? 1 : 0) - (left ? 1 : 0);

    switch (m_selected) {
        case 0: { // Internal Render Scale
            if (dir != 0 || confirm) {
                int step = (dir != 0) ? dir : 1;
                int idx = 2;
                for (int i = 0; i < 5; ++i) {
                    if (std::abs(m_settings.render_scale - kScales[i]) < 0.05f) { idx = i; break; }
                }
                idx = (idx + step + 5) % 5;
                m_settings.render_scale = kScales[idx];
                if (m_cbs.on_render_scale) m_cbs.on_render_scale(m_settings.render_scale);
                save_config_file(m_settings);
                m_status_msg = "Resolution interne mise a jour !";
            }
            break;
        }
        case 1: { // Window Resolution
            if (dir != 0 || confirm) {
                int step = (dir != 0) ? dir : 1;
                int idx = 1;
                for (int i = 0; i < 6; ++i) {
                    if (m_settings.win_width == kResW[i] && m_settings.win_height == kResH[i]) { idx = i; break; }
                }
                idx = (idx + step + 6) % 6;
                m_settings.win_width = kResW[idx];
                m_settings.win_height = kResH[idx];
                if (m_cbs.on_window_res) m_cbs.on_window_res(m_settings.win_width, m_settings.win_height);
                save_config_file(m_settings);
                m_status_msg = "Resolution fenetre mise a jour.";
            }
            break;
        }
        case 2: { // Fullscreen
            if (dir != 0 || confirm) {
                m_settings.fullscreen = !m_settings.fullscreen;
                if (m_cbs.on_fullscreen) m_cbs.on_fullscreen(m_settings.fullscreen);
                save_config_file(m_settings);
                m_status_msg = m_settings.fullscreen ? "Mode Plein ecran active." : "Mode Fenetre active.";
            }
            break;
        }
        case 3: { // Framerate
            if (dir != 0 || confirm) {
                int step = (dir != 0) ? dir : 1;
                int idx = 1;
                for (int i = 0; i < 4; ++i) {
                    if (m_settings.fps_limit == kFps[i]) { idx = i; break; }
                }
                idx = (idx + step + 4) % 4;
                m_settings.fps_limit = kFps[idx];
                if (m_cbs.on_fps_limit) m_cbs.on_fps_limit(m_settings.fps_limit);
                save_config_file(m_settings);
                m_status_msg = "Framerate cible mis a jour.";
            }
            break;
        }
        case 4: { // VSync
            if (dir != 0 || confirm) {
                m_settings.vsync = !m_settings.vsync;
                if (m_cbs.on_vsync) m_cbs.on_vsync(m_settings.vsync);
                save_config_file(m_settings);
                m_status_msg = m_settings.vsync ? "VSync activee." : "VSync desactivee.";
            }
            break;
        }
        case 5: { // Performances (FPS HUD)
            if (dir != 0 || confirm) {
                m_settings.show_fps = !m_settings.show_fps;
                save_config_file(m_settings);
                m_status_msg = m_settings.show_fps ? "Overlay Performances (FPS) active." : "Overlay Performances (FPS) desactive.";
            }
            break;
        }
        case 6: { // Select / Toggle Mod (rePatch)
            if (dir != 0 && !m_mods.empty()) {
                int n = static_cast<int>(m_mods.size());
                m_mod_idx = (m_mod_idx + dir + n) % n;
            } else if (confirm) {
                if (m_mods.empty()) {
                    refresh_mods();
                    m_status_msg = m_mods.empty() ? "Placez vos mods dans le dossier mods/." : "Liste des mods actualisee.";
                } else {
                    bool now_on = ModManager::instance().toggle_mod(m_mods[m_mod_idx].name);
                    m_mods[m_mod_idx].enabled = now_on;
                    m_status_msg = m_mods[m_mod_idx].name + (now_on ? " ACTIVE (changez de zone pour charger)." : " DESACTIVE.");
                }
            }
            break;
        }
        case 7: { // Toggle selected mod or rescan mods/
            if (dir != 0 || confirm) {
                if (m_mods.empty()) {
                    refresh_mods();
                    m_status_msg = m_mods.empty() ? "Aucun mod trouve dans mods/." : "Liste des mods actualisee !";
                } else {
                    bool now_on = ModManager::instance().toggle_mod(m_mods[m_mod_idx].name);
                    m_mods[m_mod_idx].enabled = now_on;
                    m_status_msg = m_mods[m_mod_idx].name + (now_on ? " ACTIVE (changez de zone pour charger)." : " DESACTIVE.");
                }
            }
            break;
        }
        case 8: { // Create Backup
            if (confirm) create_backup();
            break;
        }
        case 9: { // Select Backup
            if (dir != 0 && !m_backups.empty()) {
                int n = static_cast<int>(m_backups.size());
                m_backup_idx = (m_backup_idx + dir + n) % n;
            }
            break;
        }
        case 10: { // Restore Backup
            if (confirm) restore_selected_backup();
            break;
        }
        case 11: { // Delete Backup
            if (confirm) delete_selected_backup();
            break;
        }
        case 12: { // Reset Save
            if (confirm) reset_savedata();
            break;
        }
        case 13: { // Close Menu
            if (confirm) close();
            break;
        }
    }
}

void OverlayMenu::draw_rect(float x, float y, float w, float h, float r, float g, float b, float a) {
    QuadVert v0{x,     y,     0, 0, r, g, b, a};
    QuadVert v1{x + w, y,     0, 0, r, g, b, a};
    QuadVert v2{x + w, y + h, 0, 0, r, g, b, a};
    QuadVert v3{x,     y + h, 0, 0, r, g, b, a};
    m_solid_verts.push_back(v0); m_solid_verts.push_back(v1); m_solid_verts.push_back(v2);
    m_solid_verts.push_back(v0); m_solid_verts.push_back(v2); m_solid_verts.push_back(v3);
}

void OverlayMenu::draw_text(float x, float y, float scale, const std::string& text, float r, float g, float b, float a) {
    float cx = x;
    const float gw = 8.0f * scale;
    const float gh = 8.0f * scale;
    for (unsigned char ch : text) {
        if (ch < 32 || ch > 126) ch = '?';
        int gi = ch - 32;
        float u0 = static_cast<float>((gi % 16) * 8) / 128.0f;
        float v0 = static_cast<float>((gi / 16) * 8) / 64.0f;
        float u1 = u0 + 8.0f / 128.0f;
        float v1 = v0 + 8.0f / 64.0f;
        QuadVert q0{cx,      y,      u0, v0, r, g, b, a};
        QuadVert q1{cx + gw, y,      u1, v0, r, g, b, a};
        QuadVert q2{cx + gw, y + gh, u1, v1, r, g, b, a};
        QuadVert q3{cx,      y + gh, u0, v1, r, g, b, a};
        m_text_verts.push_back(q0); m_text_verts.push_back(q1); m_text_verts.push_back(q2);
        m_text_verts.push_back(q0); m_text_verts.push_back(q2); m_text_verts.push_back(q3);
        cx += gw;
    }
}

void OverlayMenu::flush_quads(int win_w, int win_h, bool use_font_tex) {
    const auto& verts = use_font_tex ? m_text_verts : m_solid_verts;
    if (verts.empty()) return;
    glUniform2f(m_loc_screen, static_cast<float>(win_w), static_cast<float>(win_h));
    glUniform1i(m_loc_use_tex, use_font_tex ? 1 : 0);
    if (use_font_tex) {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, m_font_tex);
        glUniform1i(m_loc_tex, 0);
    }
    glBindVertexArray(m_vao);
    glBindBuffer(GL_ARRAY_BUFFER, m_vbo);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(verts.size() * sizeof(QuadVert)), verts.data(), GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(verts.size()));
}

void OverlayMenu::render(int win_w, int win_h, uint32_t current_fps) {
    if ((!m_open && !m_settings.show_fps) || m_prog == 0 || win_w <= 0 || win_h <= 0) return;

    m_solid_verts.clear();
    m_text_verts.clear();

    // Scale UI cleanly for any window resolution (720p, 1080p, 4K, Switch handheld 720p)
    float ui_scale = std::clamp(static_cast<float>(win_h) / 544.0f, 1.0f, 3.0f);
    float font_sz = std::max(1.5f, std::floor(ui_scale * 1.6f));

    if (!m_open) {
        // Compact Performances HUD overlay in top-left corner
        int rw = static_cast<int>(960.0f * m_settings.render_scale + 0.5f);
        int rh = static_cast<int>(544.0f * m_settings.render_scale + 0.5f);
        char hud_buf[64];
        std::snprintf(hud_buf, sizeof(hud_buf), "%u FPS  |  %dx%d", current_fps, rw, rh);
        std::string hud_txt(hud_buf);
        float pad_x = 10.0f * ui_scale;
        float pad_y = 6.0f * ui_scale;
        float text_w = static_cast<float>(hud_txt.size()) * 8.0f * font_sz;
        float text_h = 8.0f * font_sz;
        float bx = 12.0f * ui_scale;
        float by = 12.0f * ui_scale;
        float bw = text_w + pad_x * 2.0f;
        float bh = text_h + pad_y * 2.0f;
        draw_rect(bx - 2.0f, by - 2.0f, bw + 4.0f, bh + 4.0f, 0.20f, 0.65f, 1.0f, 0.78f);
        draw_rect(bx, by, bw, bh, 0.04f, 0.06f, 0.11f, 0.80f);
        float fr = (current_fps >= 55) ? 0.35f : (current_fps >= 30 ? 1.0f : 1.0f);
        float fg = (current_fps >= 55) ? 1.0f  : (current_fps >= 30 ? 0.88f : 0.32f);
        float fb = (current_fps >= 55) ? 0.45f : (current_fps >= 30 ? 0.25f : 0.32f);
        draw_text(bx + pad_x, by + pad_y, font_sz, hud_txt, fr, fg, fb, 1.0f);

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
        flush_quads(win_w, win_h, false);
        flush_quads(win_w, win_h, true);
        glBindVertexArray(0);
        return;
    }

    float panel_w = std::min(static_cast<float>(win_w) * 0.90f, 680.0f * ui_scale);
    float panel_h = std::min(static_cast<float>(win_h) * 0.94f, 476.0f * ui_scale);
    float px = (win_w - panel_w) * 0.5f;
    float py = (win_h - panel_h) * 0.5f;

    // Dim full screen + main panel + gold/blue border
    draw_rect(0, 0, static_cast<float>(win_w), static_cast<float>(win_h), 0.0f, 0.0f, 0.05f, 0.58f);
    draw_rect(px - 3, py - 3, panel_w + 6, panel_h + 6, 0.20f, 0.65f, 1.0f, 0.92f);
    draw_rect(px, py, panel_w, panel_h, 0.06f, 0.08f, 0.14f, 0.94f);
    draw_rect(px, py, panel_w, 38.0f * ui_scale, 0.09f, 0.16f, 0.30f, 0.96f);

    // Header
    std::ostringstream hdr;
    hdr << "SENRAN KAGURA EV  -  MENU SYSTEME   [" << current_fps << " FPS]";
    draw_text(px + 16 * ui_scale, py + 11 * ui_scale, font_sz, hdr.str(), 1.0f, 0.88f, 0.25f, 1.0f);

    // Format option values
    char scale_buf[64];
    int rw = static_cast<int>(960.0f * m_settings.render_scale + 0.5f);
    int rh = static_cast<int>(544.0f * m_settings.render_scale + 0.5f);
    std::snprintf(scale_buf, sizeof(scale_buf), "< %.1fx (%dx%d) >", m_settings.render_scale, rw, rh);

    char res_buf[64];
    std::snprintf(res_buf, sizeof(res_buf), "< %ux%u >", m_settings.win_width, m_settings.win_height);

    std::string fs_str = m_settings.fullscreen ? "< Plein ecran >" : "< Fenetre >";
    std::string fps_str = (m_settings.fps_limit == 0)
                              ? "< Illimite >"
                              : ("< " + std::to_string(m_settings.fps_limit) + " FPS >");
    std::string vs_str = m_settings.vsync ? "< Active >" : "< Desactive >";
    std::string perf_str = m_settings.show_fps ? "< Active >" : "< Desactive >";
    std::string mod_name_str = "(aucun mod dans mods/)";
    std::string mod_state_str = "[Actualiser mods/]";
    if (!m_mods.empty() && m_mod_idx >= 0 && m_mod_idx < static_cast<int>(m_mods.size())) {
        std::string mn = m_mods[m_mod_idx].name;
        if (mn.size() > 24) mn = mn.substr(0, 21) + "...";
        mod_name_str = "< " + mn + " >";
        mod_state_str = m_mods[m_mod_idx].enabled
                            ? ("< ACTIVE (" + std::to_string(m_mods[m_mod_idx].file_count) + " fich.) >")
                            : ("< DESACTIVE (" + std::to_string(m_mods[m_mod_idx].file_count) + " fich.) >");
    }
    std::string bk_str = m_backups.empty() ? "(aucun backup)" : ("< " + m_backups[m_backup_idx] + " >");

    const std::pair<std::string, std::string> items[kMenuItemCount] = {
        {"Resolution interne (3D)", scale_buf},
        {"Resolution fenetre",      res_buf},
        {"Mode affichage",          fs_str},
        {"Framerate cible",         fps_str},
        {"VSync",                   vs_str},
        {"Performances (FPS)",      perf_str},
        {"[Mods] Mod (rePatch)",    mod_name_str},
        {"[Mods] Etat du mod",      mod_state_str},
        {"[Save] Creer un backup",  m_active_save_info},
        {"[Save] Backup choisi",    bk_str},
        {"[Save] Restaurer backup", m_backups.empty() ? "-" : "[Confirmer]"},
        {"[Save] Supprimer backup", m_backups.empty() ? "-" : "[Confirmer]"},
        {"[Save] Reinitialiser",    m_confirm_reset ? "CONFIRMER EFFACEMENT ?" : "[Confirmer]"},
        {"Fermer le menu",          "[Retour / F1]"},
    };

    float row_h = 24.0f * ui_scale;
    float start_y = py + 46.0f * ui_scale;
    for (int i = 0; i < kMenuItemCount; ++i) {
        float ry = start_y + i * row_h;
        bool sel = (i == m_selected);
        if (sel) {
            draw_rect(px + 10 * ui_scale, ry - 2 * ui_scale, panel_w - 20 * ui_scale, row_h - 2 * ui_scale,
                      0.18f, 0.45f, 0.85f, 0.85f);
        } else if (i == 6 || i == 8) {
            draw_rect(px + 14 * ui_scale, ry - 3 * ui_scale, panel_w - 28 * ui_scale, 1.5f, 0.3f, 0.5f, 0.8f, 0.4f);
        }
        float cr = sel ? 1.0f : 0.86f;
        float cg = sel ? 0.96f : 0.90f;
        float cb = sel ? 0.40f : 0.96f;
        std::string label = (sel ? "> " : "  ") + items[i].first;
        draw_text(px + 16 * ui_scale, ry + 4 * ui_scale, font_sz, label, cr, cg, cb, 1.0f);
        draw_text(px + panel_w * 0.52f, ry + 4 * ui_scale, font_sz, items[i].second,
                  sel ? 1.0f : 0.72f, sel ? 1.0f : 0.85f, sel ? 1.0f : 1.0f, 1.0f);
    }

    // Status message + Controls footer
    float foot_y = py + panel_h - 48.0f * ui_scale;
    if (!m_status_msg.empty()) {
        draw_text(px + 16 * ui_scale, foot_y, font_sz * 0.92f, m_status_msg, 0.45f, 1.0f, 0.55f, 1.0f);
    }
    draw_text(px + 16 * ui_scale, foot_y + 20.0f * ui_scale, font_sz * 0.85f,
              "D-Pad/Stick: Naviguer | Gauche/Droite: Modifier | A/K: Valider | B/F1/L+R+Start: Fermer",
              0.70f, 0.78f, 0.90f, 0.95f);

    // Save/set minimal GL state and render directly to default FB 0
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
    flush_quads(win_w, win_h, false);
    flush_quads(win_w, win_h, true);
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
    s.render_scale = static_cast<float>(get_num("render_scale", s.render_scale));
    if (s.render_scale < 1.0f || s.render_scale > 4.0f) s.render_scale = 2.0f;
    s.win_width  = static_cast<uint32_t>(get_num("width", s.win_width));
    s.win_height = static_cast<uint32_t>(get_num("height", s.win_height));
    s.fullscreen = get_bool("fullscreen", s.fullscreen);
    s.fps_limit  = static_cast<uint32_t>(get_num("fps_limit", s.fps_limit));
    s.vsync      = get_bool("vsync", s.vsync);
    s.show_fps   = get_bool("show_fps", s.show_fps);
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
      << "  \"show_fps\": " << (s.show_fps ? "true" : "false") << "\n"
      << "}\n";
}
