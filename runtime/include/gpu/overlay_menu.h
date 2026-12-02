#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <functional>
#include "hle/mod_manager.h"

struct OverlaySettings {
    float render_scale = 2.0f;    // 1.0, 1.5, 2.0, 3.0, 4.0
    uint32_t win_width = 1280;
    uint32_t win_height = 720;
    bool fullscreen = false;
    uint32_t fps_limit = 60;      // 30, 60, 120, 0 (unlimited)
    bool vsync = true;
    bool show_fps = false;        // Performances HUD overlay (FPS + internal res)
};

struct OverlayCallbacks {
    std::function<void(float)> on_render_scale;
    std::function<void(uint32_t, uint32_t)> on_window_res;
    std::function<void(bool)> on_fullscreen;
    std::function<void(uint32_t)> on_fps_limit;
    std::function<void(bool)> on_vsync;
};

class OverlayMenu {
public:
    void init_gl();
    void shutdown_gl();

    void set_settings(const OverlaySettings& s);
    const OverlaySettings& settings() const { return m_settings; }
    void set_callbacks(OverlayCallbacks cbs) { m_cbs = std::move(cbs); }

    bool is_open() const { return m_open; }
    void toggle();
    void close();

    // Feed edge-triggered navigation inputs (from gamepad + keyboard)
    void handle_input(bool up, bool down, bool left, bool right, bool confirm, bool cancel);

    // Render crisp overlay directly on default FB 0 (called from GPURenderer::swap_buffers)
    void render(int win_w, int win_h, uint32_t current_fps);

    // Persist/load sk_config.json
    static OverlaySettings load_config_file(const std::string& path = "sk_config.json");
    static void save_config_file(const OverlaySettings& s, const std::string& path = "sk_config.json");

private:
    void refresh_backups();
    void refresh_mods();
    void create_backup();
    void restore_selected_backup();
    void delete_selected_backup();
    void reset_savedata();

    void draw_rect(float x, float y, float w, float h, float r, float g, float b, float a);
    void draw_text(float x, float y, float scale, const std::string& text, float r, float g, float b, float a);
    void flush_quads(int win_w, int win_h, bool use_font_tex);

    OverlaySettings m_settings;
    OverlayCallbacks m_cbs;
    bool m_open = false;
    int m_selected = 0;
    bool m_confirm_reset = false;
    std::string m_status_msg;

    std::vector<std::string> m_backups;
    int m_backup_idx = 0;
    std::string m_active_save_info;

    std::vector<ModEntry> m_mods;
    int m_mod_idx = 0;

    // OpenGL resources (100% pure OpenGL 3.30 Core, portable to Switch)
    uint32_t m_prog = 0;
    uint32_t m_vao = 0;
    uint32_t m_vbo = 0;
    uint32_t m_font_tex = 0;
    int m_loc_screen = -1;
    int m_loc_use_tex = -1;
    int m_loc_tex = -1;

    struct QuadVert {
        float x, y, u, v, r, g, b, a;
    };
    std::vector<QuadVert> m_solid_verts;
    std::vector<QuadVert> m_text_verts;
};
