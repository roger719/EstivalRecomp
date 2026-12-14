#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <functional>
#include <chrono>
#include "hle/mod_manager.h"

enum class AntiAliasingMode : uint32_t {
    Off = 0,
    FXAA = 1,
    SMAA = 2,
    MSAA4x = 3,
};

struct OverlaySettings {
#if defined(__SWITCH__)
    float render_scale = 1.0f;    // 1.0x native on Switch (up to 4.0x in settings)
    uint32_t win_width = 1280;
    uint32_t win_height = 720;
    bool fullscreen = true;
    uint32_t fps_limit = 60;      // 30, 60, 120, 0 (Unlimited)
    bool vsync = true;
    uint32_t aa_mode = 0;         // 0=Off by default on Switch for max FPS (FXAA/SMAA/MSAA available)
    bool show_fps = false;
    bool ov_fps = true;
    bool ov_gpu_temp = true;
    bool ov_cpu_temp = false;
    bool ov_cpu_pct = false;
    bool ov_gpu_pct = false;
    uint32_t controller_layout = 2; // Nintendo layout by default on Switch
#else
    float render_scale = 2.0f;    // Auto-synced with selected resolution (1.0 .. 4.0)
    uint32_t win_width = 1920;
    uint32_t win_height = 1080;
    bool fullscreen = true;
    uint32_t fps_limit = 60;      // 30, 60, 120, 0 (Unlimited)
    bool vsync = true;
    uint32_t aa_mode = 2;         // 0=Off, 1=FXAA, 2=SMAA, 3=MSAA 4x
    bool show_fps = false;        // Master Overlay switch (persisted as overlay_enabled + legacy show_fps)
    bool ov_fps = true;
    bool ov_gpu_temp = true;
    bool ov_cpu_temp = false;
    bool ov_cpu_pct = false;
    bool ov_gpu_pct = true;
    uint32_t controller_layout = 0; // 0=PlayStation, 1=Xbox, 2=Nintendo, 3=Keyboard
#endif
    bool swap_ab = false;           // Swap South/East (Confirm/Cancel) buttons & prompts
    bool cpu_boost = false;         // Switch: 1.78 GHz CPU Boost (Off by default)
    bool photo_mode_enabled = true; // Allow opening Photo Mode via Right Stick click (R3)
    std::string active_save = "Save 1";
};

struct OverlayCallbacks {
    std::function<void(float)> on_render_scale;
    std::function<void(uint32_t, uint32_t)> on_window_res;
    std::function<void(bool)> on_fullscreen;
    std::function<void(uint32_t)> on_fps_limit;
    std::function<void(bool)> on_vsync;
    std::function<void(uint32_t)> on_aa_mode;
    std::function<void(uint32_t)> on_controller_layout;
    std::function<void(bool)> on_swap_ab;
    std::function<void(bool)> on_cpu_boost;
    std::function<void(bool)> on_photo_mode_enabled;
};

struct SystemTelemetry {
    int cpu_pct = -1;
    int cpu_temp_c = -1;
    int gpu_pct = -1;
    int gpu_temp_c = -1;
};

class OverlayMenu {
public:
    enum class Tab : int {
        Graphics = 0,
        Mods = 1,
        Saves = 2,
        Controller = 3,
        Misc = 4,
    };

    void init_gl();
    void shutdown_gl();

    void set_settings(const OverlaySettings& s);
    const OverlaySettings& settings() const { return m_settings; }
    void set_callbacks(OverlayCallbacks cbs) { m_cbs = std::move(cbs); }

    bool is_open() const { return m_open; }
    bool is_renaming() const { return m_renaming; }
    void toggle();
    void close();
    void set_tab(Tab t);

    // Feed edge-triggered navigation inputs (gamepad + keyboard)
    void handle_input(bool up, bool down, bool left, bool right, bool confirm, bool cancel,
                      bool prev_tab = false, bool next_tab = false);
    // Feed mouse click in window pixel coordinates
    void handle_mouse_click(int mx, int my, int win_w, int win_h);
    // Feed text input while renaming a save slot
    void handle_text_char(char c);
    void handle_text_backspace();
    void handle_text_commit(bool accept);

    struct PhotoHudState {
        float fov_scale = 1.0f;
        float roll_deg = 0.0f;
        int filter_mode = 0;
        int blur_level = 0;      // 0..4 (0%, 25%, 50%, 75%, 100%)
        int focus_level = 0;     // 0=Auto, 1..10 manual distance
        bool hide_hud = true;
        bool show_help = true;
        int selected_row = 0;    // 0..5
        std::string toast_msg;
        float flash_alpha = 0.0f;
    };

    // Render crisp overlay directly on default FB 0 (called from GPURenderer::swap_buffers)
    void render(int win_w, int win_h, uint32_t current_fps);
    void render_photo_hud(int win_w, int win_h, const PhotoHudState& st);
    void set_perf_breakdown(float cpu_ms, float gl_ms, float swap_ms, uint32_t draws,
                            float vtx_ms = 0.0f, float unif_ms = 0.0f, float drw_ms = 0.0f,
                            float misc_ms = 0.0f) {
        m_perf_cpu_ms = cpu_ms;
        m_perf_gl_ms = gl_ms;
        m_perf_swap_ms = swap_ms;
        m_perf_draws = draws;
        m_perf_vtx_ms = vtx_ms;
        m_perf_unif_ms = unif_ms;
        m_perf_drw_ms = drw_ms;
        m_perf_misc_ms = misc_ms;
    }

    // Persist/load sk_config.json
    static OverlaySettings load_config_file(const std::string& path = "sk_config.json");
    static void save_config_file(const OverlaySettings& s, const std::string& path = "sk_config.json");

private:
    struct HitBox {
        float x, y, w, h;
        int kind;   // 0=tab, 1=graphics_row, 2=mod_row, 3=save_action, 4=new_save
        int index;
        int sub;    // save action: 0=Delete, 1=Define as active, 2=Rename
    };

    void refresh_saves();
    void refresh_mods();
    void sync_active_save_to_profile();
    void activate_save_profile(int idx);
    void delete_save_profile(int idx);
    void create_new_save_profile();
    void apply_rename_save();
    void poll_telemetry();

    void draw_rounded_rect(float x, float y, float w, float h, float radius,
                           float r, float g, float b, float a,
                           float border_w = 0.0f,
                           float br = 0.0f, float bg = 0.0f, float bb = 0.0f, float ba = 0.0f);
    void draw_rect(float x, float y, float w, float h, float r, float g, float b, float a);
    float measure_text(float scale, const std::string& text) const;
    void draw_text(float x, float y, float scale, const std::string& text, float r, float g, float b, float a);
    void draw_text_centered(float x, float y, float w, float h, float scale, const std::string& text,
                            float r, float g, float b, float a);
    void flush_shapes(int win_w, int win_h);
    void flush_text(int win_w, int win_h);

    void apply_graphics_row(int row, int dir);
    void apply_controller_row(int row, int dir);
    void apply_misc_row(int row, int dir);

    OverlaySettings m_settings;
    OverlayCallbacks m_cbs;
    bool m_open = false;
    Tab m_tab = Tab::Graphics;

    // Selection state per tab
    int m_gfx_sel = 0;          // 0..9
    int m_mod_sel = 0;
    int m_mod_scroll = 0;
    int m_save_sel = 0;         // 0..m_saves.size() (last = "+ New Save")
    int m_save_action = 1;      // 0=Delete, 1=Define as active, 2=Rename
    int m_save_scroll = 0;
    int m_ctrl_sel = 0;         // 0..1 (Button Layout, Swap Confirm/Cancel)
    int m_misc_sel = 0;         // 0..1 (Mode Photo R3, Mode FPS)

    bool m_renaming = false;
    int m_rename_idx = -1;
    std::string m_rename_buf;
    int m_delete_confirm_idx = -1;
    std::string m_status_msg;

    std::vector<std::string> m_saves;
    std::vector<ModEntry> m_mods;
    std::vector<HitBox> m_hitboxes;

    // Hardware telemetry (sampled 1 Hz)
    SystemTelemetry m_telem;
    float m_perf_cpu_ms = 0.0f;
    float m_perf_gl_ms = 0.0f;
    float m_perf_swap_ms = 0.0f;
    float m_perf_vtx_ms = 0.0f;
    float m_perf_unif_ms = 0.0f;
    float m_perf_drw_ms = 0.0f;
    float m_perf_misc_ms = 0.0f;
    uint32_t m_perf_draws = 0;
    std::chrono::steady_clock::time_point m_last_telem_poll{};
    uint64_t m_prev_cpu_total = 0;
    uint64_t m_prev_cpu_idle = 0;
    bool m_nvml_tried = false;
    void* m_nvml_lib = nullptr;
    void* m_nvml_dev = nullptr;

    // OpenGL resources (pure OpenGL 3.30 Core, SDF rounded rects + SDF proportional font)
    uint32_t m_prog = 0;
    uint32_t m_vao = 0;
    uint32_t m_vbo = 0;
    uint32_t m_font_tex = 0;
    int m_loc_screen = -1;
    int m_loc_mode = -1;
    int m_loc_tex = -1;
    float m_glyph_adv[95] = {};
    float m_glyph_x0[95] = {};

    struct UiVert {
        float x, y;         // loc 0: screen px
        float u, v;         // loc 1: UV (text) or local pos in px (shape)
        float r, g, b, a;   // loc 2: fill/text color
        float sx, sy;       // loc 3: box size (w, h)
        float rad, bw;      // loc 4: corner radius, border width
        float br, bg, bb, ba; // loc 5: border color
    };
    std::vector<UiVert> m_shape_verts;
    std::vector<UiVert> m_text_verts;
};
