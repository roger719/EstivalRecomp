#include "gpu/gpu_renderer.h"
#include "gpu/button_icons.h"
#include <fstream>
#include <algorithm>
#include <filesystem>
#include <unordered_set>
#include <thread>
#include <set>

namespace {
static std::thread::id g_gl_owner_thread{};
struct ScopedGLContext {
    ScopedGLContext(SDL_Window* w, SDL_GLContext c) {
        if (w && c) {
            auto self = std::this_thread::get_id();
            if (g_gl_owner_thread != self) {
                SDL_GL_MakeCurrent(w, c);
                g_gl_owner_thread = self;
            }
        }
    }
};
} // namespace

static std::unordered_set<uint32_t> g_cleared_fbos_this_frame;

GPURenderer& GPURenderer::instance() {
    static GPURenderer inst;
    return inst;
}

bool GPURenderer::init(uint32_t width, uint32_t height, bool fullscreen, uint32_t fps_limit, bool vsync, float render_scale) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_initialized) return true;

    m_render_scale = std::clamp(render_scale, 1.0f, 4.0f);
    m_win_width = width;
    m_win_height = height;
    m_fullscreen = fullscreen;
    m_fps_limit = fps_limit;
    m_vsync = vsync;
    m_swap_interval_dirty = true;
    m_next_frame_time = std::chrono::steady_clock::now();

    // Use consistent physical positional mapping (South=A, East=B, West=X, North=Y) across PS/Xbox/Switch pads
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS, "0");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMECONTROLLER) < 0) {
        std::cerr << "[GPURenderer] Erreur SDL_Init: " << SDL_GetError() << "\n";
        return false;
    }

    for (int i = 0; i < SDL_NumJoysticks(); ++i) {
        if (SDL_IsGameController(i)) {
            m_controller = SDL_GameControllerOpen(i);
            if (m_controller) {
                std::cout << "[Controls] Manette détectée: " << SDL_GameControllerName(m_controller) << "\n";
                break;
            }
        }
    }
    std::cout << "[Controls] Menu paramètres: Bouton [-] (Back/Select) ou F1 / Home | Plein écran: F11 | FPS: F5\n";

    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 4);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 5);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);

    Uint32 win_flags = SDL_WINDOW_OPENGL | SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE;
    if (m_fullscreen) win_flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;

    m_window = SDL_CreateWindow(
        "Senran Kagura: Estival Versus [F1 / Bouton -: Paramètres | F11: Plein écran]",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        width, height,
        win_flags
    );

    if (!m_window) {
        std::cerr << "[GPURenderer] Erreur SDL_CreateWindow: " << SDL_GetError() << "\n";
        return false;
    }

    m_gl_context = SDL_GL_CreateContext(m_window);
    if (!m_gl_context) {
        std::cerr << "[GPURenderer] Erreur SDL_GL_CreateContext: " << SDL_GetError() << "\n";
        return false;
    }

    if (m_fps_limit.load() == 60 && m_vsync.load()) {
        if (SDL_GL_SetSwapInterval(-1) != 0) SDL_GL_SetSwapInterval(1);
    } else {
        SDL_GL_SetSwapInterval(0);
    }
    m_swap_interval_dirty.store(false);
    glViewport(0, 0, width, height);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    init_default_shaders();
    init_aa_shaders();
    m_overlay.init_gl();
    OverlaySettings init_cfg = OverlayMenu::load_config_file("sk_config.json");
    init_cfg.render_scale = m_render_scale.load();
    init_cfg.win_width = m_win_width;
    init_cfg.win_height = m_win_height;
    init_cfg.fullscreen = m_fullscreen;
    init_cfg.fps_limit = m_fps_limit.load();
    init_cfg.vsync = m_vsync.load();
    init_cfg.aa_mode = std::min(init_cfg.aa_mode, 3u);
    init_cfg.controller_layout = init_cfg.controller_layout % 4u;
    m_aa_mode.store(init_cfg.aa_mode, std::memory_order_release);
    m_controller_layout.store(init_cfg.controller_layout, std::memory_order_release);
    m_swap_ab.store(init_cfg.swap_ab, std::memory_order_release);
    m_overlay.set_settings(init_cfg);
    m_overlay.set_callbacks(OverlayCallbacks{
        [this](float sc) { set_render_scale(sc); },
        [this](uint32_t w, uint32_t h) { set_resolution(w, h); },
        [this](bool fs) { set_fullscreen(fs); },
        [this](uint32_t fps) { set_fps_limit(fps); },
        [this](bool vs) { set_vsync(vs); },
        [this](uint32_t aa) { set_aa_mode(aa); },
        [this](uint32_t lay) { set_controller_layout(lay); },
        [this](bool sw) { set_swap_ab(sw); },
    });

    SDL_GL_MakeCurrent(m_window, nullptr);
    g_gl_owner_thread = {};
    m_last_stat_time = std::chrono::steady_clock::now();
    m_initialized = true;
    static const char* kAaNames[] = {"Off", "FXAA", "SMAA", "MSAA 4x"};
    std::cout << "[GPURenderer] Rendu OpenGL 4.5 initialisé (" << width << "x" << height
              << ", interne " << static_cast<int>(960 * m_render_scale.load() + 0.5f) << "x"
              << static_cast<int>(544 * m_render_scale.load() + 0.5f)
              << ", " << (m_fullscreen ? "Plein écran" : "Fenêtré")
              << ", AA=" << kAaNames[std::min(m_aa_mode.load(), 3u)]
              << ", Layout=" << ButtonIcons::layout_name(m_controller_layout.load())
              << ", FPS=" << (m_fps_limit.load() == 0 ? std::string("Illimité") : std::to_string(m_fps_limit.load())) << ").\n";
    return true;
}

void GPURenderer::set_render_scale(float scale) {
    m_render_scale.store(std::clamp(scale, 1.0f, 4.0f), std::memory_order_release);
}

void GPURenderer::set_aa_mode(uint32_t mode) {
    m_aa_mode.store(std::min(mode, 3u), std::memory_order_release);
}

void GPURenderer::set_controller_layout(uint32_t layout) {
    m_controller_layout.store(layout % 4u, std::memory_order_release);
    invalidate_button_textures();
}

void GPURenderer::set_swap_ab(bool swap_ab) {
    m_swap_ab.store(swap_ab, std::memory_order_release);
    invalidate_button_textures();
}

void GPURenderer::invalidate_button_textures() {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& [va, tex] : m_textures) {
        if (tex.is_button_icon_tex) {
            tex.uploaded = false;
            tex.last_hash_frame = ~0ULL;
        }
    }
}

void GPURenderer::set_vsync(bool vsync) {
    m_vsync.store(vsync, std::memory_order_release);
    m_swap_interval_dirty.store(true, std::memory_order_release);
}

void GPURenderer::set_fullscreen(bool fs) {
    m_fullscreen = fs;
    if (m_window) {
        SDL_SetWindowFullscreen(m_window, m_fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
    }
}

void GPURenderer::set_fps_limit(uint32_t fps_limit) {
    m_fps_limit.store(fps_limit, std::memory_order_release);
    m_swap_interval_dirty.store(true, std::memory_order_release);
}

void GPURenderer::set_resolution(uint32_t width, uint32_t height) {
    m_win_width = width;
    m_win_height = height;
    if (m_window && !m_fullscreen) {
        SDL_SetWindowSize(m_window, static_cast<int>(width), static_cast<int>(height));
        SDL_SetWindowPosition(m_window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    }
}

void GPURenderer::shutdown() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_initialized) return;

    if (m_window && m_gl_context) {
        SDL_GL_MakeCurrent(m_window, m_gl_context);
        m_overlay.shutdown_gl();
        for (auto& [va, tex] : m_textures) {
            if (tex.gl_tex_id != 0) glDeleteTextures(1, &tex.gl_tex_id);
        }
        m_textures.clear();
        for (auto& [va, fbo] : m_fbos) {
            if (fbo.color_tex != 0) glDeleteTextures(1, &fbo.color_tex);
            if (fbo.depth_rb != 0) glDeleteRenderbuffers(1, &fbo.depth_rb);
            if (fbo.fbo != 0) glDeleteFramebuffers(1, &fbo.fbo);
            if (fbo.msaa_color_rb != 0) glDeleteRenderbuffers(1, &fbo.msaa_color_rb);
            if (fbo.msaa_depth_rb != 0) glDeleteRenderbuffers(1, &fbo.msaa_depth_rb);
            if (fbo.msaa_fbo != 0) glDeleteFramebuffers(1, &fbo.msaa_fbo);
        }
        m_fbos.clear();
        if (m_default_shader_program) { glDeleteProgram(m_default_shader_program); m_default_shader_program = 0; }
        if (m_stage_shader_program) { glDeleteProgram(m_stage_shader_program); m_stage_shader_program = 0; }
        if (m_cel_shader_program) { glDeleteProgram(m_cel_shader_program); m_cel_shader_program = 0; }
        if (m_fxaa_prog) { glDeleteProgram(m_fxaa_prog); m_fxaa_prog = 0; }
        if (m_smaa_edge_prog) { glDeleteProgram(m_smaa_edge_prog); m_smaa_edge_prog = 0; }
        if (m_smaa_weight_prog) { glDeleteProgram(m_smaa_weight_prog); m_smaa_weight_prog = 0; }
        if (m_smaa_blend_prog) { glDeleteProgram(m_smaa_blend_prog); m_smaa_blend_prog = 0; }
        if (m_aa_quad_vao) { glDeleteVertexArrays(1, &m_aa_quad_vao); m_aa_quad_vao = 0; }
        if (m_aa_edges_tex) { glDeleteTextures(1, &m_aa_edges_tex); m_aa_edges_tex = 0; }
        if (m_aa_edges_fbo) { glDeleteFramebuffers(1, &m_aa_edges_fbo); m_aa_edges_fbo = 0; }
        if (m_aa_weights_tex) { glDeleteTextures(1, &m_aa_weights_tex); m_aa_weights_tex = 0; }
        if (m_aa_weights_fbo) { glDeleteFramebuffers(1, &m_aa_weights_fbo); m_aa_weights_fbo = 0; }
        if (m_aa_src_tex) { glDeleteTextures(1, &m_aa_src_tex); m_aa_src_tex = 0; }
        if (m_aa_src_fbo) { glDeleteFramebuffers(1, &m_aa_src_fbo); m_aa_src_fbo = 0; }
        if (m_default_vao) { glDeleteVertexArrays(1, &m_default_vao); m_default_vao = 0; }
        if (m_default_vbo) { glDeleteBuffers(1, &m_default_vbo); m_default_vbo = 0; }
        if (m_default_ebo) { glDeleteBuffers(1, &m_default_ebo); m_default_ebo = 0; }
        for (auto& [k, me] : m_mesh_cache) {
            if (me.vao) glDeleteVertexArrays(1, &me.vao);
            if (me.vbo) glDeleteBuffers(1, &me.vbo);
            if (me.ebo) glDeleteBuffers(1, &me.ebo);
        }
        m_mesh_cache.clear();
        SDL_GL_MakeCurrent(m_window, nullptr);
    }

    if (m_controller) {
        SDL_GameControllerClose(m_controller);
        m_controller = nullptr;
    }
    if (m_gl_context) {
        SDL_GL_DeleteContext(m_gl_context);
        m_gl_context = nullptr;
    }
    if (m_window) {
        SDL_DestroyWindow(m_window);
        m_window = nullptr;
    }
    SDL_Quit();
    m_initialized = false;
}

void GPURenderer::pump_events() {
    if (!m_initialized) return;

    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_QUIT) {
            std::cout << "[GPURenderer] Événement SDL_QUIT reçu.\n";
            std::cout.flush();
            std::_Exit(0);
        } else if (ev.type == SDL_CONTROLLERDEVICEADDED) {
            if (!m_controller && SDL_IsGameController(ev.cdevice.which)) {
                m_controller = SDL_GameControllerOpen(ev.cdevice.which);
                if (m_controller) {
                    std::cout << "[Controls] Manette connectée: " << SDL_GameControllerName(m_controller) << "\n";
                }
            }
        } else if (ev.type == SDL_CONTROLLERDEVICEREMOVED) {
            if (m_controller && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(m_controller)) == ev.cdevice.which) {
                SDL_GameControllerClose(m_controller);
                m_controller = nullptr;
                std::cout << "[Controls] Manette déconnectée.\n";
            }
        } else if (ev.type == SDL_MOUSEBUTTONDOWN && ev.button.button == SDL_BUTTON_LEFT) {
            std::lock_guard<std::mutex> olk(m_overlay_mtx);
            if (m_overlay.is_open() && m_window) {
                int ww = 0, wh = 0, dw = 0, dh = 0;
                SDL_GetWindowSize(m_window, &ww, &wh);
                SDL_GL_GetDrawableSize(m_window, &dw, &dh);
                if (dw <= 0) dw = ww > 0 ? ww : 1280;
                if (dh <= 0) dh = wh > 0 ? wh : 720;
                int mx = (ww > 0) ? (ev.button.x * dw / ww) : ev.button.x;
                int my = (wh > 0) ? (ev.button.y * dh / wh) : ev.button.y;
                m_overlay.handle_mouse_click(mx, my, dw, dh);
            }
        } else if (ev.type == SDL_TEXTINPUT) {
            std::lock_guard<std::mutex> olk(m_overlay_mtx);
            if (m_overlay.is_open() && m_overlay.is_renaming()) {
                for (const char* p = ev.text.text; *p != '\0'; ++p) {
                    m_overlay.handle_text_char(*p);
                }
            }
        } else if (ev.type == SDL_KEYDOWN || ev.type == SDL_KEYUP) {
            bool pressed = (ev.type == SDL_KEYDOWN);
            bool renaming_now = false;
            {
                std::lock_guard<std::mutex> olk(m_overlay_mtx);
                renaming_now = m_overlay.is_open() && m_overlay.is_renaming();
                if (renaming_now && pressed) {
                    if (ev.key.keysym.scancode == SDL_SCANCODE_BACKSPACE) {
                        m_overlay.handle_text_backspace();
                    } else if (ev.key.keysym.scancode == SDL_SCANCODE_RETURN ||
                               ev.key.keysym.scancode == SDL_SCANCODE_KP_ENTER) {
                        m_overlay.handle_text_commit(true);
                    } else if (ev.key.keysym.scancode == SDL_SCANCODE_ESCAPE) {
                        m_overlay.handle_text_commit(false);
                    }
                }
            }
            if (renaming_now) {
                continue;
            }
            auto set_btn = [&](uint32_t mask) {
                if (pressed) m_kb_buttons |= mask;
                else m_kb_buttons &= ~mask;
            };
            // Physical scancodes: W/A/S/D = Z/Q/S/D on AZERTY, Q/E = A/E on AZERTY
            switch (ev.key.keysym.scancode) {
                case SDL_SCANCODE_W:         m_kb_ls[0] = pressed; break; // Z (AZERTY) -> StickG Up
                case SDL_SCANCODE_S:         m_kb_ls[1] = pressed; break; // S -> StickG Down
                case SDL_SCANCODE_A:         m_kb_ls[2] = pressed; break; // Q (AZERTY) -> StickG Left
                case SDL_SCANCODE_D:         m_kb_ls[3] = pressed; break; // D -> StickG Right
                case SDL_SCANCODE_T:
                case SDL_SCANCODE_KP_8:      m_kb_rs[0] = pressed; break; // StickD Up
                case SDL_SCANCODE_G:
                case SDL_SCANCODE_KP_2:      m_kb_rs[1] = pressed; break; // StickD Down
                case SDL_SCANCODE_F:
                case SDL_SCANCODE_KP_4:      m_kb_rs[2] = pressed; break; // StickD Left
                case SDL_SCANCODE_H:
                case SDL_SCANCODE_KP_6:      m_kb_rs[3] = pressed; break; // StickD Right
                case SDL_SCANCODE_UP:        set_btn(0x00000010u); break; // D-Pad Up
                case SDL_SCANCODE_RIGHT:     set_btn(0x00000020u); break; // D-Pad Right
                case SDL_SCANCODE_DOWN:      set_btn(0x00000040u); break; // D-Pad Down
                case SDL_SCANCODE_LEFT:      set_btn(0x00000080u); break; // D-Pad Left
                case SDL_SCANCODE_K:
                case SDL_SCANCODE_SPACE:     set_btn(0x00004000u); break; // Cross (Confirm)
                case SDL_SCANCODE_L:
                case SDL_SCANCODE_BACKSPACE: set_btn(0x00002000u); break; // Circle (Cancel)
                case SDL_SCANCODE_J:         set_btn(0x00008000u); break; // Square
                case SDL_SCANCODE_I:         set_btn(0x00001000u); break; // Triangle
                case SDL_SCANCODE_Q:         // A on AZERTY
                case SDL_SCANCODE_U:         set_btn(0x00000100u); break; // L Trigger
                case SDL_SCANCODE_E:
                case SDL_SCANCODE_O:         set_btn(0x00000200u); break; // R Trigger
                case SDL_SCANCODE_PAGEUP:    m_kb_tab_prev = pressed; break;
                case SDL_SCANCODE_PAGEDOWN:  m_kb_tab_next = pressed; break;
                case SDL_SCANCODE_RETURN:
                    if (pressed && !ev.key.repeat && (ev.key.keysym.mod & KMOD_ALT)) {
                        set_fullscreen(!m_fullscreen);
                    } else {
                        set_btn(0x00000008u); // Start
                    }
                    break;
                case SDL_SCANCODE_F1:
                case SDL_SCANCODE_HOME:
                    if (pressed && !ev.key.repeat) {
                        std::lock_guard<std::mutex> olk(m_overlay_mtx);
                        m_overlay.toggle();
                    }
                    break;
                case SDL_SCANCODE_F11:
                    if (pressed && !ev.key.repeat) {
                        set_fullscreen(!m_fullscreen);
                    }
                    break;
                case SDL_SCANCODE_F5:
                    if (pressed && !ev.key.repeat) {
                        uint32_t cur_fps = m_fps_limit.load();
                        uint32_t next_fps = (cur_fps == 30) ? 60 : (cur_fps == 60 ? 120 : (cur_fps == 120 ? 0 : 30));
                        set_fps_limit(next_fps);
                        std::cout << "[Display] Framerate cible: " << (next_fps == 0 ? std::string("Illimité") : std::to_string(next_fps) + " FPS") << "\n";
                    }
                    break;
                case SDL_SCANCODE_TAB:
                    m_kb_tab_next = pressed;
                    set_btn(0x00000001u); // Select (when menu closed)
                    break;
                case SDL_SCANCODE_ESCAPE:
                    m_kb_escape = pressed;
                    set_btn(0x00000001u); // Select
                    break;
                default: break;
            }
        }
    }

    // Apply pending window title update safely on the OS main thread
    {
        std::string title;
        {
            std::lock_guard<std::mutex> tlk(m_title_mtx);
            if (!m_pending_title.empty()) {
                title = std::move(m_pending_title);
                m_pending_title.clear();
            }
        }
        if (!title.empty() && m_window) {
            SDL_SetWindowTitle(m_window, title.c_str());
        }
    }

    // Merge keyboard + SDL2 GameController state
    GxmCtrlState st;
    st.buttons = m_kb_buttons;
    int kb_lx = (m_kb_ls[3] ? 1 : 0) - (m_kb_ls[2] ? 1 : 0);
    int kb_ly = (m_kb_ls[1] ? 1 : 0) - (m_kb_ls[0] ? 1 : 0);
    int kb_rx = (m_kb_rs[3] ? 1 : 0) - (m_kb_rs[2] ? 1 : 0);
    int kb_ry = (m_kb_rs[1] ? 1 : 0) - (m_kb_rs[0] ? 1 : 0);
    st.lx = (kb_lx < 0) ? 0x00 : ((kb_lx > 0) ? 0xFF : 0x80);
    st.ly = (kb_ly < 0) ? 0x00 : ((kb_ly > 0) ? 0xFF : 0x80);
    st.rx = (kb_rx < 0) ? 0x00 : ((kb_rx > 0) ? 0xFF : 0x80);
    st.ry = (kb_ry < 0) ? 0x00 : ((kb_ry > 0) ? 0xFF : 0x80);

    if (m_controller) {
        if (SDL_GameControllerGetButton(m_controller, SDL_CONTROLLER_BUTTON_DPAD_UP))       st.buttons |= 0x00000010u;
        if (SDL_GameControllerGetButton(m_controller, SDL_CONTROLLER_BUTTON_DPAD_RIGHT))    st.buttons |= 0x00000020u;
        if (SDL_GameControllerGetButton(m_controller, SDL_CONTROLLER_BUTTON_DPAD_DOWN))     st.buttons |= 0x00000040u;
        if (SDL_GameControllerGetButton(m_controller, SDL_CONTROLLER_BUTTON_DPAD_LEFT))     st.buttons |= 0x00000080u;
        bool swap_ab = m_swap_ab.load(std::memory_order_acquire);
        if (SDL_GameControllerGetButton(m_controller, SDL_CONTROLLER_BUTTON_A))             st.buttons |= swap_ab ? 0x00002000u : 0x00004000u; // South (Cross / Circle if swapped)
        if (SDL_GameControllerGetButton(m_controller, SDL_CONTROLLER_BUTTON_B))             st.buttons |= swap_ab ? 0x00004000u : 0x00002000u; // East (Circle / Cross if swapped)
        if (SDL_GameControllerGetButton(m_controller, SDL_CONTROLLER_BUTTON_X))             st.buttons |= 0x00008000u; // Square
        if (SDL_GameControllerGetButton(m_controller, SDL_CONTROLLER_BUTTON_Y))             st.buttons |= 0x00001000u; // Triangle
        if (SDL_GameControllerGetButton(m_controller, SDL_CONTROLLER_BUTTON_LEFTSHOULDER))  st.buttons |= 0x00000100u; // L
        if (SDL_GameControllerGetButton(m_controller, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) st.buttons |= 0x00000200u; // R
        if (SDL_GameControllerGetButton(m_controller, SDL_CONTROLLER_BUTTON_START))         st.buttons |= 0x00000008u; // Start
        // Note: SDL_CONTROLLER_BUTTON_BACK (Switch Minus / View / Share) is dedicated to toggling the settings menu

        auto axis_to_u8 = [](int16_t v) -> uint8_t {
            if (std::abs(v) < 6000) return 0x80;
            int scaled = (static_cast<int>(v) + 32768) >> 8;
            return static_cast<uint8_t>(std::clamp(scaled, 0, 255));
        };
        uint8_t clx = axis_to_u8(SDL_GameControllerGetAxis(m_controller, SDL_CONTROLLER_AXIS_LEFTX));
        uint8_t cly = axis_to_u8(SDL_GameControllerGetAxis(m_controller, SDL_CONTROLLER_AXIS_LEFTY));
        uint8_t crx = axis_to_u8(SDL_GameControllerGetAxis(m_controller, SDL_CONTROLLER_AXIS_RIGHTX));
        uint8_t cry = axis_to_u8(SDL_GameControllerGetAxis(m_controller, SDL_CONTROLLER_AXIS_RIGHTY));
        if (kb_lx == 0 && clx != 0x80) st.lx = clx;
        if (kb_ly == 0 && cly != 0x80) st.ly = cly;
        if (kb_rx == 0 && crx != 0x80) st.rx = crx;
        if (kb_ry == 0 && cry != 0x80) st.ry = cry;
    }

    // Gamepad shortcut to open/close settings menu: Minus / Back button (or Guide/Home)
    bool menu_combo = false;
    if (m_controller) {
        bool back  = SDL_GameControllerGetButton(m_controller, SDL_CONTROLLER_BUTTON_BACK) != 0;
        bool guide = SDL_GameControllerGetButton(m_controller, SDL_CONTROLLER_BUTTON_GUIDE) != 0;
        menu_combo = back || guide;
    }
    if (menu_combo && !m_prev_menu_combo) {
        std::lock_guard<std::mutex> olk(m_overlay_mtx);
        m_overlay.toggle();
    }
    m_prev_menu_combo = menu_combo;

    bool menu_open = false;
    bool renaming_active = false;
    {
        std::lock_guard<std::mutex> olk(m_overlay_mtx);
        menu_open = m_overlay.is_open();
        renaming_active = menu_open && m_overlay.is_renaming();
        if (menu_open && !renaming_active) {
            bool cur[8] = {
                (st.buttons & 0x00000010u) != 0 || st.ly < 0x40, // Up
                (st.buttons & 0x00000040u) != 0 || st.ly > 0xC0, // Down
                (st.buttons & 0x00000080u) != 0 || st.lx < 0x40, // Left
                (st.buttons & 0x00000020u) != 0 || st.lx > 0xC0, // Right
                (st.buttons & 0x00004000u) != 0 || (st.buttons & 0x00000008u) != 0, // Confirm (A/Cross/Start/Space/Enter)
                (st.buttons & 0x00002000u) != 0 || m_kb_escape,                      // Cancel (B/Circle/Esc/Backspace)
                (st.buttons & 0x00000100u) != 0 || m_kb_tab_prev,                    // Prev Tab (L/Q/PageUp)
                (st.buttons & 0x00000200u) != 0 || m_kb_tab_next,                    // Next Tab (R/E/PageDown/Tab)
            };
            bool edge[8];
            for (int i = 0; i < 8; ++i) {
                edge[i] = cur[i] && !m_prev_nav[i];
                m_prev_nav[i] = cur[i];
            }
            if (edge[0] || edge[1] || edge[2] || edge[3] || edge[4] || edge[5] || edge[6] || edge[7]) {
                m_overlay.handle_input(edge[0], edge[1], edge[2], edge[3], edge[4], edge[5], edge[6], edge[7]);
            }
        } else {
            for (int i = 0; i < 8; ++i) m_prev_nav[i] = false;
        }
    }
    if (renaming_active != m_was_renaming) {
        if (renaming_active) SDL_StartTextInput();
        else SDL_StopTextInput();
        m_was_renaming = renaming_active;
    }

    {
        std::lock_guard<std::mutex> clock(m_ctrl_mtx);
        // Suppress game input while the in-game overlay menu is active
        m_ctrl_state = menu_open ? GxmCtrlState{} : st;
    }
}

void GPURenderer::poll_ctrl_state(GxmCtrlState& out) {
    std::lock_guard<std::mutex> clock(m_ctrl_mtx);
    out = m_ctrl_state;
}

void GPURenderer::poll_sdl_events(uint32_t& ctrl_buttons) {
    std::lock_guard<std::mutex> clock(m_ctrl_mtx);
    ctrl_buttons = m_ctrl_state.buttons;
}

void GPURenderer::init_default_shaders() {
    auto compile_program = [](const char* vs_src, const char* fs_src, const char* tag) -> GLuint {
        auto check_compile = [&](GLuint sh, const char* stage) {
            GLint ok = 0;
            glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
            if (!ok) {
                char log[1024];
                glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
                std::cerr << "[GPURenderer] Shader compile error (" << tag << " " << stage << "): " << log << "\n";
            }
        };
        GLuint vs = glCreateShader(GL_VERTEX_SHADER);
        glShaderSource(vs, 1, &vs_src, nullptr);
        glCompileShader(vs);
        check_compile(vs, "VS");

        GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
        glShaderSource(fs, 1, &fs_src, nullptr);
        glCompileShader(fs);
        check_compile(fs, "FS");

        GLuint prog = glCreateProgram();
        glAttachShader(prog, vs);
        glAttachShader(prog, fs);
        glLinkProgram(prog);
        GLint link_ok = 0;
        glGetProgramiv(prog, GL_LINK_STATUS, &link_ok);
        if (!link_ok) {
            char log[1024];
            glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
            std::cerr << "[GPURenderer] Shader link error (" << tag << "): " << log << "\n";
        }
        glDeleteShader(vs);
        glDeleteShader(fs);
        return prog;
    };

    // 1. 2D/UI, Fonts, Logos, 3D VFX/Particles & FBO Blit Program
    const char* vs_2d = R"(
        #version 330 core
        layout(location = 0) in vec4 aPos;
        layout(location = 1) in vec2 aTexCoord;
        layout(location = 2) in vec4 aColor;
        layout(location = 3) in vec3 aNormal;
        layout(location = 4) in vec4 aBlendWeight;
        layout(location = 5) in vec4 aBlendIndices;
        layout(location = 6) in vec2 aTexCoord1;
        out vec2 FragTexCoord;
        out vec2 FragMaskTexCoord;
        out vec4 FragColor;
        uniform int uScreenSpace;
        uniform int uFlipY;
        uniform int uUseWVP;
        uniform int uRemapDepth;
        uniform mat4 uWVP;
        void main() {
            vec4 localPos = vec4(aPos.xyz, aPos.w == 0.0 ? 1.0 : aPos.w);
            vec4 outPos;
            if (uScreenSpace != 0) {
                float nx = (localPos.x / 480.0) - 1.0;
                float ny = (uFlipY != 0) ? ((localPos.y / 272.0) - 1.0) : (1.0 - (localPos.y / 272.0));
                outPos = vec4(nx, ny, 0.0, 1.0);
            } else {
                outPos = (uUseWVP != 0) ? (uWVP * localPos) : localPos;
                if (uRemapDepth != 0) outPos.z = outPos.z * 2.0 - outPos.w;
                if (uFlipY != 0) outPos.y = -outPos.y;
            }
            gl_Position = outPos;
            FragTexCoord = aTexCoord;
            FragMaskTexCoord = aTexCoord1;
            FragColor = aColor;
        }
    )";
    const char* fs_2d = R"(
        #version 330 core
        in vec2 FragTexCoord;
        in vec2 FragMaskTexCoord;
        in vec4 FragColor;
        out vec4 FragColorOut;
        uniform sampler2D uTexture;
        uniform int uHasTexture;
        uniform sampler2D uMaskTexture;
        uniform int uHasMaskTexture;
        uniform int uPremulAlpha;
        uniform vec4 uMatColor;
        void main() {
            vec4 col = FragColor * uMatColor;
            if (uHasTexture != 0) {
                col *= texture(uTexture, FragTexCoord);
            }
            if (uHasMaskTexture != 0) {
                vec4 mtex = texture(uMaskTexture, FragMaskTexCoord);
                float maskA = min(mtex.a, max(mtex.r, max(mtex.g, mtex.b)));
                col.a *= maskA;
            }
            if (uPremulAlpha != 0) {
                col.rgb *= col.a;
            }
            FragColorOut = col;
        }
    )";

    // 2. 3D Stage Program (WVP + Model + Shadow Map PCF + Distance Fog + Hemi-Sun Lighting)
    const char* vs_stage = R"(
        #version 330 core
        layout(location = 0) in vec4 aPos;
        layout(location = 1) in vec2 aTexCoord;
        layout(location = 2) in vec4 aColor;
        layout(location = 3) in vec3 aNormal;
        layout(location = 4) in vec4 aBlendWeight;
        layout(location = 5) in vec4 aBlendIndices;
        out vec2 FragTexCoord;
        out vec4 FragColor;
        out vec3 FragWorldNormal;
        out vec3 FragWorldPos;
        out vec4 FragShadowPos;
        uniform int uFlipY;
        uniform mat4 uWVP;
        uniform mat4 uModel;
        uniform mat4 uShadowMat;
        uniform int uUseShadow;
        void main() {
            vec4 localPos = vec4(aPos.xyz, 1.0);
            vec4 worldPos = uModel * localPos;
            vec4 outPos = uWVP * localPos;
            outPos.z = outPos.z * 2.0 - outPos.w;
            if (uFlipY != 0) outPos.y = -outPos.y;
            gl_Position = outPos;
            FragTexCoord = aTexCoord;
            FragColor = aColor;
            FragWorldPos = worldPos.xyz;
            FragWorldNormal = normalize(mat3(uModel) * aNormal);
            FragShadowPos = (uUseShadow != 0) ? (uShadowMat * worldPos) : vec4(0.0);
        }
    )";
    const char* fs_stage = R"(
        #version 330 core
        in vec2 FragTexCoord;
        in vec4 FragColor;
        in vec3 FragWorldNormal;
        in vec3 FragWorldPos;
        in vec4 FragShadowPos;
        out vec4 FragColorOut;
        uniform sampler2D uTexture;
        uniform sampler2D uShadowMap;
        uniform int uHasTexture;
        uniform int uUseShadow;
        uniform int uUseFog;
        uniform int uAlphaTest;
        uniform vec4 uMatColor;
        uniform vec4 uShadowColor;
        uniform vec4 uFogColor;
        uniform vec4 uFogParam;
        uniform vec3 uEyePos;
        uniform vec3 uLightDir;
        void main() {
            vec4 col = FragColor * uMatColor;
            if (uHasTexture != 0) {
                col *= texture(uTexture, FragTexCoord);
            }
            if (uAlphaTest != 0 && col.a < 0.02) discard;

            vec3 N = (length(FragWorldNormal) > 0.001) ? normalize(FragWorldNormal) : vec3(0.0, 1.0, 0.0);
            vec3 L = normalize(uLightDir);
            float ndl = max(dot(N, L), 0.0);
            float hemi = 0.5 + 0.5 * N.y;
            vec3 lit = mix(vec3(0.65, 0.70, 0.80), vec3(1.05, 1.03, 0.98), hemi) * (0.74 + 0.32 * ndl);

            if (uUseShadow != 0 && FragShadowPos.w > 0.001) {
                vec3 sc = FragShadowPos.xyz / FragShadowPos.w;
                vec2 suv = sc.xy * 0.5 + 0.5;
                if (suv.x >= 0.0 && suv.x <= 1.0 && suv.y >= 0.0 && suv.y <= 1.0) {
                    float sd = texture(uShadowMap, suv).r;
                    if (sd > 0.001 && sd < 0.999 && (sc.z * 0.5 + 0.5) > sd + 0.005) {
                        lit *= mix(vec3(0.68, 0.72, 0.82), uShadowColor.rgb, clamp(uShadowColor.a, 0.0, 1.0));
                    }
                }
            }
            col.rgb *= lit;

            if (uUseFog != 0 && uFogParam.y > uFogParam.x + 1.0) {
                float dist = length(FragWorldPos - uEyePos);
                float fogF = clamp((dist - uFogParam.x) / (uFogParam.y - uFogParam.x), 0.0, 0.75);
                col.rgb = mix(col.rgb, uFogColor.rgb, fogF * clamp(uFogColor.a, 0.0, 1.0));
            }
            FragColorOut = col;
        }
    )";

    // 3. 3D Skinned Anime Cel-Shading Program (Bone Palette + 2-Band Toon Ramp + Fresnel Rim)
    const char* vs_cel = R"(
        #version 330 core
        layout(location = 0) in vec4 aPos;
        layout(location = 1) in vec2 aTexCoord;
        layout(location = 2) in vec4 aColor;
        layout(location = 3) in vec3 aNormal;
        layout(location = 4) in vec4 aBlendWeight;
        layout(location = 5) in vec4 aBlendIndices;
        layout(location = 6) in vec2 aTexCoord1;
        out vec2 FragTexCoord;
        out vec2 FragMaskTexCoord;
        out vec4 FragColor;
        out vec3 FragWorldNormal;
        out vec3 FragWorldPos;
        uniform int uFlipY;
        uniform mat4 uWVP;
        uniform mat4 uModel;
        uniform int uUseSkin;
        uniform int uRemapDepth;
        uniform float uOutlineWidth;
        uniform mat4 uBones[64];
        void main() {
            vec4 localPos = vec4(aPos.xyz, aPos.w == 0.0 ? 1.0 : aPos.w);
            vec3 localNorm = aNormal;
            if (uUseSkin != 0) {
                float wsum = aBlendWeight.x + aBlendWeight.y + aBlendWeight.z + aBlendWeight.w;
                if (wsum > 0.001) {
                    vec4 w = aBlendWeight / wsum;
                    ivec4 bi = clamp(ivec4(aBlendIndices + 0.5), 0, 63);
                    mat4 skinMat = uBones[bi.x] * w.x + uBones[bi.y] * w.y + uBones[bi.z] * w.z + uBones[bi.w] * w.w;
                    localPos = skinMat * localPos;
                    localNorm = mat3(skinMat) * localNorm;
                }
            }
            if (uOutlineWidth > 0.0 && length(localNorm) > 0.001) {
                localPos.xyz += normalize(localNorm) * uOutlineWidth;
            }
            vec4 outPos = uWVP * localPos;
            if (uRemapDepth != 0) outPos.z = outPos.z * 2.0 - outPos.w;
            if (uFlipY != 0) outPos.y = -outPos.y;
            gl_Position = outPos;
            FragTexCoord = aTexCoord;
            FragMaskTexCoord = aTexCoord1;
            FragColor = aColor;
            FragWorldPos = (uModel * localPos).xyz;
            FragWorldNormal = normalize(mat3(uModel) * localNorm);
        }
    )";
    const char* fs_cel = R"(
        #version 330 core
        in vec2 FragTexCoord;
        in vec2 FragMaskTexCoord;
        in vec4 FragColor;
        in vec3 FragWorldNormal;
        in vec3 FragWorldPos;
        out vec4 FragColorOut;
        uniform sampler2D uTexture;
        uniform int uHasTexture;
        uniform sampler2D uMaskTexture;
        uniform int uHasMaskTexture;
        uniform int uPremulAlpha;
        uniform int uUseLighting;
        uniform int uAlphaTest;
        uniform int uIgnoreVertColor;
        uniform int uIsOutline;
        uniform vec4 uMatColor;
        uniform vec3 uColorAdd;
        uniform vec3 uEyePos;
        uniform vec3 uLightDir;
        void main() {
            if (uIsOutline != 0) {
                vec3 outCol = vec3(0.08, 0.05, 0.06);
                if (uHasTexture != 0) {
                    vec4 t = texture(uTexture, FragTexCoord);
                    if (t.a < 0.35) discard;
                    outCol = mix(outCol, t.rgb * 0.25, 0.40);
                }
                FragColorOut = vec4(outCol, 1.0);
                return;
            }
            vec4 col = (uIgnoreVertColor != 0 ? vec4(1.0) : FragColor) * uMatColor;
            if (uHasTexture != 0) {
                col *= texture(uTexture, FragTexCoord);
            }
            if (uHasMaskTexture != 0) {
                vec4 mtex = texture(uMaskTexture, FragMaskTexCoord);
                float maskA = min(mtex.a, max(mtex.r, max(mtex.g, mtex.b)));
                col.a *= maskA;
            }
            col.rgb += uColorAdd;
            if (uAlphaTest != 0 && col.a < 0.02) discard;

            if (uUseLighting != 0 && length(FragWorldNormal) > 0.001) {
                vec3 N = normalize(FragWorldNormal);
                vec3 L = normalize(uLightDir);
                vec3 V = normalize(uEyePos - FragWorldPos);
                float ndl = dot(N, L);
                float band = smoothstep(0.08, 0.22, ndl);
                vec3 celLight = mix(vec3(0.75, 0.71, 0.79), vec3(1.04, 1.02, 1.00), band);
                float rim = pow(1.0 - max(dot(N, V), 0.0), 3.0) * smoothstep(-0.2, 0.4, ndl);
                col.rgb = col.rgb * celLight + col.rgb * (0.16 * rim);
            }
            if (uPremulAlpha != 0) {
                col.rgb *= col.a;
            }
            FragColorOut = col;
        }
    )";

    m_default_shader_program = compile_program(vs_2d, fs_2d, "2D_UI");
    m_stage_shader_program   = compile_program(vs_stage, fs_stage, "3D_STAGE");
    m_cel_shader_program     = compile_program(vs_cel, fs_cel, "3D_CEL");

    if (m_default_shader_program) {
        m_def_loc.uWVP         = glGetUniformLocation(m_default_shader_program, "uWVP");
        m_def_loc.uScreenSpace = glGetUniformLocation(m_default_shader_program, "uScreenSpace");
        m_def_loc.uUseWVP      = glGetUniformLocation(m_default_shader_program, "uUseWVP");
        m_def_loc.uRemapDepth  = glGetUniformLocation(m_default_shader_program, "uRemapDepth");
        m_def_loc.uFlipY       = glGetUniformLocation(m_default_shader_program, "uFlipY");
        m_def_loc.uMatColor    = glGetUniformLocation(m_default_shader_program, "uMatColor");
        m_def_loc.uTexture        = glGetUniformLocation(m_default_shader_program, "uTexture");
        m_def_loc.uHasTexture     = glGetUniformLocation(m_default_shader_program, "uHasTexture");
        m_def_loc.uMaskTexture    = glGetUniformLocation(m_default_shader_program, "uMaskTexture");
        m_def_loc.uHasMaskTexture = glGetUniformLocation(m_default_shader_program, "uHasMaskTexture");
        m_def_loc.uPremulAlpha    = glGetUniformLocation(m_default_shader_program, "uPremulAlpha");
    }
    if (m_stage_shader_program) {
        m_stage_loc.uWVP         = glGetUniformLocation(m_stage_shader_program, "uWVP");
        m_stage_loc.uModel       = glGetUniformLocation(m_stage_shader_program, "uModel");
        m_stage_loc.uShadowMat   = glGetUniformLocation(m_stage_shader_program, "uShadowMat");
        m_stage_loc.uShadowMap   = glGetUniformLocation(m_stage_shader_program, "uShadowMap");
        m_stage_loc.uUseShadow   = glGetUniformLocation(m_stage_shader_program, "uUseShadow");
        m_stage_loc.uShadowColor = glGetUniformLocation(m_stage_shader_program, "uShadowColor");
        m_stage_loc.uUseFog      = glGetUniformLocation(m_stage_shader_program, "uUseFog");
        m_stage_loc.uFogColor    = glGetUniformLocation(m_stage_shader_program, "uFogColor");
        m_stage_loc.uFogParam    = glGetUniformLocation(m_stage_shader_program, "uFogParam");
        m_stage_loc.uEyePos      = glGetUniformLocation(m_stage_shader_program, "uEyePos");
        m_stage_loc.uLightDir    = glGetUniformLocation(m_stage_shader_program, "uLightDir");
        m_stage_loc.uAlphaTest   = glGetUniformLocation(m_stage_shader_program, "uAlphaTest");
        m_stage_loc.uFlipY       = glGetUniformLocation(m_stage_shader_program, "uFlipY");
        m_stage_loc.uMatColor    = glGetUniformLocation(m_stage_shader_program, "uMatColor");
        m_stage_loc.uTexture     = glGetUniformLocation(m_stage_shader_program, "uTexture");
        m_stage_loc.uHasTexture  = glGetUniformLocation(m_stage_shader_program, "uHasTexture");
    }
    if (m_cel_shader_program) {
        m_cel_loc.uWVP             = glGetUniformLocation(m_cel_shader_program, "uWVP");
        m_cel_loc.uModel           = glGetUniformLocation(m_cel_shader_program, "uModel");
        m_cel_loc.uUseSkin         = glGetUniformLocation(m_cel_shader_program, "uUseSkin");
        m_cel_loc.uRemapDepth      = glGetUniformLocation(m_cel_shader_program, "uRemapDepth");
        m_cel_loc.uOutlineWidth    = glGetUniformLocation(m_cel_shader_program, "uOutlineWidth");
        m_cel_loc.uBones           = glGetUniformLocation(m_cel_shader_program, "uBones");
        m_cel_loc.uUseLighting     = glGetUniformLocation(m_cel_shader_program, "uUseLighting");
        m_cel_loc.uIgnoreVertColor = glGetUniformLocation(m_cel_shader_program, "uIgnoreVertColor");
        m_cel_loc.uIsOutline       = glGetUniformLocation(m_cel_shader_program, "uIsOutline");
        m_cel_loc.uColorAdd        = glGetUniformLocation(m_cel_shader_program, "uColorAdd");
        m_cel_loc.uEyePos          = glGetUniformLocation(m_cel_shader_program, "uEyePos");
        m_cel_loc.uLightDir        = glGetUniformLocation(m_cel_shader_program, "uLightDir");
        m_cel_loc.uAlphaTest       = glGetUniformLocation(m_cel_shader_program, "uAlphaTest");
        m_cel_loc.uFlipY           = glGetUniformLocation(m_cel_shader_program, "uFlipY");
        m_cel_loc.uMatColor        = glGetUniformLocation(m_cel_shader_program, "uMatColor");
        m_cel_loc.uTexture         = glGetUniformLocation(m_cel_shader_program, "uTexture");
        m_cel_loc.uHasTexture      = glGetUniformLocation(m_cel_shader_program, "uHasTexture");
        m_cel_loc.uMaskTexture     = glGetUniformLocation(m_cel_shader_program, "uMaskTexture");
        m_cel_loc.uHasMaskTexture  = glGetUniformLocation(m_cel_shader_program, "uHasMaskTexture");
        m_cel_loc.uPremulAlpha     = glGetUniformLocation(m_cel_shader_program, "uPremulAlpha");
    }

    glGenVertexArrays(1, &m_default_vao);
    glGenBuffers(1, &m_default_vbo);
    glGenBuffers(1, &m_default_ebo);
}

void GPURenderer::init_aa_shaders() {
    auto compile_aa = [](const char* vs_src, const char* fs_src, const char* tag) -> GLuint {
        auto check = [&](GLuint sh, const char* stage) {
            GLint ok = 0;
            glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
            if (!ok) {
                char log[1024];
                glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
                std::cerr << "[GPURenderer] AA shader compile error (" << tag << " " << stage << "): " << log << "\n";
            }
        };
        GLuint vs = glCreateShader(GL_VERTEX_SHADER);
        glShaderSource(vs, 1, &vs_src, nullptr);
        glCompileShader(vs);
        check(vs, "VS");

        GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
        glShaderSource(fs, 1, &fs_src, nullptr);
        glCompileShader(fs);
        check(fs, "FS");

        GLuint prog = glCreateProgram();
        glAttachShader(prog, vs);
        glAttachShader(prog, fs);
        glLinkProgram(prog);
        GLint ok = 0;
        glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        if (!ok) {
            char log[1024];
            glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
            std::cerr << "[GPURenderer] AA shader link error (" << tag << "): " << log << "\n";
        }
        glDeleteShader(vs);
        glDeleteShader(fs);
        return prog;
    };

    const char* aa_vs = R"GLSL(
        #version 330 core
        out vec2 vUV;
        uniform int uFlipY;
        void main() {
            vec2 pos = vec2((gl_VertexID == 1) ? 3.0 : -1.0,
                            (gl_VertexID == 2) ? 3.0 : -1.0);
            vec2 uv = pos * 0.5 + 0.5;
            vUV = (uFlipY != 0) ? vec2(uv.x, 1.0 - uv.y) : uv;
            gl_Position = vec4(pos, 0.0, 1.0);
        }
    )GLSL";

    // FXAA 3.11 High Quality (luma-guided edge search + subpixel AA)
    const char* fxaa_fs = R"GLSL(
        #version 330 core
        in vec2 vUV;
        out vec4 FragColor;
        uniform sampler2D uColorTex;
        uniform vec2 uTexelSize;

        float rgb2luma(vec3 rgb) {
            return dot(rgb, vec3(0.299, 0.587, 0.114));
        }

        void main() {
            vec3 rgbM = texture(uColorTex, vUV).rgb;
            float lumaM  = rgb2luma(rgbM);
            float lumaN  = rgb2luma(texture(uColorTex, vUV + vec2( 0.0, -uTexelSize.y)).rgb);
            float lumaS  = rgb2luma(texture(uColorTex, vUV + vec2( 0.0,  uTexelSize.y)).rgb);
            float lumaW  = rgb2luma(texture(uColorTex, vUV + vec2(-uTexelSize.x,  0.0)).rgb);
            float lumaE  = rgb2luma(texture(uColorTex, vUV + vec2( uTexelSize.x,  0.0)).rgb);

            float lumaMin = min(lumaM, min(min(lumaN, lumaS), min(lumaW, lumaE)));
            float lumaMax = max(lumaM, max(max(lumaN, lumaS), max(lumaW, lumaE)));
            float lumaRange = lumaMax - lumaMin;

            if (lumaRange < max(0.0312, lumaMax * 0.125)) {
                FragColor = vec4(rgbM, 1.0);
                return;
            }

            float lumaNW = rgb2luma(texture(uColorTex, vUV + vec2(-uTexelSize.x, -uTexelSize.y)).rgb);
            float lumaNE = rgb2luma(texture(uColorTex, vUV + vec2( uTexelSize.x, -uTexelSize.y)).rgb);
            float lumaSW = rgb2luma(texture(uColorTex, vUV + vec2(-uTexelSize.x,  uTexelSize.y)).rgb);
            float lumaSE = rgb2luma(texture(uColorTex, vUV + vec2( uTexelSize.x,  uTexelSize.y)).rgb);

            float lumaNS = lumaN + lumaS;
            float lumaWE = lumaW + lumaE;
            float lumaNWSW = lumaNW + lumaSW;
            float lumaNENE = lumaNE + lumaSE;
            float lumaNWNE = lumaNW + lumaNE;
            float lumaSWSE = lumaSW + lumaSE;

            float edgeHorz = abs(-2.0 * lumaW + lumaNWSW) + abs(-2.0 * lumaM + lumaNS) * 2.0 + abs(-2.0 * lumaE + lumaNENE);
            float edgeVert = abs(-2.0 * lumaN + lumaNWNE) + abs(-2.0 * lumaM + lumaWE) * 2.0 + abs(-2.0 * lumaS + lumaSWSE);
            bool isHorz = (edgeHorz >= edgeVert);

            float luma1 = isHorz ? lumaN : lumaW;
            float luma2 = isHorz ? lumaS : lumaE;
            float grad1 = abs(luma1 - lumaM);
            float grad2 = abs(luma2 - lumaM);
            bool is1Steepest = (grad1 >= grad2);
            float gradScaled = 0.25 * max(grad1, grad2);

            float stepLen = isHorz ? uTexelSize.y : uTexelSize.x;
            float lumaLocalAvg = 0.0;
            if (is1Steepest) {
                stepLen = -stepLen;
                lumaLocalAvg = 0.5 * (luma1 + lumaM);
            } else {
                lumaLocalAvg = 0.5 * (luma2 + lumaM);
            }

            vec2 curUV = vUV;
            if (isHorz) curUV.y += stepLen * 0.5;
            else        curUV.x += stepLen * 0.5;

            vec2 offset = isHorz ? vec2(uTexelSize.x, 0.0) : vec2(0.0, uTexelSize.y);
            vec2 uv1 = curUV - offset;
            vec2 uv2 = curUV + offset;

            float lumaEnd1 = rgb2luma(texture(uColorTex, uv1).rgb) - lumaLocalAvg;
            float lumaEnd2 = rgb2luma(texture(uColorTex, uv2).rgb) - lumaLocalAvg;
            bool reached1 = abs(lumaEnd1) >= gradScaled;
            bool reached2 = abs(lumaEnd2) >= gradScaled;
            bool reachedBoth = reached1 && reached2;

            if (!reached1) uv1 -= offset;
            if (!reached2) uv2 += offset;

            if (!reachedBoth) {
                for (int i = 0; i < 7; ++i) {
                    float mult = (i >= 4) ? 2.0 : 1.0;
                    if (!reached1) {
                        lumaEnd1 = rgb2luma(texture(uColorTex, uv1).rgb) - lumaLocalAvg;
                        reached1 = abs(lumaEnd1) >= gradScaled;
                    }
                    if (!reached2) {
                        lumaEnd2 = rgb2luma(texture(uColorTex, uv2).rgb) - lumaLocalAvg;
                        reached2 = abs(lumaEnd2) >= gradScaled;
                    }
                    if (reached1 && reached2) break;
                    if (!reached1) uv1 -= offset * mult;
                    if (!reached2) uv2 += offset * mult;
                }
            }

            float dist1 = isHorz ? (vUV.x - uv1.x) : (vUV.y - uv1.y);
            float dist2 = isHorz ? (uv2.x - vUV.x) : (uv2.y - vUV.y);
            bool dir1 = dist1 < dist2;
            float distFinal = min(dist1, dist2);
            float edgeThickness = dist1 + dist2;
            float pixelOffset = -distFinal / max(edgeThickness, 1e-5) + 0.5;

            bool isLumaCenterSmaller = lumaM < lumaLocalAvg;
            bool correctVariation = ((dir1 ? lumaEnd1 : lumaEnd2) < 0.0) != isLumaCenterSmaller;
            float finalOffset = correctVariation ? pixelOffset : 0.0;

            float lumaAvg = (1.0 / 12.0) * (2.0 * (lumaNS + lumaWE) + lumaNWSW + lumaNENE);
            float sub1 = clamp(abs(lumaAvg - lumaM) / lumaRange, 0.0, 1.0);
            float sub2 = (-2.0 * sub1 + 3.0) * sub1 * sub1;
            float subOffset = sub2 * sub2 * 0.75;
            finalOffset = max(finalOffset, subOffset);

            vec2 finalUV = vUV;
            if (isHorz) finalUV.y += finalOffset * stepLen;
            else        finalUV.x += finalOffset * stepLen;

            FragColor = vec4(texture(uColorTex, finalUV).rgb, 1.0);
        }
    )GLSL";

    // SMAA Pass 1: Color Edge Detection with Local Contrast Adaptation
    const char* smaa_edge_fs = R"GLSL(
        #version 330 core
        in vec2 vUV;
        out vec2 OutEdges;
        uniform sampler2D uColorTex;
        uniform vec2 uTexelSize;

        float max3(vec3 v) { return max(max(v.x, v.y), v.z); }

        void main() {
            const float kThreshold = 0.06;
            const float kLocalContrastFactor = 2.0;

            vec3 C   = texture(uColorTex, vUV).rgb;
            vec3 C_L = texture(uColorTex, vUV + vec2(-uTexelSize.x,  0.0)).rgb;
            vec3 C_T = texture(uColorTex, vUV + vec2( 0.0, -uTexelSize.y)).rgb;

            float dL = max3(abs(C - C_L));
            float dT = max3(abs(C - C_T));

            vec2 edges = step(vec2(kThreshold), vec2(dL, dT));
            if (dot(edges, vec2(1.0)) == 0.0) {
                OutEdges = vec2(0.0);
                return;
            }

            vec3 C_R  = texture(uColorTex, vUV + vec2( uTexelSize.x,  0.0)).rgb;
            vec3 C_B  = texture(uColorTex, vUV + vec2( 0.0,  uTexelSize.y)).rgb;
            vec3 C_LL = texture(uColorTex, vUV + vec2(-2.0 * uTexelSize.x,  0.0)).rgb;
            vec3 C_TT = texture(uColorTex, vUV + vec2( 0.0, -2.0 * uTexelSize.y)).rgb;

            float dR  = max3(abs(C - C_R));
            float dB  = max3(abs(C - C_B));
            float dLL = max3(abs(C_L - C_LL));
            float dTT = max3(abs(C_T - C_TT));

            float maxDelta = max(max(dL, dT), max(dR, dB));
            float finalMax = max(maxDelta, max(dLL, dTT));

            edges.x *= step(finalMax, kLocalContrastFactor * dL);
            edges.y *= step(finalMax, kLocalContrastFactor * dT);
            OutEdges = edges;
        }
    )GLSL";

    // SMAA Pass 2: Morphological Pattern Search & Analytical Trapezoid Blend Weights
    const char* smaa_weight_fs = R"GLSL(
        #version 330 core
        in vec2 vUV;
        out vec4 OutWeights;
        uniform sampler2D uEdgesTex;
        uniform vec2 uTexelSize;

        vec2 compute_area(float dA, float dB, bool e1_pos, bool e1_neg, bool e2_pos, bool e2_neg) {
            float total = dA + dB;
            float wA, wB;
            if (total < 1.5) {
                wA = 0.25;
                wB = 0.25;
            } else {
                float halfL = total * 0.5;
                wA = clamp(0.5 * (1.0 - (dA + 0.5) / halfL), 0.0, 0.5);
                wB = clamp(0.5 * (1.0 - (dB + 0.5) / halfL), 0.0, 0.5);
            }
            float aNeg = (e1_neg ? wA : 0.0) + (e2_neg ? wB : 0.0);
            float aPos = (e1_pos ? wA : 0.0) + (e2_pos ? wB : 0.0);
            return clamp(vec2(aNeg, aPos), 0.0, 0.5);
        }

        void main() {
            const int kMaxSteps = 12;
            vec2 e = texture(uEdgesTex, vUV).rg;
            vec4 weights = vec4(0.0);

            // Horizontal edge on top boundary (e.g > 0.5): search left & right
            if (e.g > 0.5) {
                int dL = 0;
                for (int i = 1; i <= kMaxSteps; ++i) {
                    if (texture(uEdgesTex, vUV + vec2(-float(i) * uTexelSize.x, 0.0)).g > 0.5) dL = i;
                    else break;
                }
                int dR = 0;
                for (int i = 1; i <= kMaxSteps; ++i) {
                    if (texture(uEdgesTex, vUV + vec2(float(i) * uTexelSize.x, 0.0)).g > 0.5) dR = i;
                    else break;
                }
                // Crossing vertical edges (r channel) at left & right endpoints
                vec2 uvL = vUV + vec2(-float(dL) * uTexelSize.x, 0.0);
                vec2 uvR = vUV + vec2(float(dR + 1) * uTexelSize.x, 0.0);
                bool e1_up   = texture(uEdgesTex, uvL + vec2(0.0, -uTexelSize.y)).r > 0.5;
                bool e1_down = texture(uEdgesTex, uvL).r > 0.5;
                bool e2_up   = texture(uEdgesTex, uvR + vec2(0.0, -uTexelSize.y)).r > 0.5;
                bool e2_down = texture(uEdgesTex, uvR).r > 0.5;
                // weights.r = pull from top (y-1) into (x,y), weights.g = pull from (x,y) into (x,y-1)
                weights.rg = compute_area(float(dL), float(dR), e1_down, e1_up, e2_down, e2_up);
            }

            // Vertical edge on left boundary (e.r > 0.5): search up & down
            if (e.r > 0.5) {
                int dU = 0;
                for (int i = 1; i <= kMaxSteps; ++i) {
                    if (texture(uEdgesTex, vUV + vec2(0.0, -float(i) * uTexelSize.y)).r > 0.5) dU = i;
                    else break;
                }
                int dD = 0;
                for (int i = 1; i <= kMaxSteps; ++i) {
                    if (texture(uEdgesTex, vUV + vec2(0.0, float(i) * uTexelSize.y)).r > 0.5) dD = i;
                    else break;
                }
                // Crossing horizontal edges (g channel) at top & bottom endpoints
                vec2 uvU = vUV + vec2(0.0, -float(dU) * uTexelSize.y);
                vec2 uvD = vUV + vec2(0.0, float(dD + 1) * uTexelSize.y);
                bool e1_left  = texture(uEdgesTex, uvU + vec2(-uTexelSize.x, 0.0)).g > 0.5;
                bool e1_right = texture(uEdgesTex, uvU).g > 0.5;
                bool e2_left  = texture(uEdgesTex, uvD + vec2(-uTexelSize.x, 0.0)).g > 0.5;
                bool e2_right = texture(uEdgesTex, uvD).g > 0.5;
                // weights.b = pull from left (x-1) into (x,y), weights.a = pull from (x,y) into (x-1,y)
                weights.ba = compute_area(float(dU), float(dD), e1_right, e1_left, e2_right, e2_left);
            }

            OutWeights = weights;
        }
    )GLSL";

    // SMAA Pass 3: Neighborhood Blending
    const char* smaa_blend_fs = R"GLSL(
        #version 330 core
        in vec2 vUV;
        out vec4 FragColor;
        uniform sampler2D uColorTex;
        uniform sampler2D uWeightsTex;
        uniform vec2 uTexelSize;

        void main() {
            vec4 a;
            a.x = texture(uWeightsTex, vUV + vec2(uTexelSize.x, 0.0)).a; // pull right
            a.y = texture(uWeightsTex, vUV + vec2(0.0, uTexelSize.y)).g; // pull bottom
            vec4 curW = texture(uWeightsTex, vUV);
            a.z = curW.r; // pull top
            a.w = curW.b; // pull left

            if (dot(a, vec4(1.0)) < 1e-5) {
                FragColor = vec4(texture(uColorTex, vUV).rgb, 1.0);
                return;
            }

            bool horiz = max(a.x, a.w) > max(a.y, a.z);
            vec2 blendOffset = horiz ? vec2(a.x, a.w) : vec2(a.y, a.z);
            vec2 blendWeight = blendOffset / max(blendOffset.x + blendOffset.y, 1e-5);

            vec2 d1 = horiz ? vec2( blendOffset.x * uTexelSize.x, 0.0) : vec2(0.0,  blendOffset.x * uTexelSize.y);
            vec2 d2 = horiz ? vec2(-blendOffset.y * uTexelSize.x, 0.0) : vec2(0.0, -blendOffset.y * uTexelSize.y);

            vec3 c1 = texture(uColorTex, vUV + d1).rgb;
            vec3 c2 = texture(uColorTex, vUV + d2).rgb;
            FragColor = vec4(blendWeight.x * c1 + blendWeight.y * c2, 1.0);
        }
    )GLSL";

    m_fxaa_prog        = compile_aa(aa_vs, fxaa_fs,        "FXAA");
    m_smaa_edge_prog   = compile_aa(aa_vs, smaa_edge_fs,   "SMAA_EDGE");
    m_smaa_weight_prog = compile_aa(aa_vs, smaa_weight_fs, "SMAA_WEIGHT");
    m_smaa_blend_prog  = compile_aa(aa_vs, smaa_blend_fs,  "SMAA_BLEND");

    m_aa_loc.fxaa_tex     = glGetUniformLocation(m_fxaa_prog,        "uColorTex");
    m_aa_loc.fxaa_texel   = glGetUniformLocation(m_fxaa_prog,        "uTexelSize");
    m_aa_loc.fxaa_flipy   = glGetUniformLocation(m_fxaa_prog,        "uFlipY");

    m_aa_loc.edge_tex     = glGetUniformLocation(m_smaa_edge_prog,   "uColorTex");
    m_aa_loc.edge_texel   = glGetUniformLocation(m_smaa_edge_prog,   "uTexelSize");
    m_aa_loc.edge_flipy   = glGetUniformLocation(m_smaa_edge_prog,   "uFlipY");

    m_aa_loc.weight_tex   = glGetUniformLocation(m_smaa_weight_prog, "uEdgesTex");
    m_aa_loc.weight_texel = glGetUniformLocation(m_smaa_weight_prog, "uTexelSize");
    m_aa_loc.weight_flipy = glGetUniformLocation(m_smaa_weight_prog, "uFlipY");

    m_aa_loc.blend_color  = glGetUniformLocation(m_smaa_blend_prog,  "uColorTex");
    m_aa_loc.blend_weight = glGetUniformLocation(m_smaa_blend_prog,  "uWeightsTex");
    m_aa_loc.blend_texel  = glGetUniformLocation(m_smaa_blend_prog,  "uTexelSize");
    m_aa_loc.blend_flipy  = glGetUniformLocation(m_smaa_blend_prog,  "uFlipY");

    glGenVertexArrays(1, &m_aa_quad_vao);
}

void GPURenderer::ensure_aa_targets(uint32_t w, uint32_t h) {
    if (w == 0 || h == 0) return;
    if (m_aa_edges_fbo != 0 && m_aa_weights_fbo != 0 && m_aa_fbo_w == w && m_aa_fbo_h == h) {
        return;
    }
    if (m_aa_edges_fbo == 0) glGenFramebuffers(1, &m_aa_edges_fbo);
    if (m_aa_edges_tex == 0) glGenTextures(1, &m_aa_edges_tex);
    if (m_aa_weights_fbo == 0) glGenFramebuffers(1, &m_aa_weights_fbo);
    if (m_aa_weights_tex == 0) glGenTextures(1, &m_aa_weights_tex);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_aa_edges_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8, static_cast<GLsizei>(w), static_cast<GLsizei>(h), 0, GL_RG, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindFramebuffer(GL_FRAMEBUFFER, m_aa_edges_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_aa_edges_tex, 0);

    glBindTexture(GL_TEXTURE_2D, m_aa_weights_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(w), static_cast<GLsizei>(h), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindFramebuffer(GL_FRAMEBUFFER, m_aa_weights_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_aa_weights_tex, 0);

    glBindTexture(GL_TEXTURE_2D, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    m_aa_fbo_w = w;
    m_aa_fbo_h = h;
}

void GPURenderer::ensure_aa_src_target(uint32_t w, uint32_t h) {
    if (w == 0 || h == 0) return;
    if (m_aa_src_fbo != 0 && m_aa_src_w == w && m_aa_src_h == h) return;
    if (m_aa_src_fbo == 0) glGenFramebuffers(1, &m_aa_src_fbo);
    if (m_aa_src_tex == 0) glGenTextures(1, &m_aa_src_tex);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_aa_src_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(w), static_cast<GLsizei>(h), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindFramebuffer(GL_FRAMEBUFFER, m_aa_src_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_aa_src_tex, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    m_aa_src_w = w;
    m_aa_src_h = h;
}

void GPURenderer::resolve_active_msaa_unlocked() {
    if (!m_active_fbo_is_msaa || m_active_fbo_va == 0) {
        m_active_fbo_is_msaa = false;
        return;
    }
    auto it = m_fbos.find(m_active_fbo_va);
    if (it != m_fbos.end() && it->second.msaa_fbo != 0 && it->second.fbo != 0) {
        const auto& fbo_st = it->second;
        glDisable(GL_SCISSOR_TEST);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_st.msaa_fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo_st.fbo);
        glBlitFramebuffer(0, 0, static_cast<GLint>(fbo_st.gl_width), static_cast<GLint>(fbo_st.gl_height),
                          0, 0, static_cast<GLint>(fbo_st.gl_width), static_cast<GLint>(fbo_st.gl_height),
                          GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }
    m_active_fbo_is_msaa = false;
}

void GPURenderer::present_with_aa(GLuint src_tex, int src_w, int src_h, int vx, int vy, int vw, int vh,
                                  uint32_t aa_mode, bool flip_y) {
    if (src_tex == 0 || src_w <= 0 || src_h <= 0 || m_aa_quad_vao == 0) return;

    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

    const float tx = 1.0f / static_cast<float>(src_w);
    const float ty = 1.0f / static_cast<float>(src_h);
    glBindVertexArray(m_aa_quad_vao);

    if (aa_mode == 1 && m_fxaa_prog != 0) {
        // Single-pass FXAA 3.11 directly to default framebuffer viewport
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(vx, vy, vw, vh);
        glUseProgram(m_fxaa_prog);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, src_tex);
        glUniform1i(m_aa_loc.fxaa_tex, 0);
        glUniform2f(m_aa_loc.fxaa_texel, tx, ty);
        glUniform1i(m_aa_loc.fxaa_flipy, flip_y ? 1 : 0);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    } else if (aa_mode == 2 && m_smaa_edge_prog != 0 && m_smaa_weight_prog != 0 && m_smaa_blend_prog != 0) {
        // 3-pass SMAA 1x at full internal source resolution
        ensure_aa_targets(static_cast<uint32_t>(src_w), static_cast<uint32_t>(src_h));

        // Pass 1: Edge Detection
        glBindFramebuffer(GL_FRAMEBUFFER, m_aa_edges_fbo);
        glViewport(0, 0, src_w, src_h);
        glUseProgram(m_smaa_edge_prog);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, src_tex);
        glUniform1i(m_aa_loc.edge_tex, 0);
        glUniform2f(m_aa_loc.edge_texel, tx, ty);
        glUniform1i(m_aa_loc.edge_flipy, 0);
        glDrawArrays(GL_TRIANGLES, 0, 3);

        // Pass 2: Blend Weight Calculation
        glBindFramebuffer(GL_FRAMEBUFFER, m_aa_weights_fbo);
        glViewport(0, 0, src_w, src_h);
        glUseProgram(m_smaa_weight_prog);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, m_aa_edges_tex);
        glUniform1i(m_aa_loc.weight_tex, 0);
        glUniform2f(m_aa_loc.weight_texel, tx, ty);
        glUniform1i(m_aa_loc.weight_flipy, 0);
        glDrawArrays(GL_TRIANGLES, 0, 3);

        // Pass 3: Neighborhood Blending to default framebuffer viewport
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(vx, vy, vw, vh);
        glUseProgram(m_smaa_blend_prog);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, src_tex);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, m_aa_weights_tex);
        glUniform1i(m_aa_loc.blend_color, 0);
        glUniform1i(m_aa_loc.blend_weight, 1);
        glUniform2f(m_aa_loc.blend_texel, tx, ty);
        glUniform1i(m_aa_loc.blend_flipy, flip_y ? 1 : 0);
        glDrawArrays(GL_TRIANGLES, 0, 3);

        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, 0);
    }

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindVertexArray(0);
    glUseProgram(0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
}

void GPURenderer::unswizzle_morton(const uint8_t* src, uint8_t* dst, uint32_t width, uint32_t height, uint32_t bpp) {
    auto next_pow2 = [](uint32_t v) -> uint32_t {
        uint32_t p = 1;
        while (p < v) p <<= 1;
        return p;
    };
    uint32_t pw = next_pow2(width);
    uint32_t ph = next_pow2(height);
    uint32_t min_dim = (pw < ph) ? pw : ph;
    uint32_t k = 0;
    while ((1u << k) < min_dim) k++;
    uint32_t mask = min_dim - 1;

    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            uint32_t m = 0;
            for (uint32_t i = 0; i < k; ++i) {
                m |= ((y & (1u << i)) << i) | ((x & (1u << i)) << (i + 1));
            }
            uint32_t high = (pw > ph) ? ((x & ~mask) * min_dim) : ((y & ~mask) * min_dim);
            uint32_t src_idx = (m + high) * bpp;
            uint32_t dst_idx = (y * width + x) * bpp;
            std::memcpy(dst + dst_idx, src + src_idx, bpp);
        }
    }
}

void GPURenderer::untile_32x32(const uint8_t* src, uint8_t* dst, uint32_t width, uint32_t height, uint32_t bpp) {
    const uint32_t tile_w = 32;
    const uint32_t tile_h = 32;
    uint32_t tiles_x = (width + tile_w - 1) / tile_w;
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            uint32_t tx = x / tile_w;
            uint32_t ty = y / tile_h;
            uint32_t lx = x % tile_w;
            uint32_t ly = y % tile_h;
            uint32_t src_idx = ((ty * tiles_x + tx) * (tile_w * tile_h) + (ly * tile_w + lx)) * bpp;
            uint32_t dst_idx = (y * width + x) * bpp;
            std::memcpy(dst + dst_idx, src + src_idx, bpp);
        }
    }
}

void GPURenderer::set_viewport(float x, float y, float w, float h, float nearz, float farz) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_viewport = {x, y, w, h, nearz, farz};
    if (m_initialized && w > 0 && h > 0) {
        ScopedGLContext gl_guard(m_window, m_gl_context);
        if (m_active_fbo_va != 0) {
            float sc_x = m_render_scale.load(std::memory_order_acquire), sc_y = sc_x;
            auto it = m_fbos.find(m_active_fbo_va);
            if (it != m_fbos.end() && it->second.width > 0 && it->second.height > 0 &&
                it->second.gl_width > 0 && it->second.gl_height > 0) {
                sc_x = static_cast<float>(it->second.gl_width) / static_cast<float>(it->second.width);
                sc_y = static_cast<float>(it->second.gl_height) / static_cast<float>(it->second.height);
            }
            glViewport(static_cast<GLint>(x * sc_x + 0.5f), static_cast<GLint>(y * sc_y + 0.5f),
                       static_cast<GLsizei>(w * sc_x + 0.5f), static_cast<GLsizei>(h * sc_y + 0.5f));
        } else {
            int dw = 960, dh = 544;
            if (m_window) SDL_GL_GetDrawableSize(m_window, &dw, &dh);
            if (dw <= 0) dw = 960;
            if (dh <= 0) dh = 544;
            int vx = 0, vy = 0, vw = dw, vh = dh;
            constexpr float target_aspect = 960.0f / 544.0f;
            float win_aspect = static_cast<float>(dw) / static_cast<float>(dh);
            if (win_aspect > target_aspect + 0.005f) {
                vw = static_cast<int>(dh * target_aspect + 0.5f);
                vx = (dw - vw) / 2;
            } else if (win_aspect < target_aspect - 0.005f) {
                vh = static_cast<int>(dw / target_aspect + 0.5f);
                vy = (dh - vh) / 2;
            }
            float sc_x = static_cast<float>(vw) / 960.0f;
            float sc_y = static_cast<float>(vh) / 544.0f;
            glViewport(vx + static_cast<GLint>(x * sc_x + 0.5f), vy + static_cast<GLint>(y * sc_y + 0.5f),
                       static_cast<GLsizei>(w * sc_x + 0.5f), static_cast<GLsizei>(h * sc_y + 0.5f));
        }
    }
}

void GPURenderer::set_region_clip(uint32_t x_min, uint32_t y_min, uint32_t x_max, uint32_t y_max) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_region_clip = {x_min, y_min, x_max, y_max};
}

void GPURenderer::register_texture(uint32_t tex_va, uint32_t data_va, uint32_t w, uint32_t h, uint32_t stride, uint32_t format, uint32_t type, bool force_reupload) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto& st = m_textures[tex_va];
    if (!force_reupload && st.uploaded && st.gl_tex_id != 0 &&
        st.data_va == data_va && st.width == w && st.height == h &&
        st.stride == stride && st.format == format && st.type == type) {
        return;
    }
    st.data_va = data_va;
    st.width = w;
    st.height = h;
    st.stride = stride;
    st.format = format;
    st.type = type;
    st.uploaded = false;
}

void GPURenderer::invalidate_texture_data(uint32_t data_va) {
    if (data_va == 0) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& kv : m_textures) {
        if (kv.second.data_va == data_va) {
            kv.second.uploaded = false;
        }
    }
}

void GPURenderer::set_texture_palette(uint32_t tex_va, uint32_t palette_va) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto& st = m_textures[tex_va];
    if (st.palette_va == palette_va) return;
    st.palette_va = palette_va;
    st.uploaded = false;
}

void GPURenderer::set_texture_addr_mode(uint32_t tex_va, bool is_v, uint32_t mode) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto& st = m_textures[tex_va];
    uint8_t m = static_cast<uint8_t>(mode & 0x7u);
    if (is_v) {
        if (st.v_addr_mode != m) { st.v_addr_mode = m; st.wrap_dirty = true; }
    } else {
        if (st.u_addr_mode != m) { st.u_addr_mode = m; st.wrap_dirty = true; }
    }
}

static std::vector<GxpParamInfo> parse_gxp_params(const uint8_t* mem_base, uint32_t gxp_va) {
    std::vector<GxpParamInfo> out;
    if (!mem_base || gxp_va < 0x10000 || gxp_va >= 0xF0000000u) return out;
    uint32_t magic = 0;
    std::memcpy(&magic, mem_base + gxp_va, 4);
    if (magic != 0x00505847u) return out; // "GXP\0"

    uint32_t param_count = 0;
    int32_t params_offset = 0;
    std::memcpy(&param_count, mem_base + gxp_va + 0x24, 4);
    std::memcpy(&params_offset, mem_base + gxp_va + 0x28, 4);
    if (param_count == 0 || param_count > 512) return out;

    uint32_t table_va = gxp_va + 0x28 + static_cast<uint32_t>(params_offset);
    if (table_va < 0x10000 || table_va >= 0xF0000000u) return out;

    out.reserve(param_count);
    for (uint32_t i = 0; i < param_count; ++i) {
        uint32_t pva = table_va + i * 16;
        if (pva + 16 >= 0xF0000000u) break;
        int32_t name_off = 0;
        std::memcpy(&name_off, mem_base + pva + 0x00, 4);
        uint8_t cat_type = mem_base[pva + 0x04];
        uint8_t comp_cont = mem_base[pva + 0x05];
        uint8_t sem = mem_base[pva + 0x06];
        uint8_t sem_idx = mem_base[pva + 0x07];
        uint32_t arr_sz = 0;
        uint32_t res_idx = 0;
        std::memcpy(&arr_sz, mem_base + pva + 0x08, 4);
        std::memcpy(&res_idx, mem_base + pva + 0x0C, 4);

        GxpParamInfo info;
        uint32_t name_va = pva + static_cast<uint32_t>(name_off);
        if (name_va >= 0x10000 && name_va < 0xF0000000u) {
            const char* nptr = reinterpret_cast<const char*>(mem_base + name_va);
            size_t len = 0;
            while (len < 128 && nptr[len] != '\0') len++;
            info.name.assign(nptr, len);
        }
        info.category = cat_type & 0x0Fu;
        info.type = (cat_type >> 4) & 0x0Fu;
        info.comp_count = comp_cont & 0x0Fu;
        info.container_idx = (comp_cont >> 4) & 0x0Fu;
        info.semantic = sem;
        info.semantic_idx = sem_idx;
        info.array_size = arr_sz;
        info.res_index = res_idx;
        {
            std::string lname = info.name;
            for (char& c : lname) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            if (info.category == 2 && info.res_index < 16) {
                if (lname.find("shadow") != std::string::npos)
                    info.role = GxpParamRole::ShadowSampler;
                else if (lname.find("mask") != std::string::npos)
                    info.role = GxpParamRole::MaskSampler;
                else
                    info.role = GxpParamRole::PrimarySampler;
            } else if (info.category == 1) {
                if (info.comp_count == 4 && info.array_size >= 16 &&
                    (lname == "m_matrix" || lname.find("bone") != std::string::npos || lname.find("skin") != std::string::npos)) {
                    info.role = GxpParamRole::BoneMatrix;
                } else if (info.comp_count == 4 && info.array_size == 4) {
                    if (lname.find("shadow") != std::string::npos) info.role = GxpParamRole::ShadowMatrix;
                    else if (lname.find("worldviewproj") != std::string::npos ||
                             lname.find("wvp") != std::string::npos || lname.find("mvp") != std::string::npos)
                        info.role = GxpParamRole::WvpMatrix;
                    else if (lname.find("viewproject") != std::string::npos || lname.find("viewproj") != std::string::npos)
                        info.role = GxpParamRole::ViewProjMatrix;
                    else if (lname.find("proj") != std::string::npos) info.role = GxpParamRole::ProjMatrix;
                    else if (lname.find("view") != std::string::npos) info.role = GxpParamRole::ViewMatrix;
                    else if (lname.find("world") != std::string::npos || lname.find("model") != std::string::npos)
                        info.role = GxpParamRole::WorldMatrix;
                } else if (info.comp_count == 4 && info.array_size == 1) {
                    if (lname == "m_colorscale" || lname.find("diffuse") != std::string::npos || lname.find("matcolor") != std::string::npos)
                        info.role = GxpParamRole::ColorScale;
                    else if (lname == "m_eyepos") info.role = GxpParamRole::EyePos;
                    else if (lname == "m_fogparameter") info.role = GxpParamRole::FogParam;
                    else if (lname == "m_outlineparam") info.role = GxpParamRole::OutlineParam;
                    else if (lname == "m_uvoffset") info.role = GxpParamRole::UvOffset;
                    else if (lname == "m_uvscale") info.role = GxpParamRole::UvScale;
                    else if (lname.find("shadowcolor") != std::string::npos) info.role = GxpParamRole::ShadowColor;
                    else if (lname.find("fogcolor") != std::string::npos) info.role = GxpParamRole::FogColor;
                } else if (lname == "m_param" && info.comp_count == 4 && info.array_size >= 2) {
                    info.role = GxpParamRole::VsParamArray;
                }
            }
        }
        out.push_back(std::move(info));
    }
    return out;
}

void GPURenderer::register_vertex_program(uint32_t prog_va, uint32_t gxp_va, const std::vector<GxmAttrDesc>& attrs, const std::vector<GxmStreamDesc>& streams, const uint8_t* mem_base) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto params = parse_gxp_params(mem_base, gxp_va);
    bool has_uv_xform = false;
    for (const auto& p : params) {
        if (p.role == GxpParamRole::UvOffset || p.role == GxpParamRole::UvScale) {
            has_uv_xform = true;
            break;
        }
    }
    m_vprogs[prog_va] = GxmVertexProgramState{prog_va, gxp_va, attrs, streams, std::move(params), has_uv_xform};
}

void GPURenderer::register_fragment_program(uint32_t prog_va, uint32_t gxp_va, uint32_t blend_info, const uint8_t* mem_base) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto params = parse_gxp_params(mem_base, gxp_va);
    bool uses_native_color = false;
    if (mem_base && gxp_va >= 0x10000 && gxp_va < 0xF0000000u) {
        uint32_t magic = 0, pflags = 0;
        std::memcpy(&magic, mem_base + gxp_va, 4);
        if (magic == 0x00505847u) { // "GXP\0"
            std::memcpy(&pflags, mem_base + gxp_va + 0x14, 4);
            // SCE_GXM_PROGRAM_FLAG_NATIVECOLOR_USED (bit 6): programmable blending in USSE
            uses_native_color = (pflags & 0x40u) != 0;
        }
    }
    static const bool s_dump_vfx = (std::getenv("SK_DUMP_VFX") != nullptr && std::string(std::getenv("SK_DUMP_VFX")) == "1");
    if (s_dump_vfx) {
        static std::set<std::string> s_seen_fp;
        std::string sig = "b=0x";
        char hb[16];
        std::snprintf(hb, sizeof(hb), "%08x", blend_info);
        sig += hb;
        sig += uses_native_color ? " nat=1" : " nat=0";
        for (const auto& p : params) {
            if (p.category == 1 || p.category == 2) {
                sig += (p.category == 2 ? " S:" : " U:") + p.name + "(" + std::to_string(p.res_index) + ")";
            }
        }
        if (s_seen_fp.insert(sig).second) {
            std::cout << "[VFX-FP] " << sig << "\n";
        }
    }
    m_fprogs[prog_va] = GxmFragmentProgramState{prog_va, gxp_va, blend_info, uses_native_color, std::move(params)};
}

void GPURenderer::set_vertex_program(uint32_t prog_va) { std::lock_guard<std::mutex> lock(m_mutex); m_current_vprog = prog_va; }
void GPURenderer::set_fragment_program(uint32_t prog_va) { std::lock_guard<std::mutex> lock(m_mutex); m_current_fprog = prog_va; }
void GPURenderer::set_vertex_stream(uint32_t stream_idx, uint32_t stream_va) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (stream_idx < 16) m_current_vstreams[stream_idx] = stream_va;
}
void GPURenderer::set_fragment_texture(uint32_t tex_idx, uint32_t tex_va) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (tex_idx < 16) m_current_ftextures[tex_idx] = tex_va;
}
void GPURenderer::set_vertex_uniform_buffer(uint32_t ubuf_va) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_current_vubuf = ubuf_va;
    m_vubufs[0] = ubuf_va;
    m_vubufs[14] = ubuf_va;
}
void GPURenderer::set_fragment_uniform_buffer(uint32_t ubuf_va) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_current_fubuf = ubuf_va;
    m_fubufs[0] = ubuf_va;
    m_fubufs[14] = ubuf_va;
}
void GPURenderer::set_vertex_uniform_buffer_slot(uint32_t slot, uint32_t ubuf_va) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (slot < 16) m_vubufs[slot] = ubuf_va;
}
void GPURenderer::set_fragment_uniform_buffer_slot(uint32_t slot, uint32_t ubuf_va) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (slot < 16) m_fubufs[slot] = ubuf_va;
}
void GPURenderer::set_depth_func(uint32_t func) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_depth_func = func;
}
void GPURenderer::set_depth_write(uint32_t mode) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_depth_write = (mode == 0);
}
void GPURenderer::set_cull_mode(uint32_t mode) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_cull_mode = mode;
}
void GPURenderer::set_stencil_func(uint32_t func, uint32_t sfail, uint32_t dfail, uint32_t dpass, uint8_t cmask, uint8_t wmask) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_stencil_func = func;
    m_stencil_sfail = sfail;
    m_stencil_dfail = dfail;
    m_stencil_dpass = dpass;
    m_stencil_cmask = cmask;
    m_stencil_wmask = wmask;
}
void GPURenderer::set_stencil_ref(uint8_t ref) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_stencil_ref = ref;
}
void GPURenderer::set_fragment_program_enable(bool enable) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_fragment_enable = enable;
}

static float half_to_float(uint16_t h) {
    uint32_t s = (h & 0x8000u) << 16;
    uint32_t e = (h >> 10) & 0x1Fu;
    uint32_t m = h & 0x3FFu;
    if (e == 0) {
        if (m == 0) { float f; std::memcpy(&f, &s, 4); return f; }
        while ((m & 0x400u) == 0) { m <<= 1; e--; }
        e++; m &= ~0x400u;
    } else if (e == 31) {
        uint32_t v = s | 0x7F800000u | (m << 13);
        float f; std::memcpy(&f, &v, 4); return f;
    }
    uint32_t v = s | ((e + 112) << 23) | (m << 13);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}

GLuint GPURenderer::ensure_texture_uploaded(uint32_t tex_va, const uint8_t* mem_base) {
    auto it = m_textures.find(tex_va);
    if (it == m_textures.end() || it->second.data_va < 0x10000 || it->second.data_va >= 0xF0000000u ||
        it->second.width == 0 || it->second.height == 0 || it->second.width > 4096 || it->second.height > 4096) {
        return 0;
    }
    GxmTextureState& tex = it->second;

    // Check if this texture's data_va backs an offscreen Render-to-Texture FBO
    auto fbo_it = m_fbos.find(tex.data_va);
    if (fbo_it != m_fbos.end() && tex.data_va != m_active_fbo_va) {
        return fbo_it->second.color_tex;
    }

    const uint8_t* src = mem_base + tex.data_va;
    uint32_t w = tex.width;
    uint32_t h = tex.height;
    uint32_t base_fmt = tex.format & 0x9F000000u;
    uint32_t swizzle = (tex.format >> 12) & 0x7u;

    auto apply_texture_wrap = [](GxmTextureState& t) {
        static int s_mirror_clamp_ok = -1;
        if (s_mirror_clamp_ok < 0) {
            glGetError();
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, 0x8743); // GL_MIRROR_CLAMP_TO_EDGE
            s_mirror_clamp_ok = (glGetError() == GL_NO_ERROR) ? 1 : 0;
        }
        auto to_gl_wrap = [](uint8_t mode) -> GLint {
            switch (mode & 0x7u) {
                case 0: return GL_REPEAT;          // SCE_GXM_TEXTURE_ADDR_REPEAT
                case 1: return GL_MIRRORED_REPEAT; // SCE_GXM_TEXTURE_ADDR_MIRROR
                case 2: return GL_CLAMP_TO_EDGE;   // SCE_GXM_TEXTURE_ADDR_CLAMP
                case 3: return s_mirror_clamp_ok ? static_cast<GLint>(0x8743) : GL_MIRRORED_REPEAT; // SCE_GXM_TEXTURE_ADDR_MIRROR_CLAMP
                case 4: return GL_REPEAT;          // SCE_GXM_TEXTURE_ADDR_REPEAT_IGNORE_BORDER
                case 5: return GL_CLAMP_TO_BORDER; // SCE_GXM_TEXTURE_ADDR_CLAMP_FULL_BORDER
                case 6: return GL_CLAMP_TO_EDGE;   // SCE_GXM_TEXTURE_ADDR_CLAMP_IGNORE_BORDER
                case 7: return GL_CLAMP_TO_BORDER; // SCE_GXM_TEXTURE_ADDR_CLAMP_HALF_BORDER
                default: return GL_REPEAT;
            }
        };
        GLint ws = to_gl_wrap(t.u_addr_mode);
        GLint wt = to_gl_wrap(t.v_addr_mode);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, ws);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wt);
        if (ws == GL_CLAMP_TO_BORDER || wt == GL_CLAMP_TO_BORDER) {
            static const float k_zero_border[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, k_zero_border);
        }
        t.wrap_dirty = false;
    };

    static const bool s_dump_vfx_tex = (std::getenv("SK_DUMP_VFX") != nullptr && std::string(std::getenv("SK_DUMP_VFX")) == "1");
    if (s_dump_vfx_tex) {
        static std::set<uint64_t> s_seen_tfmt;
        uint64_t tkey = (static_cast<uint64_t>(tex.format) << 16) | (static_cast<uint64_t>(tex.u_addr_mode) << 8) | tex.v_addr_mode;
        if (s_seen_tfmt.insert(tkey).second) {
            std::cout << "[VFX-TEX] fmt=0x" << std::hex << tex.format << " base=0x" << base_fmt
                      << " swz=" << std::dec << swizzle
                      << " u_addr=" << (int)tex.u_addr_mode << " v_addr=" << (int)tex.v_addr_mode
                      << " " << w << "x" << h << "\n";
        }
    }

    // Fast 32-point sampled content hash for uncompressed CPU-written textures (subtitles, dynamic fonts, video)
    // Only re-hash at most once per frame per texture to avoid redundant RAM scans in combat!
    bool is_yuv_video = (base_fmt == 0x90000000u || base_fmt == 0x91000000u || base_fmt == 0x92000000u);
    bool is_uncompressed = (base_fmt != 0x85000000u && base_fmt != 0x86000000u && base_fmt != 0x87000000u);
    if (tex.uploaded && tex.gl_tex_id != 0 && (!is_uncompressed || tex.last_hash_frame == m_frame_count)) {
        if (tex.wrap_dirty && !is_yuv_video) {
            glBindTexture(GL_TEXTURE_2D, tex.gl_tex_id);
            apply_texture_wrap(tex);
        }
        return tex.gl_tex_id;
    }
    uint64_t cur_hash = 0;
    if (is_uncompressed && w * h <= 1024u * 1024u) {
        size_t bpp = (base_fmt == 0x0C000000u) ? 4u : ((base_fmt == 0x00000000u || base_fmt == 0x95000000u || base_fmt == 0x90000000u || base_fmt == 0x91000000u) ? 1u : 2u);
        size_t total_bytes = static_cast<size_t>(w) * h * bpp;
        if (static_cast<uint64_t>(tex.data_va) + total_bytes < 0xF8000000ULL && total_bytes >= 8) {
            uint64_t hh = 14695981039346656037ULL;
            size_t step = std::max<size_t>(8, total_bytes / 32);
            for (size_t off = 0; off + 8 <= total_bytes; off += step) {
                uint64_t v = 0;
                std::memcpy(&v, src + off, 8);
                hh ^= v;
                hh *= 1099511628211ULL;
            }
            cur_hash = hh;
        }
        tex.last_hash_frame = m_frame_count;
    }

    if (tex.uploaded && tex.gl_tex_id != 0) {
        if (!is_uncompressed || cur_hash == 0 || cur_hash == tex.content_hash) {
            if (tex.wrap_dirty && !is_yuv_video) {
                glBindTexture(GL_TEXTURE_2D, tex.gl_tex_id);
                apply_texture_wrap(tex);
            }
            return tex.gl_tex_id;
        }
    }
    tex.content_hash = cur_hash;

    if (tex.gl_tex_id == 0) {
        glGenTextures(1, &tex.gl_tex_id);
    }
    glBindTexture(GL_TEXTURE_2D, tex.gl_tex_id);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    apply_texture_wrap(tex);
    bool is_swizzled = (tex.type == 0x00000000u || tex.type == 0xA0000000u);
    bool is_tiled = (tex.type == 0x80000000u);

    auto apply_gxm_swizzle = [](std::vector<uint8_t>& rgba, uint32_t swz) {
        if (swz == 0) return; // ABGR -> canonical RGBA in little-endian memory
        for (size_t i = 0; i < rgba.size(); i += 4) {
            uint8_t c0 = rgba[i + 0], c1 = rgba[i + 1], c2 = rgba[i + 2], c3 = rgba[i + 3];
            switch (swz) {
                case 1: rgba[i+0]=c2; rgba[i+1]=c1; rgba[i+2]=c0; rgba[i+3]=c3; break; // ARGB (BGRA bytes)
                case 2: rgba[i+0]=c3; rgba[i+1]=c2; rgba[i+2]=c1; rgba[i+3]=c0; break; // RGBA (ABGR bytes)
                case 3: rgba[i+0]=c1; rgba[i+1]=c2; rgba[i+2]=c3; rgba[i+3]=c0; break; // BGRA (ARGB bytes)
                case 4: rgba[i+0]=c0; rgba[i+1]=c1; rgba[i+2]=c2; rgba[i+3]=255; break; // 1BGR
                case 5: rgba[i+0]=c2; rgba[i+1]=c1; rgba[i+2]=c0; rgba[i+3]=255; break; // 1RGB
                case 6: rgba[i+0]=c3; rgba[i+1]=c2; rgba[i+2]=c1; rgba[i+3]=255; break; // RGB1
                case 7: rgba[i+0]=c1; rgba[i+1]=c2; rgba[i+2]=c3; rgba[i+3]=255; break; // BGR1
                default: break;
            }
        }
    };

    auto copy_linear_rows = [](const uint8_t* src_p, uint8_t* dst_p, uint32_t width, uint32_t height, uint32_t stride, uint32_t bpp) {
        uint32_t row_bytes = width * bpp;
        uint32_t src_pitch = (stride > 0) ? ((stride >= row_bytes) ? stride : (stride * bpp)) : row_bytes;
        if (src_pitch == row_bytes) {
            std::memcpy(dst_p, src_p, static_cast<size_t>(row_bytes) * height);
        } else {
            for (uint32_t y = 0; y < height; ++y) {
                std::memcpy(dst_p + y * row_bytes, src_p + y * src_pitch, row_bytes);
            }
        }
    };

    std::vector<uint8_t> final_rgba;
    if (base_fmt == 0x85000000u || base_fmt == 0x86000000u || base_fmt == 0x87000000u) {
        uint32_t block_size = (base_fmt == 0x85000000u) ? 8 : 16;
        uint32_t bw = (w + 3) / 4;
        uint32_t bh = (h + 3) / 4;
        std::vector<uint8_t> linear_blocks;
        const uint8_t* blk_src = src;
        if (is_swizzled && bw > 1 && bh > 1) {
            linear_blocks.resize(bw * bh * block_size);
            unswizzle_morton(src, linear_blocks.data(), bw, bh, block_size);
            blk_src = linear_blocks.data();
        } else if (is_tiled && bw > 1 && bh > 1) {
            linear_blocks.resize(bw * bh * block_size);
            const uint32_t tb = 8; // 32x32 pixels = 8x8 DXT blocks
            uint32_t tiles_x = (bw + tb - 1) / tb;
            for (uint32_t by = 0; by < bh; ++by) {
                for (uint32_t bx = 0; bx < bw; ++bx) {
                    uint32_t tx = bx / tb, ty = by / tb, lx = bx % tb, ly = by % tb;
                    size_t s_off = ((ty * tiles_x + tx) * (tb * tb) + (ly * tb + lx)) * block_size;
                    size_t d_off = (by * bw + bx) * block_size;
                    std::memcpy(linear_blocks.data() + d_off, src + s_off, block_size);
                }
            }
            blk_src = linear_blocks.data();
        }
        final_rgba.assign(w * h * 4, 0);
        for (uint32_t by = 0; by < bh; ++by) {
            for (uint32_t bx = 0; bx < bw; ++bx) {
                const uint8_t* blk = blk_src + (by * bw + bx) * block_size;
                const uint8_t* cblk = (base_fmt == 0x85000000u) ? blk : (blk + 8);
                uint16_t c0 = cblk[0] | (cblk[1] << 8);
                uint16_t c1 = cblk[2] | (cblk[3] << 8);
                uint32_t bits = cblk[4] | (cblk[5] << 8) | (cblk[6] << 16) | (cblk[7] << 24);
                uint8_t col[4][4];
                auto unpack565 = [](uint16_t c, uint8_t out[4]) {
                    out[0] = ((c >> 11) & 31) * 255 / 31;
                    out[1] = ((c >> 5) & 63) * 255 / 63;
                    out[2] = (c & 31) * 255 / 31;
                    out[3] = 255;
                };
                unpack565(c0, col[0]);
                unpack565(c1, col[1]);
                if (c0 > c1 || base_fmt != 0x85000000u) {
                    for (int ch = 0; ch < 3; ++ch) {
                        col[2][ch] = (2 * col[0][ch] + col[1][ch]) / 3;
                        col[3][ch] = (col[0][ch] + 2 * col[1][ch]) / 3;
                    }
                    col[2][3] = 255; col[3][3] = 255;
                } else {
                    for (int ch = 0; ch < 3; ++ch) col[2][ch] = (col[0][ch] + col[1][ch]) / 2;
                    col[2][3] = 255;
                    col[3][0] = col[3][1] = col[3][2] = col[3][3] = 0;
                }
                uint8_t dxt5_a[8] = {255,255,255,255,255,255,255,255};
                uint64_t a_bits = 0;
                if (base_fmt == 0x87000000u) {
                    dxt5_a[0] = blk[0]; dxt5_a[1] = blk[1];
                    if (dxt5_a[0] > dxt5_a[1]) {
                        for (int i = 1; i <= 6; ++i) dxt5_a[i + 1] = ((7 - i) * dxt5_a[0] + i * dxt5_a[1]) / 7;
                    } else {
                        for (int i = 1; i <= 4; ++i) dxt5_a[i + 1] = ((5 - i) * dxt5_a[0] + i * dxt5_a[1]) / 5;
                        dxt5_a[6] = 0; dxt5_a[7] = 255;
                    }
                    for (int i = 0; i < 6; ++i) a_bits |= (static_cast<uint64_t>(blk[2 + i]) << (i * 8));
                }
                for (uint32_t py = 0; py < 4; ++py) {
                    for (uint32_t px = 0; px < 4; ++px) {
                        uint32_t x = bx * 4 + px, y = by * 4 + py;
                        if (x >= w || y >= h) continue;
                        uint32_t idx = (bits >> ((py * 4 + px) * 2)) & 3;
                        uint8_t a = col[idx][3];
                        if (base_fmt == 0x86000000u) {
                            uint8_t nib = (blk[(py * 4 + px) / 2] >> (((py * 4 + px) & 1) * 4)) & 0xF;
                            a = nib * 17;
                        } else if (base_fmt == 0x87000000u) {
                            a = dxt5_a[(a_bits >> ((py * 4 + px) * 3)) & 7];
                        }
                        size_t dst_off = (y * w + x) * 4;
                        final_rgba[dst_off + 0] = col[idx][0];
                        final_rgba[dst_off + 1] = col[idx][1];
                        final_rgba[dst_off + 2] = col[idx][2];
                        final_rgba[dst_off + 3] = a;
                    }
                }
            }
        }
        apply_gxm_swizzle(final_rgba, swizzle);
        if (base_fmt == 0x87000000u && w == 32 && h == 32) {
            auto lay = static_cast<ControllerLayout>(m_controller_layout.load(std::memory_order_acquire));
            bool sw  = m_swap_ab.load(std::memory_order_acquire);
            if (ButtonIcons::patch_standalone_button_sprite(final_rgba.data(), w, h, src, 1024, lay, sw)) {
                tex.is_button_icon_tex = true;
            }
        }
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, final_rgba.data());
    } else if (base_fmt == 0x94000000u && tex.palette_va >= 0x10000 && tex.palette_va + 64 < 0xF0000000u) {
        // P4 (4-bit palettized, 16-entry RGBA palette)
        uint32_t byte_w = (w + 1) / 2;
        std::vector<uint8_t> packed(byte_w * h);
        if (is_swizzled) unswizzle_morton(src, packed.data(), byte_w, h, 1);
        else if (is_tiled) untile_32x32(src, packed.data(), byte_w, h, 1);
        else copy_linear_rows(src, packed.data(), byte_w, h, tex.stride, 1);

        const uint32_t* pal = reinterpret_cast<const uint32_t*>(mem_base + tex.palette_va);
        final_rgba.resize(w * h * 4);
        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                uint8_t b = packed[y * byte_w + (x / 2)];
                uint8_t idx = (x & 1) ? ((b >> 4) & 0xFu) : (b & 0xFu);
                uint32_t p = pal[idx];
                size_t o = (y * w + x) * 4;
                final_rgba[o+0] = (p >> 0) & 0xFF;
                final_rgba[o+1] = (p >> 8) & 0xFF;
                final_rgba[o+2] = (p >> 16) & 0xFF;
                final_rgba[o+3] = (p >> 24) & 0xFF;
            }
        }
        apply_gxm_swizzle(final_rgba, swizzle);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, final_rgba.data());
    } else if (base_fmt == 0x95000000u && tex.palette_va >= 0x10000 && tex.palette_va + 1024 < 0xF0000000u) {
        std::vector<uint8_t> idx_buf(w * h);
        if (is_swizzled) unswizzle_morton(src, idx_buf.data(), w, h, 1);
        else if (is_tiled) untile_32x32(src, idx_buf.data(), w, h, 1);
        else copy_linear_rows(src, idx_buf.data(), w, h, tex.stride, 1);

        const uint32_t* pal = reinterpret_cast<const uint32_t*>(mem_base + tex.palette_va);
        final_rgba.resize(w * h * 4);
        for (uint32_t i = 0; i < w * h; ++i) {
            uint32_t p = pal[idx_buf[i]];
            final_rgba[i*4+0] = (p >> 0) & 0xFF;
            final_rgba[i*4+1] = (p >> 8) & 0xFF;
            final_rgba[i*4+2] = (p >> 16) & 0xFF;
            final_rgba[i*4+3] = (p >> 24) & 0xFF;
        }
        apply_gxm_swizzle(final_rgba, swizzle);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, final_rgba.data());
    } else if (base_fmt == 0x00000000u) { // U8_R (8-bit grayscale / font)
        std::vector<uint8_t> linear(w * h);
        if (is_swizzled) unswizzle_morton(src, linear.data(), w, h, 1);
        else if (is_tiled) untile_32x32(src, linear.data(), w, h, 1);
        else copy_linear_rows(src, linear.data(), w, h, tex.stride, 1);
        final_rgba.resize(w * h * 4);
        for (uint32_t i = 0; i < w * h; ++i) {
            final_rgba[i * 4 + 0] = 255;
            final_rgba[i * 4 + 1] = 255;
            final_rgba[i * 4 + 2] = 255;
            final_rgba[i * 4 + 3] = linear[i];
        }
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, final_rgba.data());
    } else if (base_fmt == 0x02000000u || base_fmt == 0x04000000u || base_fmt == 0x05000000u) {
        std::vector<uint8_t> linear(w * h * 2);
        if (is_swizzled) unswizzle_morton(src, linear.data(), w, h, 2);
        else if (is_tiled) untile_32x32(src, linear.data(), w, h, 2);
        else copy_linear_rows(src, linear.data(), w, h, tex.stride, 2);

        final_rgba.resize(w * h * 4);
        const uint16_t* p16 = reinterpret_cast<const uint16_t*>(linear.data());
        for (uint32_t i = 0; i < w * h; ++i) {
            uint16_t v = p16[i];
            if (base_fmt == 0x05000000u) { // U5U6U5
                final_rgba[i*4+0] = ((v >> 11) & 31) * 255 / 31;
                final_rgba[i*4+1] = ((v >> 5) & 63) * 255 / 63;
                final_rgba[i*4+2] = (v & 31) * 255 / 31;
                final_rgba[i*4+3] = 255;
            } else if (base_fmt == 0x04000000u) { // U1U5U5U5
                final_rgba[i*4+0] = (v & 31) * 255 / 31;
                final_rgba[i*4+1] = ((v >> 5) & 31) * 255 / 31;
                final_rgba[i*4+2] = ((v >> 10) & 31) * 255 / 31;
                final_rgba[i*4+3] = (v & 0x8000u) ? 255 : 0;
            } else { // U4U4U4U4
                final_rgba[i*4+0] = (v & 0xF) * 17;
                final_rgba[i*4+1] = ((v >> 4) & 0xF) * 17;
                final_rgba[i*4+2] = ((v >> 8) & 0xF) * 17;
                final_rgba[i*4+3] = ((v >> 12) & 0xF) * 17;
            }
        }
        apply_gxm_swizzle(final_rgba, swizzle);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, final_rgba.data());
    } else if (base_fmt == 0x07000000u) { // U8U8 (2-channel normal/spec)
        std::vector<uint8_t> linear(w * h * 2);
        if (is_swizzled) unswizzle_morton(src, linear.data(), w, h, 2);
        else if (is_tiled) untile_32x32(src, linear.data(), w, h, 2);
        else copy_linear_rows(src, linear.data(), w, h, tex.stride, 2);
        final_rgba.resize(w * h * 4);
        for (uint32_t i = 0; i < w * h; ++i) {
            final_rgba[i*4+0] = linear[i*2+0];
            final_rgba[i*4+1] = linear[i*2+1];
            final_rgba[i*4+2] = 255;
            final_rgba[i*4+3] = 255;
        }
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, final_rgba.data());
    } else if (base_fmt == 0x0B000000u || base_fmt == 0x11000000u || base_fmt == 0x1D000000u) {
        // F16 (2B), F16F16 (4B), F16F16F16F16 (8B)
        uint32_t comps = (base_fmt == 0x0B000000u) ? 1 : ((base_fmt == 0x11000000u) ? 2 : 4);
        uint32_t bpp = comps * 2;
        std::vector<uint8_t> linear(w * h * bpp);
        if (is_swizzled) unswizzle_morton(src, linear.data(), w, h, bpp);
        else if (is_tiled) untile_32x32(src, linear.data(), w, h, bpp);
        else copy_linear_rows(src, linear.data(), w, h, tex.stride, bpp);
        const uint16_t* hptr = reinterpret_cast<const uint16_t*>(linear.data());
        final_rgba.resize(w * h * 4);
        auto f2u8 = [](float f) -> uint8_t {
            if (!std::isfinite(f)) return 0;
            return static_cast<uint8_t>(std::clamp(f, 0.0f, 1.0f) * 255.0f);
        };
        for (uint32_t i = 0; i < w * h; ++i) {
            float c0 = half_to_float(hptr[i * comps + 0]);
            float c1 = (comps >= 2) ? half_to_float(hptr[i * comps + 1]) : c0;
            float c2 = (comps >= 4) ? half_to_float(hptr[i * comps + 2]) : c0;
            float c3 = (comps >= 4) ? half_to_float(hptr[i * comps + 3]) : 1.0f;
            final_rgba[i*4+0] = f2u8(c0);
            final_rgba[i*4+1] = f2u8(c1);
            final_rgba[i*4+2] = f2u8(c2);
            final_rgba[i*4+3] = f2u8(c3);
        }
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, final_rgba.data());
    } else if (base_fmt == 0x90000000u || base_fmt == 0x91000000u || base_fmt == 0x92000000u) {
        // Vita Hardware Video YUV textures:
        // 0x90000000 = YUV420P2 (NV12 / NV21), 0x91000000 = YUV420P3 (I420 / YV12), 0x92000000 = YUV422 (YUYV / YVYU)
        uint32_t stride = (tex.stride >= w) ? tex.stride : w;
        bool swap_uv = (swizzle == 1u || swizzle == 3u || swizzle == 5u);
        final_rgba.resize(static_cast<size_t>(w) * h * 4);
        auto yuv_to_rgba = [](int yv, int uv, int vv, uint8_t* dst) {
            int c = yv - 16;
            int d = uv - 128;
            int e = vv - 128;
            int r = (298 * c + 409 * e + 128) >> 8;
            int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
            int b = (298 * c + 516 * d + 128) >> 8;
            dst[0] = static_cast<uint8_t>(std::clamp(r, 0, 255));
            dst[1] = static_cast<uint8_t>(std::clamp(g, 0, 255));
            dst[2] = static_cast<uint8_t>(std::clamp(b, 0, 255));
            dst[3] = 255;
        };
        if (base_fmt == 0x90000000u) { // YUV420P2 (NV12 / NV21)
            const uint8_t* y_plane = src;
            const uint8_t* uv_plane = src + static_cast<size_t>(stride) * h;
            if (static_cast<uint64_t>(tex.data_va) + static_cast<size_t>(stride) * h * 3 / 2 < 0xF8000000ULL) {
                for (uint32_t y = 0; y < h; ++y) {
                    const uint8_t* y_row = y_plane + static_cast<size_t>(y) * stride;
                    const uint8_t* uv_row = uv_plane + static_cast<size_t>(y >> 1) * stride;
                    uint8_t* dst_row = final_rgba.data() + static_cast<size_t>(y) * w * 4;
                    for (uint32_t x = 0; x < w; ++x) {
                        uint32_t uv_x = x & ~1u;
                        int u_val = uv_row[uv_x + (swap_uv ? 1 : 0)];
                        int v_val = uv_row[uv_x + (swap_uv ? 0 : 1)];
                        yuv_to_rgba(y_row[x], u_val, v_val, dst_row + x * 4);
                    }
                }
            }
        } else if (base_fmt == 0x91000000u) { // YUV420P3 (I420 / YV12)
            uint32_t c_stride = stride >> 1;
            const uint8_t* y_plane = src;
            const uint8_t* p1 = src + static_cast<size_t>(stride) * h;
            const uint8_t* p2 = p1 + static_cast<size_t>(c_stride) * (h >> 1);
            const uint8_t* u_plane = swap_uv ? p2 : p1;
            const uint8_t* v_plane = swap_uv ? p1 : p2;
            if (static_cast<uint64_t>(tex.data_va) + static_cast<size_t>(stride) * h * 3 / 2 < 0xF8000000ULL) {
                for (uint32_t y = 0; y < h; ++y) {
                    const uint8_t* y_row = y_plane + static_cast<size_t>(y) * stride;
                    const uint8_t* u_row = u_plane + static_cast<size_t>(y >> 1) * c_stride;
                    const uint8_t* v_row = v_plane + static_cast<size_t>(y >> 1) * c_stride;
                    uint8_t* dst_row = final_rgba.data() + static_cast<size_t>(y) * w * 4;
                    for (uint32_t x = 0; x < w; ++x) {
                        yuv_to_rgba(y_row[x], u_row[x >> 1], v_row[x >> 1], dst_row + x * 4);
                    }
                }
            }
        } else { // YUV422 (packed YUYV / YVYU)
            for (uint32_t y = 0; y < h; ++y) {
                const uint8_t* row = src + static_cast<size_t>(y) * stride * 2;
                uint8_t* dst_row = final_rgba.data() + static_cast<size_t>(y) * w * 4;
                for (uint32_t x = 0; x + 1 < w; x += 2) {
                    int y0 = row[x * 2 + 0];
                    int c0 = row[x * 2 + 1];
                    int y1 = row[x * 2 + 2];
                    int c1 = row[x * 2 + 3];
                    int u_val = swap_uv ? c1 : c0;
                    int v_val = swap_uv ? c0 : c1;
                    yuv_to_rgba(y0, u_val, v_val, dst_row + x * 4);
                    yuv_to_rgba(y1, u_val, v_val, dst_row + (x + 1) * 4);
                }
            }
        }
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        if (tex.uploaded) {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, final_rgba.data());
        } else {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, final_rgba.data());
        }
    } else if (base_fmt == 0x12000000u) { // F32 (32-bit float depth / shadow map)
        std::vector<uint8_t> linear(w * h * 4);
        if (is_swizzled) unswizzle_morton(src, linear.data(), w, h, 4);
        else if (is_tiled) untile_32x32(src, linear.data(), w, h, 4);
        else copy_linear_rows(src, linear.data(), w, h, tex.stride, 4);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R32F, w, h, 0, GL_RED, GL_FLOAT, linear.data());
    } else {
        final_rgba.resize(w * h * 4);
        if (is_swizzled) unswizzle_morton(src, final_rgba.data(), w, h, 4);
        else if (is_tiled) untile_32x32(src, final_rgba.data(), w, h, 4);
        else copy_linear_rows(src, final_rgba.data(), w, h, tex.stride, 4);
        apply_gxm_swizzle(final_rgba, swizzle);
        if (base_fmt == 0x0C000000u && w == 512 && (h == 256 || h == 512)) {
            auto lay = static_cast<ControllerLayout>(m_controller_layout.load(std::memory_order_acquire));
            bool sw  = m_swap_ab.load(std::memory_order_acquire);
            if (ButtonIcons::patch_font_atlas_buttons(final_rgba.data(), w, h, cur_hash, lay, sw)) {
                tex.is_button_icon_tex = true;
            }
        }
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, final_rgba.data());
    }

    // Generate mipmaps for static 3D textures (avoid linear strided video frames, YUV video & F32 depth maps)
    if (w >= 16 && h >= 16 && tex.type != 0xC0000000u && base_fmt != 0x12000000u && !is_yuv_video) {
        glGenerateMipmap(GL_TEXTURE_2D);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    }

    if (m_tex_dump_count < 4 && !final_rgba.empty() && tex.data_va != 0x60000000u) {
        std::string tpath = "captures/tex_" + std::to_string(m_tex_dump_count++) + ".bmp";
        save_rgba_bmp(tpath, final_rgba.data(), w, h);
    }

    tex.uploaded = true;
    return tex.gl_tex_id;
}

static void read_attr_vec4(const uint8_t* ptr, uint8_t fmt, uint8_t comp, float out[4]) {
    out[0] = 0.0f; out[1] = 0.0f; out[2] = 0.0f; out[3] = 1.0f;
    for (uint8_t c = 0; c < comp && c < 4; ++c) {
        switch (fmt) {
            case 9: { // F32
                float v; std::memcpy(&v, ptr + c * 4, 4); out[c] = v; break;
            }
            case 8: { // F16
                uint16_t v; std::memcpy(&v, ptr + c * 2, 2); out[c] = half_to_float(v); break;
            }
            case 4: { // U8N
                out[c] = ptr[c] / 255.0f; break;
            }
            case 5: { // S8N
                out[c] = std::clamp(static_cast<int8_t>(ptr[c]) / 127.0f, -1.0f, 1.0f); break;
            }
            case 6: { // U16N
                uint16_t v; std::memcpy(&v, ptr + c * 2, 2); out[c] = v / 65535.0f; break;
            }
            case 7: { // S16N
                int16_t v; std::memcpy(&v, ptr + c * 2, 2); out[c] = std::clamp(v / 32767.0f, -1.0f, 1.0f); break;
            }
            case 0: out[c] = static_cast<float>(ptr[c]); break;
            case 1: out[c] = static_cast<float>(static_cast<int8_t>(ptr[c])); break;
            case 2: { uint16_t v; std::memcpy(&v, ptr + c * 2, 2); out[c] = static_cast<float>(v); break; }
            case 3: { int16_t v; std::memcpy(&v, ptr + c * 2, 2); out[c] = static_cast<float>(v); break; }
            default: break;
        }
    }
}

void GPURenderer::draw(uint32_t prim_type, uint32_t index_type, uint32_t index_data_va, uint32_t index_count, const uint8_t* mem_base) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_initialized || index_count == 0 || mem_base == nullptr) return;
    ScopedGLContext gl_guard(m_window, m_gl_context);

    m_draw_count++;
    m_draws_this_frame++;
    m_vert_count += index_count;

    if (index_data_va < 0x10000 || index_data_va >= 0xF0000000u || index_count > 200000) return;

    struct OutVert {
        float pos[4];
        float uv[2];
        float col[4];
        float norm[3];
        float bweight[4];
        float bindices[4];
        float uv2[2];
    };
    static std::vector<uint32_t> indices;
    static std::vector<OutVert> verts;
    bool is_screen_space = false;
    bool has_uv = false;
    bool has_normal = false;
    bool has_skin = false;

    static const bool s_debug_gpu = (std::getenv("SK_DEBUG_GPU") != nullptr && std::string(std::getenv("SK_DEBUG_GPU")) == "1");
    static std::unordered_map<uint64_t, bool> s_dumped_pairs;
    static std::unordered_map<uint64_t, bool> s_reflected_pairs;
    static int s_real_tex_dumps = 0;
    uint64_t pair_key = (static_cast<uint64_t>(m_current_vprog) << 32) | m_current_fprog;
    bool is_real_tex = false;
    if ((s_debug_gpu || !m_cap_criware_saved) && m_current_ftextures[0] != 0) {
        auto tit = m_textures.find(m_current_ftextures[0]);
        is_real_tex = (tit != m_textures.end() && tit->second.data_va != 0x60000000u);
    }
    bool should_dump = s_debug_gpu && (!s_dumped_pairs[pair_key] || (is_real_tex && s_real_tex_dumps < 5));
    if (should_dump && is_real_tex && s_real_tex_dumps < 5) s_real_tex_dumps++;

    auto vp_it = m_vprogs.find(m_current_vprog);
    auto fp_it = m_fprogs.find(m_current_fprog);

    // Fast Static 3D Mesh Cache lookup (skips CPU index scan, vertex unpacking & VBO upload for enemies/characters/stages)
    auto compute_mesh_sig = [&](uint32_t s0, uint32_t stride0, uint32_t idx_va, uint32_t idx_cnt, uint32_t idx_ty) -> uint64_t {
        uint64_t h = 14695981039346656037ULL;
        const bool is_u32 = (idx_ty == 0x01000000u);
        uint32_t idx_bytes = idx_cnt * (is_u32 ? 4u : 2u);
        uint32_t i0 = 0, i1 = 0, i2 = 0;
        if (idx_bytes >= 8 && static_cast<uint64_t>(idx_va) + idx_bytes < 0xF8000000ULL) {
            uint64_t v0 = 0, v1 = 0;
            std::memcpy(&v0, mem_base + idx_va, 8);
            std::memcpy(&v1, mem_base + idx_va + (idx_bytes - 8), 8);
            h = (h ^ v0) * 1099511628211ULL;
            h = (h ^ v1) * 1099511628211ULL;
            if (is_u32) {
                const uint32_t* p = reinterpret_cast<const uint32_t*>(mem_base + idx_va);
                i0 = p[0]; i1 = p[idx_cnt / 2]; i2 = p[idx_cnt - 1];
            } else {
                const uint16_t* p = reinterpret_cast<const uint16_t*>(mem_base + idx_va);
                i0 = p[0]; i1 = p[idx_cnt / 2]; i2 = p[idx_cnt - 1];
            }
        }
        if (s0 >= 0x10000 && s0 < 0xF0000000u && stride0 > 0) {
            uint32_t sample_idx[3] = { i0, i1, i2 };
            for (uint32_t si : sample_idx) {
                uint64_t off = static_cast<uint64_t>(s0) + static_cast<uint64_t>(si) * stride0;
                if (off + 12 < 0xF8000000ULL) {
                    uint64_t v = 0;
                    std::memcpy(&v, mem_base + off, 8);
                    h = (h ^ v) * 1099511628211ULL;
                }
            }
        }
        return h;
    };
    uint64_t mesh_key = 0;
    uint64_t mesh_sig = 0;
    bool mesh_cache_eligible = false;
    GLuint cached_vao = 0;
    if (!should_dump && index_count >= 36 && vp_it != m_vprogs.end() && !vp_it->second.streams.empty() && m_current_vstreams[0] >= 0x10000) {
        if (!vp_it->second.has_uv_xform_param) {
            mesh_cache_eligible = true;
            mesh_key = static_cast<uint64_t>(m_current_vprog) * 0x9E3779B97F4A7C15ULL
                     ^ (static_cast<uint64_t>(m_current_vstreams[0]) << 17)
                     ^ (static_cast<uint64_t>(m_current_vstreams[1]) << 3)
                     ^ (static_cast<uint64_t>(m_current_vstreams[2]) << 29)
                     ^ (static_cast<uint64_t>(m_current_vstreams[3]) << 41)
                     ^ (static_cast<uint64_t>(index_data_va) * 0xBF58476D1CE4E5B9ULL)
                     ^ (static_cast<uint64_t>(index_count) << 32)
                     ^ static_cast<uint64_t>(index_type);
            mesh_sig = compute_mesh_sig(m_current_vstreams[0], vp_it->second.streams[0].stride, index_data_va, index_count, index_type);
            auto cit = m_mesh_cache.find(mesh_key);
            if (cit != m_mesh_cache.end() && cit->second.sig_hash == mesh_sig) {
                cit->second.last_used_frame = m_frame_count;
                cached_vao = cit->second.vao;
                has_uv = cit->second.has_uv;
                has_normal = cit->second.has_normal;
                has_skin = cit->second.has_skin;
            }
        }
    }

    if (cached_vao == 0) {
        // Read indices and compute [min_idx..max_idx] range to avoid unpacking unused vertices
        indices.resize(index_count);
        uint32_t min_idx = 0xFFFFFFFFu;
        uint32_t max_idx = 0;
        if (index_type == 0x01000000u) { // U32
            const uint32_t* idx32 = reinterpret_cast<const uint32_t*>(mem_base + index_data_va);
            for (uint32_t i = 0; i < index_count; ++i) {
                uint32_t v = idx32[i];
                indices[i] = v;
                if (v < min_idx) min_idx = v;
                if (v > max_idx) max_idx = v;
            }
        } else { // U16
            const uint16_t* idx16 = reinterpret_cast<const uint16_t*>(mem_base + index_data_va);
            for (uint32_t i = 0; i < index_count; ++i) {
                uint32_t v = idx16[i];
                indices[i] = v;
                if (v < min_idx) min_idx = v;
                if (v > max_idx) max_idx = v;
            }
        }
        if (max_idx > 200000 || min_idx > max_idx) return; // Sanity guard
        if (min_idx > 0) {
            for (uint32_t i = 0; i < index_count; ++i) indices[i] -= min_idx;
        }
        const uint32_t vert_count = max_idx - min_idx + 1;
        verts.resize(vert_count);

    // Log [GXP-REFLECT] only when SK_DEBUG_GPU=1 to avoid synchronous stdout stutters
    if (s_debug_gpu && (m_frame_count >= 195 || m_draws_this_frame >= 50) && !s_reflected_pairs[pair_key]) {
        s_reflected_pairs[pair_key] = true;
        auto cat_str = [](uint8_t c) -> const char* {
            switch (c) {
                case 0: return "ATTR";
                case 1: return "UNIF";
                case 2: return "SAMP";
                case 3: return "AUX";
                case 4: return "UBUF";
                default: return "UNK";
            }
        };
        auto sem_str = [](uint8_t s) -> const char* {
            switch (s) {
                case 4: return "BLENDIDX";
                case 5: return "BLENDWGT";
                case 6: return "COLOR";
                case 7: return "DIFFUSE";
                case 9: return "NORMAL";
                case 11: return "POSITION";
                case 14: return "TEXCOORD";
                default: return "NONE";
            }
        };
        std::cout << "[GXP-REFLECT] frame=" << std::dec << m_frame_count
                  << " draw=" << m_draws_this_frame
                  << " vprog=0x" << std::hex << m_current_vprog
                  << " fprog=0x" << m_current_fprog
                  << " fbo=0x" << m_active_fbo_va << std::dec
                  << " idx_cnt=" << index_count << "\n";
        if (vp_it != m_vprogs.end()) {
            std::cout << "  VS params (" << vp_it->second.params.size() << "):\n";
            for (const auto& p : vp_it->second.params) {
                std::cout << "    [" << cat_str(p.category) << "] " << p.name
                          << " cont=" << (int)p.container_idx
                          << " res=" << p.res_index
                          << " comp=" << (int)p.comp_count
                          << " arr=" << p.array_size
                          << " type=" << (int)p.type;
                if (p.category == 0) {
                    std::cout << " sem=" << sem_str(p.semantic) << (int)p.semantic_idx;
                }
                std::cout << "\n";
            }
        }
        if (fp_it != m_fprogs.end()) {
            std::cout << "  FS params (" << fp_it->second.params.size() << "):\n";
            for (const auto& p : fp_it->second.params) {
                std::cout << "    [" << cat_str(p.category) << "] " << p.name
                          << " cont=" << (int)p.container_idx
                          << " res=" << p.res_index
                          << " comp=" << (int)p.comp_count
                          << " arr=" << p.array_size
                          << " type=" << (int)p.type << "\n";
            }
        }
    }

    if (vp_it != m_vprogs.end() && !vp_it->second.attributes.empty() && !vp_it->second.streams.empty()) {
        const auto& vp = vp_it->second;

        // Build reg_index -> GxpParamInfo* lookup table on the stack (zero heap allocations per draw)
        const GxpParamInfo* attr_sem_lut[64] = {};
        bool use_reflection_attrs = false;
        for (const auto& p : vp.params) {
            if (p.category == 0 && p.res_index < 64) {
                attr_sem_lut[p.res_index] = &p;
                use_reflection_attrs = true;
            }
        }

        if (!use_reflection_attrs) {
            for (size_t i = 1; i < vp.attributes.size(); ++i) {
                if (vp.attributes[i].component_count == 2) { has_uv = true; break; }
            }
        } else {
            for (const auto& a : vp.attributes) {
                const GxpParamInfo* pi = (a.reg_index < 64) ? attr_sem_lut[a.reg_index] : nullptr;
                if (pi) {
                    uint8_t sem = pi->semantic;
                    if (sem == 14 && pi->semantic_idx == 0) has_uv = true;
                    else if (sem == 9) has_normal = true;
                    else if (sem == 4 || sem == 5) has_skin = true;
                }
            }
        }

        if (should_dump) {
            s_dumped_pairs[pair_key] = true;
            std::cout << "[GPU-DUMP] vprog=0x" << std::hex << m_current_vprog << " fprog=0x" << m_current_fprog
                      << " prim=0x" << prim_type << " cnt=" << std::dec << index_count << "\n";
            for (size_t i = 0; i < vp.streams.size(); ++i) {
                std::cout << "  stream[" << i << "] stride=" << vp.streams[i].stride
                          << " va=0x" << std::hex << m_current_vstreams[i] << std::dec << "\n";
            }
            for (size_t i = 0; i < vp.attributes.size(); ++i) {
                const auto& a = vp.attributes[i];
                std::cout << "  attr[" << i << "] stream=" << a.stream_index
                          << " off=" << a.offset << " fmt=" << (int)a.format
                          << " comp=" << (int)a.component_count << " reg=" << a.reg_index << "\n";
            }
            std::cout << "  indices[0..3]:";
            for (uint32_t i = 0; i < std::min<uint32_t>(4, index_count); ++i) std::cout << " " << indices[i];
            std::cout << "\n";
            if (m_current_vubuf >= 0x10000) {
                const float* uf = reinterpret_cast<const float*>(mem_base + m_current_vubuf);
                std::cout << "  vubuf[0..7]:";
                for (int i = 0; i < 8; ++i) std::cout << " " << uf[i];
                std::cout << "\n";
            }
            if (m_current_fubuf >= 0x10000) {
                const float* ff = reinterpret_cast<const float*>(mem_base + m_current_fubuf);
                std::cout << "  fubuf[0..7]:";
                for (int i = 0; i < 8; ++i) std::cout << " " << ff[i];
                std::cout << "\n";
            }
            if (m_current_ftextures[0] != 0 && m_textures.count(m_current_ftextures[0])) {
                const auto& t = m_textures[m_current_ftextures[0]];
                std::cout << "  ftex[0]=0x" << std::hex << m_current_ftextures[0]
                          << " data=0x" << t.data_va << std::dec << " " << t.width << "x" << t.height
                          << " fmt=0x" << std::hex << t.format << " type=0x" << t.type << std::dec << "\n";
            } else {
                std::cout << "  ftex[0]=0x" << std::hex << m_current_ftextures[0] << std::dec << " (unregistered)\n";
            }
        }
        // Pre-resolve attribute stream pointers & semantic kinds once per draw (zero map lookups per vertex)
        struct AttrPlan {
            const uint8_t* base;
            uint16_t stride;
            uint8_t format;
            uint8_t comp_count;
            uint8_t kind; // 1=POS, 2=UV0, 3=COL, 4=NORM, 5=BWGT, 6=BIDX
        };
        AttrPlan plans[16];
        int plan_count = 0;
        {
            int attr_idx = 0;
            for (const auto& attr : vp.attributes) {
                if (plan_count >= 16) break;
                if (attr.stream_index < vp.streams.size()) {
                    uint32_t stream_va = m_current_vstreams[attr.stream_index];
                    if (stream_va >= 0x10000 && stream_va < 0xF0000000u) {
                        uint16_t stride = vp.streams[attr.stream_index].stride;
                        uint64_t end_off = static_cast<uint64_t>(stream_va) + static_cast<uint64_t>(max_idx) * stride + attr.offset + 16;
                        if (end_off < 0xF8000000ULL) {
                            uint8_t kind = 0;
                            if (use_reflection_attrs) {
                                const GxpParamInfo* pi = (attr.reg_index < 64) ? attr_sem_lut[attr.reg_index] : nullptr;
                                if (pi) {
                                    uint8_t sem = pi->semantic;
                                    if (sem == 11) kind = 1;
                                    else if (sem == 14 && pi->semantic_idx == 0) kind = 2;
                                    else if (sem == 14 && pi->semantic_idx == 1) kind = 7;
                                    else if (sem == 6 || sem == 7) kind = 3;
                                    else if (sem == 9) kind = 4;
                                    else if (sem == 5) kind = 5;
                                    else if (sem == 4) kind = 6;
                                }
                            } else {
                                if (attr_idx == 0) kind = 1;
                                else if (attr.component_count == 2 && attr_idx <= 2) kind = 2;
                                else kind = 3;
                            }
                            if (kind != 0) {
                                plans[plan_count++] = AttrPlan{
                                    mem_base + stream_va + attr.offset,
                                    stride, attr.format, attr.component_count, kind
                                };
                            }
                        }
                    }
                }
                attr_idx++;
            }
        }
        bool has_uv2 = false;
        for (int pi = 0; pi < plan_count; ++pi) {
            if (plans[pi].kind == 7) { has_uv2 = true; break; }
        }
        for (uint32_t li = 0; li < vert_count; ++li) {
            uint32_t vi = min_idx + li;
            OutVert& ov = verts[li];
            ov.pos[0] = 0; ov.pos[1] = 0; ov.pos[2] = 0; ov.pos[3] = 1;
            ov.uv[0] = 0; ov.uv[1] = 0;
            ov.uv2[0] = 0; ov.uv2[1] = 0;
            ov.col[0] = 1; ov.col[1] = 1; ov.col[2] = 1; ov.col[3] = 1;
            ov.norm[0] = 0; ov.norm[1] = 1; ov.norm[2] = 0;
            ov.bweight[0] = 1; ov.bweight[1] = 0; ov.bweight[2] = 0; ov.bweight[3] = 0;
            ov.bindices[0] = 0; ov.bindices[1] = 0; ov.bindices[2] = 0; ov.bindices[3] = 0;

            for (int pi = 0; pi < plan_count; ++pi) {
                const AttrPlan& ap = plans[pi];
                float val[4];
                read_attr_vec4(ap.base + static_cast<size_t>(vi) * ap.stride, ap.format, ap.comp_count, val);
                switch (ap.kind) {
                    case 1:
                        std::memcpy(ov.pos, val, 16);
                        if (!has_normal && (std::fabs(ov.pos[0]) > 2.0f || std::fabs(ov.pos[1]) > 2.0f)) {
                            is_screen_space = true;
                        }
                        break;
                    case 2: ov.uv[0] = val[0]; ov.uv[1] = val[1]; break;
                    case 3: std::memcpy(ov.col, val, 16); break;
                    case 4: ov.norm[0] = val[0]; ov.norm[1] = val[1]; ov.norm[2] = val[2]; break;
                    case 5: std::memcpy(ov.bweight, val, 16); break;
                    case 6: std::memcpy(ov.bindices, val, 16); break;
                    case 7: ov.uv2[0] = val[0]; ov.uv2[1] = val[1]; break;
                }
            }
            if (!has_uv2) {
                ov.uv2[0] = ov.uv[0];
                ov.uv2[1] = ov.uv[1];
            }
            if (should_dump && li < 4) {
                std::cout << "  vert[" << li << "] pos=(" << ov.pos[0] << "," << ov.pos[1] << "," << ov.pos[2] << "," << ov.pos[3]
                          << ") uv=(" << ov.uv[0] << "," << ov.uv[1]
                          << ") col=(" << ov.col[0] << "," << ov.col[1] << "," << ov.col[2] << "," << ov.col[3] << ")\n";
            }
        }
    } else {
        return;
    }
    } // end if (cached_vao == 0)

    bool is_fbo_blit = false;
    if (has_uv && m_current_ftextures[0] != 0 && m_active_fbo_va != 0) {
        auto tex_it = m_textures.find(m_current_ftextures[0]);
        if (tex_it != m_textures.end() && tex_it->second.data_va == m_active_fbo_va && m_fbos.count(m_active_fbo_va)) {
            int dw = 960, dh = 544;
            if (m_window) SDL_GL_GetDrawableSize(m_window, &dw, &dh);
            if (dw <= 0) dw = 960;
            if (dh <= 0) dh = 544;
            int vx = 0, vy = 0, vw = dw, vh = dh;
            constexpr float target_aspect = 960.0f / 544.0f;
            float win_aspect = static_cast<float>(dw) / static_cast<float>(dh);
            if (win_aspect > target_aspect + 0.005f) {
                vw = static_cast<int>(dh * target_aspect + 0.5f);
                vx = (dw - vw) / 2;
            } else if (win_aspect < target_aspect - 0.005f) {
                vh = static_cast<int>(dw / target_aspect + 0.5f);
                vy = (dh - vh) / 2;
            }
            resolve_active_msaa_unlocked();
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glDisable(GL_SCISSOR_TEST);
            glViewport(0, 0, dw, dh);
            glDepthMask(GL_TRUE);
            glClearDepth(1.0);
            glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
            glViewport(vx, vy, vw, vh);
            m_active_fbo_va = 0;
            is_fbo_blit = true;
        }
    }

    // Helper for uniform buffer access by container_idx + resource_index
    auto get_ubuf_floats = [&](const uint32_t ubufs[16], uint8_t cont, uint32_t res_idx, uint32_t count) -> const float* {
        uint32_t base_va = (cont < 16) ? ubufs[cont] : 0;
        if (base_va == 0 && cont == 14) base_va = ubufs[0];
        if (base_va < 0x10000 || base_va >= 0xF0000000u) return nullptr;
        uint64_t off = static_cast<uint64_t>(base_va) + static_cast<uint64_t>(res_idx) * 4ULL;
        if (off + count * 4ULL >= 0xF0000000ULL) return nullptr;
        return reinterpret_cast<const float*>(mem_base + off);
    };
    auto mat4_valid = [](const float* m) -> bool {
        if (!m) return false;
        float abs_sum = 0.0f;
        for (int i = 0; i < 16; ++i) {
            if (!std::isfinite(m[i]) || std::fabs(m[i]) > 1e6f) return false;
            abs_sum += std::fabs(m[i]);
        }
        return abs_sum > 0.1f;
    };
    auto mat4_mul = [](const float a[16], const float b[16], float out[16]) {
        float tmp[16];
        for (int c = 0; c < 4; ++c) {
            for (int r = 0; r < 4; ++r) {
                tmp[c * 4 + r] = a[0 * 4 + r] * b[c * 4 + 0] +
                                 a[1 * 4 + r] * b[c * 4 + 1] +
                                 a[2 * 4 + r] * b[c * 4 + 2] +
                                 a[3 * 4 + r] * b[c * 4 + 3];
            }
        }
        std::memcpy(out, tmp, sizeof(tmp));
    };
    auto to_lower = [](std::string s) {
        for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        return s;
    };

    // Reflect vertex uniforms: WVP / World / View / Projection / Bones / Shadow / Fog / EyePos / VS ColorScale
    int use_wvp = 0;
    int use_skin = 0;
    float wvp_mat[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    bool has_wvp = false, has_vp = false, has_proj = false, has_view = false, has_world = false;
    bool has_shadow_mat = false, has_fog_param = false, has_eye_pos = false;
    float vp_mat[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    float proj_mat[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    float view_mat[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    float world_mat[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    float shadow_mat[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    float eye_pos[3] = {0.0f, 1.5f, 5.0f};
    float fog_param[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float mat_col[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    float color_add[3] = {0.0f, 0.0f, 0.0f};
    bool has_vs_mparam = false;
    bool is_outline_pass = false;
    float outline_width = 0.0f;
    bool has_uv_xform = false;
    float uv_offset[2] = {0.0f, 0.0f};
    float uv_scale[2] = {1.0f, 1.0f};
    float vs_mparam0[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    float vs_mparam1[4] = {1.0f, 1.0f, 1.0f, 0.0f};
    float shadow_col[4] = {0.65f, 0.70f, 0.80f, 0.5f};
    float fog_col[4] = {0.75f, 0.88f, 1.0f, 0.0f};
    static float bones_data[64 * 16];
    uint32_t uploaded_bones = 0;

    if (!is_fbo_blit && vp_it != m_vprogs.end()) {
        for (const auto& p : vp_it->second.params) {
            if (p.category != 1 || p.role == GxpParamRole::None) continue; // UNIFORM
            uint32_t total_floats = static_cast<uint32_t>(p.comp_count) * std::max<uint32_t>(1u, p.array_size);

            if (has_skin && p.role == GxpParamRole::BoneMatrix && total_floats >= 12) {
                uint32_t stride_f = (p.comp_count == 4 && (p.array_size % 3 == 0) && (p.array_size % 4 != 0)) ? 12u : 16u;
                uint32_t num_bones = std::min<uint32_t>(64u, total_floats / stride_f);
                const float* bptr = get_ubuf_floats(m_vubufs, p.container_idx, p.res_index, num_bones * stride_f);
                if (bptr && num_bones > 0) {
                    std::memset(bones_data, 0, sizeof(bones_data));
                    for (uint32_t b = 0; b < 64; ++b) {
                        bones_data[b*16+0] = bones_data[b*16+5] = bones_data[b*16+10] = bones_data[b*16+15] = 1.0f;
                    }
                    bool any_valid = false;
                    for (uint32_t b = 0; b < num_bones; ++b) {
                        const float* bm = bptr + b * stride_f;
                        bool ok = true;
                        float bsum = 0.0f;
                        for (uint32_t k = 0; k < stride_f; ++k) {
                            if (!std::isfinite(bm[k]) || std::fabs(bm[k]) > 1e5f) { ok = false; break; }
                            bsum += std::fabs(bm[k]);
                        }
                        if (ok && bsum > 0.1f) {
                            if (stride_f == 16) {
                                std::memcpy(&bones_data[b * 16], bm, 16 * sizeof(float));
                            } else {
                                float* dst = &bones_data[b * 16];
                                dst[0]=bm[0]; dst[4]=bm[1]; dst[8]=bm[2];  dst[12]=bm[3];
                                dst[1]=bm[4]; dst[5]=bm[5]; dst[9]=bm[6];  dst[13]=bm[7];
                                dst[2]=bm[8]; dst[6]=bm[9]; dst[10]=bm[10]; dst[14]=bm[11];
                                dst[3]=0.0f;  dst[7]=0.0f;  dst[11]=0.0f;  dst[15]=1.0f;
                            }
                            any_valid = true;
                        }
                    }
                    if (any_valid) {
                        use_skin = 1;
                        uploaded_bones = num_bones;
                    }
                }
            } else if (total_floats == 16) {
                const float* mf = get_ubuf_floats(m_vubufs, p.container_idx, p.res_index, 16);
                if (mat4_valid(mf)) {
                    switch (p.role) {
                        case GxpParamRole::ShadowMatrix:
                            std::memcpy(shadow_mat, mf, sizeof(shadow_mat));
                            has_shadow_mat = true;
                            break;
                        case GxpParamRole::WvpMatrix:
                            std::memcpy(wvp_mat, mf, sizeof(wvp_mat));
                            has_wvp = true;
                            break;
                        case GxpParamRole::ViewProjMatrix:
                            std::memcpy(vp_mat, mf, sizeof(vp_mat));
                            has_vp = true;
                            break;
                        case GxpParamRole::ProjMatrix:
                            std::memcpy(proj_mat, mf, sizeof(proj_mat));
                            has_proj = true;
                            break;
                        case GxpParamRole::ViewMatrix:
                            std::memcpy(view_mat, mf, sizeof(view_mat));
                            has_view = true;
                            break;
                        case GxpParamRole::WorldMatrix:
                            std::memcpy(world_mat, mf, sizeof(world_mat));
                            has_world = true;
                            break;
                        default: break;
                    }
                }
            } else if (p.comp_count == 4 && p.array_size == 1 && p.role != GxpParamRole::None) {
                const float* cf = get_ubuf_floats(m_vubufs, p.container_idx, p.res_index, 4);
                if (cf && std::isfinite(cf[0]) && std::isfinite(cf[1]) && std::isfinite(cf[2]) && std::isfinite(cf[3])) {
                    switch (p.role) {
                        case GxpParamRole::ColorScale:
                            if (cf[0] >= 0.0f && cf[0] <= 4.0f && cf[1] >= 0.0f && cf[1] <= 4.0f &&
                                cf[2] >= 0.0f && cf[2] <= 4.0f && cf[3] >= 0.0f && cf[3] <= 4.0f) {
                                mat_col[0] *= cf[0]; mat_col[1] *= cf[1]; mat_col[2] *= cf[2]; mat_col[3] *= cf[3];
                            }
                            break;
                        case GxpParamRole::EyePos:
                            eye_pos[0] = cf[0]; eye_pos[1] = cf[1]; eye_pos[2] = cf[2];
                            has_eye_pos = true;
                            break;
                        case GxpParamRole::FogParam:
                            std::memcpy(fog_param, cf, sizeof(fog_param));
                            has_fog_param = true;
                            break;
                        case GxpParamRole::OutlineParam:
                            is_outline_pass = true;
                            outline_width = (std::fabs(cf[0]) < 1e-5f) ? 0.0f : std::clamp(std::fabs(cf[0]), 0.00035f, 0.0012f);
                            break;
                        case GxpParamRole::UvOffset:
                            if (std::fabs(cf[0]) < 100.0f && std::fabs(cf[1]) < 100.0f) {
                                uv_offset[0] = cf[0];
                                uv_offset[1] = cf[1];
                                has_uv_xform = true;
                            }
                            break;
                        case GxpParamRole::UvScale:
                            if (std::fabs(cf[0]) > 1e-4f && std::fabs(cf[0]) < 100.0f &&
                                std::fabs(cf[1]) > 1e-4f && std::fabs(cf[1]) < 100.0f) {
                                uv_scale[0] = cf[0];
                                uv_scale[1] = cf[1];
                                has_uv_xform = true;
                            }
                            break;
                        default: break;
                    }
                }
            } else if (p.role == GxpParamRole::VsParamArray) {
                const float* mp = get_ubuf_floats(m_vubufs, p.container_idx, p.res_index, 8);
                if (mp && std::isfinite(mp[0]) && std::isfinite(mp[1]) && std::isfinite(mp[2]) && std::isfinite(mp[3]) &&
                    std::isfinite(mp[4]) && std::isfinite(mp[5]) && std::isfinite(mp[6]) && std::isfinite(mp[7])) {
                    std::memcpy(vs_mparam0, mp, 16);
                    std::memcpy(vs_mparam1, mp + 4, 16);
                    has_vs_mparam = true;
                }
            }
        }
    }

    if (!is_fbo_blit) {
        if (has_wvp) {
            use_wvp = 1;
            is_screen_space = false;
        } else if (has_vp) {
            // m_ViewProjectMatrix already contains View * Proj: multiply by Model ONLY (never double-apply m_ViewMatrix!)
            mat4_mul(vp_mat, world_mat, wvp_mat);
            use_wvp = 1;
            is_screen_space = false;
        } else if (has_proj || has_view || has_world) {
            float tmp[16];
            mat4_mul(proj_mat, view_mat, tmp);
            mat4_mul(tmp, world_mat, wvp_mat);
            use_wvp = 1;
            is_screen_space = false;
        } else if (!is_screen_space && index_count > 4 && m_current_vubuf >= 0x10000 && m_current_vubuf < 0xF0000000u) {
            const float* uf = reinterpret_cast<const float*>(mem_base + m_current_vubuf);
            if (mat4_valid(uf) && std::fabs(uf[0]) > 1e-4f && std::fabs(uf[5]) > 1e-4f) {
                std::memcpy(wvp_mat, uf, sizeof(wvp_mat));
                use_wvp = 1;
            }
        }
    }

    // Determine primary, mask & shadow sampler units and material/fog/shadow colors from pre-classified fragment reflection
    uint32_t tex_unit = 0;
    int shadow_tex_unit = -1;
    int mask_tex_unit = -1;
    bool has_fog_col = false;
    if (fp_it != m_fprogs.end()) {
        bool found_sampler = false;
        for (const auto& p : fp_it->second.params) {
            if (p.role == GxpParamRole::ShadowSampler) {
                shadow_tex_unit = static_cast<int>(p.res_index);
            } else if (p.role == GxpParamRole::MaskSampler) {
                mask_tex_unit = static_cast<int>(p.res_index);
            } else if (p.role == GxpParamRole::PrimarySampler && !found_sampler) {
                tex_unit = p.res_index;
                found_sampler = true;
            } else if (p.category == 1 && p.comp_count == 4 && p.array_size == 1 && p.role != GxpParamRole::None) {
                const float* cf = get_ubuf_floats(m_fubufs, p.container_idx, p.res_index, 4);
                if (cf && std::isfinite(cf[0]) && std::isfinite(cf[1]) && std::isfinite(cf[2]) && std::isfinite(cf[3])) {
                    if (p.role == GxpParamRole::ColorScale) {
                        if (cf[0] >= 0.0f && cf[0] <= 4.0f && cf[1] >= 0.0f && cf[1] <= 4.0f &&
                            cf[2] >= 0.0f && cf[2] <= 4.0f && cf[3] >= 0.0f && cf[3] <= 4.0f) {
                            mat_col[0] *= cf[0]; mat_col[1] *= cf[1]; mat_col[2] *= cf[2]; mat_col[3] *= cf[3];
                        }
                    } else if (p.role == GxpParamRole::ShadowColor) {
                        std::memcpy(shadow_col, cf, sizeof(shadow_col));
                    } else if (p.role == GxpParamRole::FogColor) {
                        std::memcpy(fog_col, cf, sizeof(fog_col));
                        has_fog_col = true;
                    }
                }
            }
        }
    }

    bool is_ortho_ui = (!is_fbo_blit && use_wvp &&
                        std::fabs(wvp_mat[3]) < 1e-5f && std::fabs(wvp_mat[7]) < 1e-5f &&
                        std::fabs(wvp_mat[11]) < 1e-5f && std::fabs(wvp_mat[15] - 1.0f) < 1e-4f);
    // Apply Flash/2D UI animation m_Param[0] (xy=UV scroll offset, w=alpha) and m_Param[1] (rgb=color mul)
    if (is_ortho_ui && has_vs_mparam) {
        mat_col[0] *= std::clamp(vs_mparam1[0], 0.0f, 4.0f);
        mat_col[1] *= std::clamp(vs_mparam1[1], 0.0f, 4.0f);
        mat_col[2] *= std::clamp(vs_mparam1[2], 0.0f, 4.0f);
        mat_col[3] *= std::clamp(vs_mparam0[3], 0.0f, 4.0f);
        if (mat_col[3] <= 0.0001f) {
            return;
        }
        if (has_uv && (std::fabs(vs_mparam0[0]) > 1e-5f || std::fabs(vs_mparam0[1]) > 1e-5f)) {
            for (auto& ov : verts) {
                ov.uv[0] += vs_mparam0[0];
                ov.uv[1] += vs_mparam0[1];
            }
        }
    }
    // Apply animated VFX m_UVScale / m_UVOffset when present
    if (!is_fbo_blit && has_uv && has_uv_xform) {
        for (auto& ov : verts) {
            ov.uv[0] = ov.uv[0] * uv_scale[0] + uv_offset[0];
            ov.uv[1] = ov.uv[1] * uv_scale[1] + uv_offset[1];
        }
    }
    // Skip completely transparent draws (faded-out UI signs/banners/overlays)
    if (!is_fbo_blit && mat_col[3] <= 0.0001f) {
        return;
    }
    bool is_3d_draw = (!is_fbo_blit && !is_screen_space && (has_normal || has_skin || (use_wvp && has_world)));
    bool use_stage_shader = (is_3d_draw && !is_ortho_ui && !use_skin && (has_shadow_mat || has_fog_param || has_fog_col));
    bool use_cel_shader = (is_3d_draw && !use_stage_shader && (use_skin || has_normal));

    GLuint active_prog = m_default_shader_program;
    if (use_stage_shader && m_stage_shader_program) active_prog = m_stage_shader_program;
    else if (use_cel_shader && m_cel_shader_program) active_prog = m_cel_shader_program;
    glUseProgram(active_prog);

    const GLint flip_y = (m_active_fbo_va != 0) ? 1 : 0;
    // Detect Screen/Modulate blend modes (e.g. b=0x8457110f: ONE_MINUS_DST_COLOR, ONE_MINUS_SRC_ALPHA)
    // where Vita shaders output alpha-premultiplied RGB so transparent quad edges contribute zero color.
    uint32_t fp_binfo = (fp_it != m_fprogs.end()) ? fp_it->second.blend_info : 0;
    uint32_t fp_cfunc = (fp_binfo >> 8) & 0xFu;
    uint32_t fp_csrc  = (fp_binfo >> 16) & 0xFu;
    GLint premul_alpha = (!is_fbo_blit && fp_cfunc != 0 && (fp_csrc == 7u || fp_csrc == 6u)) ? 1 : 0;
    GLuint mask_gl = (!is_fbo_blit && mask_tex_unit >= 0 && mask_tex_unit < 16 && m_current_ftextures[mask_tex_unit] != 0)
                         ? ensure_texture_uploaded(m_current_ftextures[mask_tex_unit], mem_base)
                         : 0;
    GLint loc_tex = -1, loc_has_tex = -1;
    if (active_prog == m_default_shader_program) {
        if (use_wvp) glUniformMatrix4fv(m_def_loc.uWVP, 1, GL_FALSE, wvp_mat);
        glUniform1i(m_def_loc.uScreenSpace, is_screen_space ? 1 : 0);
        glUniform1i(m_def_loc.uUseWVP, use_wvp);
        // Remap Vita [0,1] NDC Z -> OpenGL [-1,1] for 3D VFX/particles/billboards
        glUniform1i(m_def_loc.uRemapDepth, (!is_screen_space && use_wvp && !is_ortho_ui) ? 1 : 0);
        glUniform1i(m_def_loc.uFlipY, flip_y);
        glUniform4fv(m_def_loc.uMatColor, 1, mat_col);
        glUniform1i(m_def_loc.uPremulAlpha, premul_alpha);
        if (mask_gl != 0) {
            glActiveTexture(GL_TEXTURE2);
            glBindTexture(GL_TEXTURE_2D, mask_gl);
            glUniform1i(m_def_loc.uMaskTexture, 2);
            glUniform1i(m_def_loc.uHasMaskTexture, 1);
        } else {
            glUniform1i(m_def_loc.uHasMaskTexture, 0);
        }
        loc_tex = m_def_loc.uTexture;
        loc_has_tex = m_def_loc.uHasTexture;
    } else if (active_prog == m_stage_shader_program) {
        if (use_wvp) glUniformMatrix4fv(m_stage_loc.uWVP, 1, GL_FALSE, wvp_mat);
        glUniformMatrix4fv(m_stage_loc.uModel, 1, GL_FALSE, world_mat);
        glUniformMatrix4fv(m_stage_loc.uShadowMat, 1, GL_FALSE, shadow_mat);
        GLuint shadow_gl = (shadow_tex_unit >= 0 && shadow_tex_unit < 16 && m_current_ftextures[shadow_tex_unit] != 0)
                               ? ensure_texture_uploaded(m_current_ftextures[shadow_tex_unit], mem_base)
                               : 0;
        if (has_shadow_mat && shadow_gl != 0) {
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, shadow_gl);
            glUniform1i(m_stage_loc.uShadowMap, 1);
            glUniform1i(m_stage_loc.uUseShadow, 1);
        } else {
            glUniform1i(m_stage_loc.uUseShadow, 0);
        }
        glUniform4fv(m_stage_loc.uShadowColor, 1, shadow_col);
        glUniform1i(m_stage_loc.uUseFog, (has_fog_param && has_fog_col) ? 1 : 0);
        glUniform4fv(m_stage_loc.uFogColor, 1, fog_col);
        glUniform4fv(m_stage_loc.uFogParam, 1, fog_param);
        glUniform3fv(m_stage_loc.uEyePos, 1, eye_pos);
        glUniform3f(m_stage_loc.uLightDir, 0.4f, 0.85f, 0.35f);
        glUniform1i(m_stage_loc.uAlphaTest, m_depth_write ? 1 : 0);
        glUniform1i(m_stage_loc.uFlipY, flip_y);
        glUniform4fv(m_stage_loc.uMatColor, 1, mat_col);
        loc_tex = m_stage_loc.uTexture;
        loc_has_tex = m_stage_loc.uHasTexture;
    } else if (active_prog == m_cel_shader_program) {
        if (use_wvp) glUniformMatrix4fv(m_cel_loc.uWVP, 1, GL_FALSE, wvp_mat);
        glUniformMatrix4fv(m_cel_loc.uModel, 1, GL_FALSE, world_mat);
        glUniform1i(m_cel_loc.uUseSkin, use_skin);
        // Remap Vita [0,1] NDC Z -> OpenGL [-1,1] for 3D perspective draws so characters match 3D stage depth!
        glUniform1i(m_cel_loc.uRemapDepth, (!is_ortho_ui) ? 1 : 0);
        glUniform1f(m_cel_loc.uOutlineWidth, is_outline_pass ? outline_width : 0.0f);
        if (use_skin && uploaded_bones > 0) {
            glUniformMatrix4fv(m_cel_loc.uBones, 64, GL_FALSE, bones_data);
        }
        // Never apply 3D directional/cel lighting to orthographic 2D/UI/Flash animations
        glUniform1i(m_cel_loc.uUseLighting, (!is_ortho_ui && has_normal) ? 1 : 0);
        // Skinned anime characters store outline/shadow bias in vertex color (often 0,0,0,1), not diffuse tint
        glUniform1i(m_cel_loc.uIgnoreVertColor, (!is_ortho_ui && use_skin) ? 1 : 0);
        glUniform1i(m_cel_loc.uIsOutline, (!is_ortho_ui && is_outline_pass) ? 1 : 0);
        glUniform3fv(m_cel_loc.uColorAdd, 1, color_add);
        glUniform3fv(m_cel_loc.uEyePos, 1, eye_pos);
        glUniform3f(m_cel_loc.uLightDir, 0.4f, 0.85f, 0.35f);
        glUniform1i(m_cel_loc.uAlphaTest, (!is_ortho_ui && m_depth_write) ? 1 : 0);
        glUniform1i(m_cel_loc.uFlipY, flip_y);
        glUniform4fv(m_cel_loc.uMatColor, 1, mat_col);
        glUniform1i(m_cel_loc.uPremulAlpha, premul_alpha);
        if (mask_gl != 0) {
            glActiveTexture(GL_TEXTURE2);
            glBindTexture(GL_TEXTURE_2D, mask_gl);
            glUniform1i(m_cel_loc.uMaskTexture, 2);
            glUniform1i(m_cel_loc.uHasMaskTexture, 1);
        } else {
            glUniform1i(m_cel_loc.uHasMaskTexture, 0);
        }
        loc_tex = m_cel_loc.uTexture;
        loc_has_tex = m_cel_loc.uHasTexture;
    }

    if (is_fbo_blit) {
        float max_v = 0.0f;
        for (const auto& ov : verts) {
            if (ov.uv[1] > max_v) max_v = ov.uv[1];
        }
        if (max_v > 0.01f && max_v <= 0.55f) {
            for (auto& ov : verts) ov.uv[1] *= 2.0f;
        }
    }

    uint32_t bound_tex_va = (tex_unit < 16 && m_current_ftextures[tex_unit] != 0)
                                ? m_current_ftextures[tex_unit]
                                : m_current_ftextures[0];
    GLuint gl_tex = has_uv ? ensure_texture_uploaded(bound_tex_va, mem_base) : 0;
    if (is_real_tex && has_uv) m_drew_real_tex_this_frame = true;
    if (gl_tex != 0) {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, gl_tex);
        glUniform1i(loc_tex, 0);
        glUniform1i(loc_has_tex, 1);
    } else {
        glUniform1i(loc_has_tex, 0);
    }

    GLint base_vertex = 0;
    size_t draw_ebo_off = 0;
    if (cached_vao != 0) {
        glBindVertexArray(cached_vao);
    } else if (mesh_cache_eligible && !is_fbo_blit && !is_screen_space && !is_ortho_ui && !has_vs_mparam && mask_tex_unit < 0 && (has_normal || has_skin) && !has_uv_xform) {
        // Evict stale entries if cache grows above 2048 meshes (throttled to once every 60 frames)
        static uint64_t s_last_mesh_evict_frame = 0;
        if (m_mesh_cache.size() >= 2048 && m_frame_count >= s_last_mesh_evict_frame + 60) {
            s_last_mesh_evict_frame = m_frame_count;
            for (auto it = m_mesh_cache.begin(); it != m_mesh_cache.end(); ) {
                if (m_frame_count > it->second.last_used_frame + 300) {
                    if (it->second.vao) glDeleteVertexArrays(1, &it->second.vao);
                    if (it->second.vbo) glDeleteBuffers(1, &it->second.vbo);
                    if (it->second.ebo) glDeleteBuffers(1, &it->second.ebo);
                    it = m_mesh_cache.erase(it);
                } else {
                    ++it;
                }
            }
        }
        auto old_it = m_mesh_cache.find(mesh_key);
        if (old_it != m_mesh_cache.end()) {
            if (old_it->second.vao) glDeleteVertexArrays(1, &old_it->second.vao);
            if (old_it->second.vbo) glDeleteBuffers(1, &old_it->second.vbo);
            if (old_it->second.ebo) glDeleteBuffers(1, &old_it->second.ebo);
            m_mesh_cache.erase(old_it);
        }
        StaticMeshEntry entry;
        entry.sig_hash = mesh_sig;
        entry.last_used_frame = m_frame_count;
        entry.has_uv = has_uv;
        entry.has_normal = has_normal;
        entry.has_skin = has_skin;
        glGenVertexArrays(1, &entry.vao);
        glGenBuffers(1, &entry.vbo);
        glGenBuffers(1, &entry.ebo);
        glBindVertexArray(entry.vao);
        glBindBuffer(GL_ARRAY_BUFFER, entry.vbo);
        glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(verts.size() * sizeof(OutVert)), verts.data(), GL_STATIC_DRAW);
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(OutVert), (void*)offsetof(OutVert, pos));
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(OutVert), (void*)offsetof(OutVert, uv));
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(OutVert), (void*)offsetof(OutVert, col));
        glEnableVertexAttribArray(2);
        glVertexAttribPointer(3, 3, GL_FLOAT, GL_FALSE, sizeof(OutVert), (void*)offsetof(OutVert, norm));
        glEnableVertexAttribArray(3);
        glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, sizeof(OutVert), (void*)offsetof(OutVert, bweight));
        glEnableVertexAttribArray(4);
        glVertexAttribPointer(5, 4, GL_FLOAT, GL_FALSE, sizeof(OutVert), (void*)offsetof(OutVert, bindices));
        glEnableVertexAttribArray(5);
        glVertexAttribPointer(6, 2, GL_FLOAT, GL_FALSE, sizeof(OutVert), (void*)offsetof(OutVert, uv2));
        glEnableVertexAttribArray(6);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, entry.ebo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(indices.size() * sizeof(uint32_t)), indices.data(), GL_STATIC_DRAW);
        cached_vao = entry.vao;
        m_mesh_cache.emplace(mesh_key, entry);
    } else {
        static bool s_vao_init = false;
        static size_t s_vbo_cap = 0;
        static size_t s_vbo_off = 0;
        static size_t s_ebo_cap = 0;
        static size_t s_ebo_off = 0;
        glBindVertexArray(m_default_vao);
        glBindBuffer(GL_ARRAY_BUFFER, m_default_vbo);
        const size_t vbo_bytes = verts.size() * sizeof(OutVert);
        const size_t vbo_stride = sizeof(OutVert);
        if (s_vbo_cap == 0 || vbo_bytes > s_vbo_cap) {
            s_vbo_cap = std::max<size_t>(vbo_bytes * 4, 8u * 1024u * 1024u);
            s_vbo_cap = ((s_vbo_cap + vbo_stride - 1) / vbo_stride) * vbo_stride;
            glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(s_vbo_cap), nullptr, GL_STREAM_DRAW);
            s_vbo_off = 0;
        } else if (s_vbo_off + vbo_bytes > s_vbo_cap) {
            glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(s_vbo_cap), nullptr, GL_STREAM_DRAW);
            s_vbo_off = 0;
        }
        base_vertex = static_cast<GLint>(s_vbo_off / vbo_stride);
        void* vbo_dst = glMapBufferRange(GL_ARRAY_BUFFER, static_cast<GLintptr>(s_vbo_off),
                                         static_cast<GLsizeiptr>(vbo_bytes),
                                         GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
        if (vbo_dst) {
            std::memcpy(vbo_dst, verts.data(), vbo_bytes);
            glUnmapBuffer(GL_ARRAY_BUFFER);
        } else {
            glBufferSubData(GL_ARRAY_BUFFER, static_cast<GLintptr>(s_vbo_off),
                            static_cast<GLsizeiptr>(vbo_bytes), verts.data());
        }
        s_vbo_off += vbo_bytes;

        if (!s_vao_init) {
            glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(OutVert), (void*)offsetof(OutVert, pos));
            glEnableVertexAttribArray(0);
            glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(OutVert), (void*)offsetof(OutVert, uv));
            glEnableVertexAttribArray(1);
            glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(OutVert), (void*)offsetof(OutVert, col));
            glEnableVertexAttribArray(2);
            glVertexAttribPointer(3, 3, GL_FLOAT, GL_FALSE, sizeof(OutVert), (void*)offsetof(OutVert, norm));
            glEnableVertexAttribArray(3);
            glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, sizeof(OutVert), (void*)offsetof(OutVert, bweight));
            glEnableVertexAttribArray(4);
            glVertexAttribPointer(5, 4, GL_FLOAT, GL_FALSE, sizeof(OutVert), (void*)offsetof(OutVert, bindices));
            glEnableVertexAttribArray(5);
            glVertexAttribPointer(6, 2, GL_FLOAT, GL_FALSE, sizeof(OutVert), (void*)offsetof(OutVert, uv2));
            glEnableVertexAttribArray(6);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m_default_ebo);
            s_vao_init = true;
        }

        const size_t ebo_bytes = indices.size() * sizeof(uint32_t);
        if (s_ebo_cap == 0 || ebo_bytes > s_ebo_cap) {
            s_ebo_cap = std::max<size_t>(ebo_bytes * 4, 4u * 1024u * 1024u);
            glBufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(s_ebo_cap), nullptr, GL_STREAM_DRAW);
            s_ebo_off = 0;
        } else if (s_ebo_off + ebo_bytes > s_ebo_cap) {
            glBufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(s_ebo_cap), nullptr, GL_STREAM_DRAW);
            s_ebo_off = 0;
        }
        draw_ebo_off = s_ebo_off;
        void* ebo_dst = glMapBufferRange(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLintptr>(s_ebo_off),
                                         static_cast<GLsizeiptr>(ebo_bytes),
                                         GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
        if (ebo_dst) {
            std::memcpy(ebo_dst, indices.data(), ebo_bytes);
            glUnmapBuffer(GL_ELEMENT_ARRAY_BUFFER);
        } else {
            glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLintptr>(s_ebo_off),
                            static_cast<GLsizeiptr>(ebo_bytes), indices.data());
        }
        s_ebo_off += ebo_bytes;
    }

    GLenum gl_prim = GL_TRIANGLES;
    switch (prim_type) {
        case 0x04000000u: gl_prim = GL_LINES; break;
        case 0x08000000u: gl_prim = GL_POINTS; break;
        case 0x0C000000u: gl_prim = GL_TRIANGLE_STRIP; break;
        case 0x10000000u: gl_prim = GL_TRIANGLE_FAN; break;
        default: gl_prim = GL_TRIANGLES; break;
    }

    // Apply 3D / 2D / FBO Blit pipeline state (Depth, Cull, Blend, Scissor)
    auto to_gl_blend_func = [](uint32_t fn) -> GLenum {
        switch (fn) {
            case 1: return GL_FUNC_ADD;
            case 2: return GL_FUNC_SUBTRACT;
            case 3: return GL_FUNC_REVERSE_SUBTRACT;
            case 4: return GL_MIN;
            case 5: return GL_MAX;
            default: return GL_FUNC_ADD;
        }
    };
    auto to_gl_blend_factor = [](uint32_t f) -> GLenum {
        switch (f) {
            case 0: return GL_ZERO;
            case 1: return GL_ONE;
            case 2: return GL_SRC_COLOR;
            case 3: return GL_ONE_MINUS_SRC_COLOR;
            case 4: return GL_SRC_ALPHA;
            case 5: return GL_ONE_MINUS_SRC_ALPHA;
            case 6: return GL_DST_COLOR;
            case 7: return GL_ONE_MINUS_DST_COLOR;
            case 8: return GL_DST_ALPHA;
            case 9: return GL_ONE_MINUS_DST_ALPHA;
            case 10: return GL_SRC_ALPHA_SATURATE;
            case 11: return GL_DST_ALPHA;
            default: return GL_ONE;
        }
    };

    if (is_fbo_blit) {
        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);
        glDisable(GL_STENCIL_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_BLEND);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    } else {
        auto to_gl_stencil_func = [](uint32_t f) -> GLenum {
            switch (f) {
                case 0x00000000u: return GL_NEVER;
                case 0x02000000u: return GL_LESS;
                case 0x04000000u: return GL_EQUAL;
                case 0x06000000u: return GL_LEQUAL;
                case 0x08000000u: return GL_GREATER;
                case 0x0A000000u: return GL_NOTEQUAL;
                case 0x0C000000u: return GL_GEQUAL;
                default:          return GL_ALWAYS;
            }
        };
        auto to_gl_stencil_op = [](uint32_t op) -> GLenum {
            uint32_t v = (op >> 16) & 0x7u;
            switch (v) {
                case 0: return GL_KEEP;
                case 1: return GL_ZERO;
                case 2: return GL_REPLACE;
                case 3: return GL_INCR;
                case 4: return GL_DECR;
                case 5: return GL_INVERT;
                case 6: return GL_INCR_WRAP;
                case 7: return GL_DECR_WRAP;
                default: return GL_KEEP;
            }
        };
        if (m_stencil_func != 0x0E000000u || m_stencil_wmask != 0) {
            glEnable(GL_STENCIL_TEST);
            glStencilFunc(to_gl_stencil_func(m_stencil_func), m_stencil_ref, m_stencil_cmask);
            glStencilOp(to_gl_stencil_op(m_stencil_sfail), to_gl_stencil_op(m_stencil_dfail), to_gl_stencil_op(m_stencil_dpass));
            glStencilMask(m_stencil_wmask);
        } else {
            glDisable(GL_STENCIL_TEST);
        }
        if (is_screen_space) {
            glDisable(GL_DEPTH_TEST);
            glDepthMask(GL_FALSE);
            glDisable(GL_CULL_FACE);
        } else {
            // Honor Vita's explicit SceGxmDepthFunc / DepthWrite for ALL non-screen-space draws
            // (UI sets GL_ALWAYS + dwrite=0; 3D stages & skybox quads set GL_LEQUAL!)
            glEnable(GL_DEPTH_TEST);
            GLenum dfunc = GL_LEQUAL;
            switch (m_depth_func) {
                case 0x00000000u: dfunc = GL_NEVER; break;
                case 0x00400000u: dfunc = GL_LESS; break;
                case 0x00800000u: dfunc = GL_EQUAL; break;
                case 0x00C00000u: dfunc = GL_LEQUAL; break;
                case 0x01000000u: dfunc = GL_GREATER; break;
                case 0x01400000u: dfunc = GL_NOTEQUAL; break;
                case 0x01800000u: dfunc = GL_GEQUAL; break;
                case 0x01C00000u: dfunc = GL_ALWAYS; break;
                default: dfunc = GL_LEQUAL; break;
            }
            glDepthFunc(dfunc);
            glDepthMask(m_depth_write ? GL_TRUE : GL_FALSE);
            if (is_outline_pass && !is_ortho_ui) {
                // Inverted-hull anime outline: always cull front faces and push slightly back in depth
                // so outline polygons never bleed onto the front of double-sided hair bangs.
                glEnable(GL_CULL_FACE);
                glCullFace((m_active_fbo_va != 0) ? GL_BACK : GL_FRONT);
                glEnable(GL_POLYGON_OFFSET_FILL);
                glPolygonOffset(3.0f, 6.0f);
            } else {
                glDisable(GL_POLYGON_OFFSET_FILL);
                if (is_3d_draw && m_cull_mode == 1) {
                    glEnable(GL_CULL_FACE);
                    glCullFace((m_active_fbo_va != 0) ? GL_FRONT : GL_BACK);
                } else if (is_3d_draw && m_cull_mode == 2) {
                    glEnable(GL_CULL_FACE);
                    glCullFace((m_active_fbo_va != 0) ? GL_BACK : GL_FRONT);
                } else {
                    glDisable(GL_CULL_FACE);
                }
            }
        }

        // Apply SceGxmBlendInfo from active fragment program
        uint32_t binfo = (fp_it != m_fprogs.end()) ? fp_it->second.blend_info : 0;
        bool fp_native_color = (fp_it != m_fprogs.end()) ? fp_it->second.uses_native_color : false;
        if (binfo != 0) {
            uint8_t cmask = static_cast<uint8_t>(binfo & 0xFFu);
            uint32_t cfunc = (binfo >> 8) & 0xFu;
            uint32_t afunc = (binfo >> 12) & 0xFu;
            uint32_t csrc = (binfo >> 16) & 0xFu;
            uint32_t cdst = (binfo >> 20) & 0xFu;
            uint32_t asrc = (binfo >> 24) & 0xFu;
            uint32_t adst = (binfo >> 28) & 0xFu;
            if (cmask != 0) {
                glColorMask((cmask & 0x02u) != 0, (cmask & 0x04u) != 0, (cmask & 0x08u) != 0, (cmask & 0x01u) != 0);
            } else {
                glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            }
            if (cfunc != 0 || afunc != 0) {
                glEnable(GL_BLEND);
                glBlendEquationSeparate(to_gl_blend_func(cfunc), to_gl_blend_func(afunc));
                glBlendFuncSeparate(
                    cfunc ? to_gl_blend_factor(csrc) : GL_ONE,
                    cfunc ? to_gl_blend_factor(cdst) : GL_ZERO,
                    afunc ? to_gl_blend_factor(asrc) : GL_ONE,
                    afunc ? to_gl_blend_factor(adst) : GL_ZERO
                );
            } else if (fp_native_color) {
                // Programmable blending (__nativecolor): Vita disables fixed-function blend because
                // the fragment shader blends directly with the framebuffer using src alpha.
                glEnable(GL_BLEND);
                glBlendEquation(GL_FUNC_ADD);
                glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            } else {
                glDisable(GL_BLEND);
            }
        } else {
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            if (!is_3d_draw) {
                glEnable(GL_BLEND);
                glBlendEquation(GL_FUNC_ADD);
                glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            } else {
                glDisable(GL_BLEND);
            }
        }

        if (!m_fragment_enable) {
            glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        }

        // Apply SceGxmRegionClip via glScissor (scaled to internal FBO resolution!)
        uint32_t target_w = 960, target_h = 544;
        float sc_x = 1.0f, sc_y = 1.0f;
        if (m_active_fbo_va != 0) {
            auto fbo_it = m_fbos.find(m_active_fbo_va);
            if (fbo_it != m_fbos.end()) {
                target_w = fbo_it->second.width;
                target_h = fbo_it->second.height;
                if (target_w > 0 && fbo_it->second.gl_width > 0)
                    sc_x = static_cast<float>(fbo_it->second.gl_width) / static_cast<float>(target_w);
                if (target_h > 0 && fbo_it->second.gl_height > 0)
                    sc_y = static_cast<float>(fbo_it->second.gl_height) / static_cast<float>(target_h);
            }
        }
        if (m_region_clip.x_max > m_region_clip.x_min && m_region_clip.y_max > m_region_clip.y_min &&
            (m_region_clip.x_min > 0 || m_region_clip.y_min > 0 ||
             m_region_clip.x_max < target_w || m_region_clip.y_max < target_h)) {
            uint32_t sx = std::min(m_region_clip.x_min, target_w);
            uint32_t sy_top = std::min(m_region_clip.y_min, target_h);
            uint32_t sw = std::min(m_region_clip.x_max, target_w) - sx;
            uint32_t sh = std::min(m_region_clip.y_max, target_h) - sy_top;
            if (sw > 0 && sh > 0) {
                GLint gl_sy = (m_active_fbo_va != 0)
                                  ? static_cast<GLint>(sy_top * sc_y + 0.5f)
                                  : static_cast<GLint>((target_h - (sy_top + sh)) * sc_y + 0.5f);
                glEnable(GL_SCISSOR_TEST);
                glScissor(static_cast<GLint>(sx * sc_x + 0.5f), gl_sy,
                          static_cast<GLsizei>(sw * sc_x + 0.5f), static_cast<GLsizei>(sh * sc_y + 0.5f));
            } else {
                glDisable(GL_SCISSOR_TEST);
            }
        } else {
            glDisable(GL_SCISSOR_TEST);
        }
    }

    glDrawElementsBaseVertex(gl_prim, static_cast<GLsizei>(index_count), GL_UNSIGNED_INT,
                             reinterpret_cast<const void*>(draw_ebo_off), base_vertex);

    if (m_active_fbo_va == 0 && is_fbo_blit) {
        m_drew_to_default_fb = true;
    }
}

void GPURenderer::begin_scene(uint32_t color_data_va, uint32_t width, uint32_t height, bool is_depth_only) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_initialized) return;
    ScopedGLContext gl_guard(m_window, m_gl_context);

    if (color_data_va >= 0x10000 && width > 0 && height > 0) {
        static GLint s_max_fbo_dim = 0;
        if (s_max_fbo_dim == 0) {
            GLint max_tex = 4096, max_rb = 4096;
            glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_tex);
            glGetIntegerv(GL_MAX_RENDERBUFFER_SIZE, &max_rb);
            s_max_fbo_dim = std::min(std::min(max_tex, max_rb), 4096);
            if (s_max_fbo_dim < 1024) s_max_fbo_dim = 1024;
        }
        float scale = is_depth_only ? 1.0f : m_render_scale.load(std::memory_order_acquire);
        uint32_t max_dim = static_cast<uint32_t>(s_max_fbo_dim);
        uint32_t gl_w = std::clamp<uint32_t>(static_cast<uint32_t>(width * scale + 0.5f), 1u, max_dim);
        uint32_t gl_h = std::clamp<uint32_t>(static_cast<uint32_t>(height * scale + 0.5f), 1u, max_dim);
        auto& fbo_st = m_fbos[color_data_va];
        if (fbo_st.fbo == 0 || fbo_st.width != width || fbo_st.height != height ||
            fbo_st.gl_width != gl_w || fbo_st.gl_height != gl_h) {
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            if (fbo_st.fbo == 0) glGenFramebuffers(1, &fbo_st.fbo);
            if (fbo_st.color_tex == 0) glGenTextures(1, &fbo_st.color_tex);
            if (fbo_st.depth_rb == 0) glGenRenderbuffers(1, &fbo_st.depth_rb);

            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, fbo_st.color_tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, gl_w, gl_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glBindTexture(GL_TEXTURE_2D, 0);

            glBindRenderbuffer(GL_RENDERBUFFER, fbo_st.depth_rb);
            glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, gl_w, gl_h);
            glBindRenderbuffer(GL_RENDERBUFFER, 0);

            glBindFramebuffer(GL_FRAMEBUFFER, fbo_st.fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, fbo_st.color_tex, 0);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, fbo_st.depth_rb);
            GLenum fb_status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
            if (fb_status != GL_FRAMEBUFFER_COMPLETE) {
                std::cerr << "[GPU-FBO] Incomplete FBO status=0x" << std::hex << fb_status << std::dec
                          << " (" << gl_w << "x" << gl_h << ")\n";
            }

            fbo_st.width = width;
            fbo_st.height = height;
            fbo_st.gl_width = gl_w;
            fbo_st.gl_height = gl_h;
            std::cout << "[GPU-FBO] Created/Resized " << (is_depth_only ? "Depth/Shadow " : "") << "FBO for data=0x"
                      << std::hex << color_data_va << std::dec << " (logical " << width << "x" << height
                      << " -> internal " << gl_w << "x" << gl_h << ")\n";
        }

        // MSAA 4x path: draw color scenes into multisample renderbuffer FBO, resolved to fbo_st.fbo on end_scene()
        bool use_msaa = (!is_depth_only && m_aa_mode.load(std::memory_order_acquire) == 3u);
        if (use_msaa) {
            static GLint s_max_samples = 0;
            if (s_max_samples == 0) {
                glGetIntegerv(GL_MAX_SAMPLES, &s_max_samples);
                if (s_max_samples < 1) s_max_samples = 1;
            }
            uint32_t samples = static_cast<uint32_t>(std::min<GLint>(4, s_max_samples));
            if (samples >= 2) {
                if (fbo_st.msaa_fbo == 0 || fbo_st.msaa_w != gl_w || fbo_st.msaa_h != gl_h || fbo_st.msaa_samples != samples) {
                    if (fbo_st.msaa_fbo == 0) glGenFramebuffers(1, &fbo_st.msaa_fbo);
                    if (fbo_st.msaa_color_rb == 0) glGenRenderbuffers(1, &fbo_st.msaa_color_rb);
                    if (fbo_st.msaa_depth_rb == 0) glGenRenderbuffers(1, &fbo_st.msaa_depth_rb);

                    glBindRenderbuffer(GL_RENDERBUFFER, fbo_st.msaa_color_rb);
                    glRenderbufferStorageMultisample(GL_RENDERBUFFER, static_cast<GLsizei>(samples), GL_RGBA8, gl_w, gl_h);
                    glBindRenderbuffer(GL_RENDERBUFFER, fbo_st.msaa_depth_rb);
                    glRenderbufferStorageMultisample(GL_RENDERBUFFER, static_cast<GLsizei>(samples), GL_DEPTH24_STENCIL8, gl_w, gl_h);
                    glBindRenderbuffer(GL_RENDERBUFFER, 0);

                    glBindFramebuffer(GL_FRAMEBUFFER, fbo_st.msaa_fbo);
                    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, fbo_st.msaa_color_rb);
                    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, fbo_st.msaa_depth_rb);
                    GLenum ms_status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
                    if (ms_status != GL_FRAMEBUFFER_COMPLETE) {
                        std::cerr << "[GPU-MSAA] Incomplete MSAA FBO status=0x" << std::hex << ms_status << std::dec << "\n";
                        use_msaa = false;
                    } else {
                        fbo_st.msaa_w = gl_w;
                        fbo_st.msaa_h = gl_h;
                        fbo_st.msaa_samples = samples;
                    }
                }
            } else {
                use_msaa = false;
            }
        }

        if (use_msaa) {
            glBindFramebuffer(GL_FRAMEBUFFER, fbo_st.msaa_fbo);
            glEnable(GL_MULTISAMPLE);
            m_active_fbo_is_msaa = true;
        } else {
            glBindFramebuffer(GL_FRAMEBUFFER, fbo_st.fbo);
            m_active_fbo_is_msaa = false;
        }
        glViewport(0, 0, gl_w, gl_h);
        m_active_fbo_va = color_data_va;
        if (!is_depth_only) {
            m_last_rendered_fbo_va = color_data_va;
        }
    } else {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, 960, 544);
        m_active_fbo_va = 0;
        m_active_fbo_is_msaa = false;
    }

    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    m_fragment_enable = true;
    m_stencil_func = 0x0E000000u;
    m_stencil_wmask = 0;
    if (!g_cleared_fbos_this_frame.count(m_active_fbo_va)) {
        glDepthMask(GL_TRUE);
        glStencilMask(0xFF);
        glClearDepth(1.0);
        glClearStencil(0);
        glClearColor(0.05f, 0.06f, 0.10f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        g_cleared_fbos_this_frame.insert(m_active_fbo_va);
    }
    std::memset(m_current_ftextures, 0, sizeof(m_current_ftextures));
}

void GPURenderer::save_debug_ppm(const char* filename) {
    const int w = 960;
    const int h = 544;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    std::vector<uint8_t> pixels(w * h * 3);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());

    std::ofstream f(filename, std::ios::binary);
    if (!f) return;
    f << "P6\n" << w << " " << h << "\n255\n";
    for (int y = h - 1; y >= 0; --y) {
        f.write(reinterpret_cast<const char*>(pixels.data() + y * w * 3), w * 3);
    }
    uint64_t non_bg = 0;
    uint64_t non_bw = 0;
    std::unordered_map<uint32_t, bool> unique_cols;
    for (size_t i = 0; i < pixels.size(); i += 3) {
        uint8_t r = pixels[i], g = pixels[i + 1], b = pixels[i + 2];
        if (r > 15 || g > 18 || b > 30) non_bg++;
        if (!((r == 0 && g == 0 && b == 0) || (r == 255 && g == 255 && b == 255))) non_bw++;
        if (unique_cols.size() < 4096) {
            unique_cols[(static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | b] = true;
        }
    }
    std::cout << std::dec << "[GPU] Saved " << filename << " (" << w << "x" << h << ") non_bg=" << non_bg
              << "/" << (w * h) << " non_bw=" << non_bw << " unique_colors=" << unique_cols.size() << "\n";
}

void GPURenderer::save_rgba_bmp(const std::string& path, const uint8_t* rgba, uint32_t w, uint32_t h) {
    if (!rgba || w == 0 || h == 0) return;
    std::error_code ec;
    auto parent = std::filesystem::path(path).parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent, ec);
    SDL_Surface* surf = SDL_CreateRGBSurfaceFrom(
        const_cast<uint8_t*>(rgba), static_cast<int>(w), static_cast<int>(h), 32, static_cast<int>(w * 4),
        0x000000FFu, 0x0000FF00u, 0x00FF0000u, 0xFF000000u
    );
    if (surf) {
        SDL_SaveBMP(surf, path.c_str());
        SDL_FreeSurface(surf);
        std::cout << std::dec << "[GPU] Saved texture " << path << " (" << w << "x" << h << ")\n";
    }
}

void GPURenderer::save_screenshot(const std::string& path) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_initialized) return;
    ScopedGLContext gl_guard(m_window, m_gl_context);
    save_screenshot_unlocked(path);
}

void GPURenderer::save_screenshot_unlocked(const std::string& path) {
    const int w = 960;
    const int h = 544;
    glFinish();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    std::vector<uint8_t> pixels(w * h * 4);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());

    std::vector<uint8_t> flipped(w * h * 4);
    for (int y = 0; y < h; ++y) {
        std::memcpy(flipped.data() + y * w * 4, pixels.data() + (h - 1 - y) * w * 4, w * 4);
    }

    std::error_code ec;
    auto parent = std::filesystem::path(path).parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent, ec);

    SDL_Surface* surf = SDL_CreateRGBSurfaceFrom(
        flipped.data(), w, h, 32, w * 4,
        0x000000FFu, 0x0000FF00u, 0x00FF0000u, 0xFF000000u
    );
    if (surf) {
        SDL_SaveBMP(surf, path.c_str());
        SDL_FreeSurface(surf);
    }

    uint64_t non_bg = 0;
    uint64_t non_bw = 0;
    std::unordered_map<uint32_t, bool> unique_cols;
    for (size_t i = 0; i < flipped.size(); i += 4) {
        uint8_t r = flipped[i], g = flipped[i + 1], b = flipped[i + 2];
        if (r > 15 || g > 18 || b > 30) non_bg++;
        if (!((r == 0 && g == 0 && b == 0) || (r == 255 && g == 255 && b == 255))) non_bw++;
        if (unique_cols.size() < 4096) {
            unique_cols[(static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | b] = true;
        }
    }
    std::cout << std::dec << "[GPU] Saved " << path << " (" << w << "x" << h << ") non_bg=" << non_bg
              << "/" << (w * h) << " non_bw=" << non_bw << " unique_colors=" << unique_cols.size() << "\n";
}

void GPURenderer::end_scene() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_initialized) return;
    ScopedGLContext gl_guard(m_window, m_gl_context);
    resolve_active_msaa_unlocked();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    m_active_fbo_va = 0;

    static const bool s_debug_captures = (std::getenv("SK_DEBUG_CAPTURES") != nullptr && std::string(std::getenv("SK_DEBUG_CAPTURES")) == "1");
    if (s_debug_captures) {
        static uint64_t s_scene_count = 0;
        s_scene_count++;
        if (!m_cap_criware_saved && m_drew_real_tex_this_frame && m_tex_dump_count >= 3) {
            m_pending_captures.push_back("captures/01_criware.bmp");
            m_cap_criware_saved = true;
        }
        if (!m_cap_after_intro_saved && s_scene_count == 130) {
            m_pending_captures.push_back("captures/02_after_intro.bmp");
            m_cap_after_intro_saved = true;
        }
        if (!m_cap_title_menu_saved && m_draws_this_frame >= 10) {
            std::cout << std::dec << "[GPU] Menu capture trigger: scene=" << s_scene_count
                      << " draws_in_frame=" << m_draws_this_frame << "\n";
            m_pending_captures.push_back("captures/03_title_menu.bmp");
            m_cap_title_menu_saved = true;
        }
        if (!m_cap_3d_title_saved && s_scene_count >= 355 && m_draws_this_frame >= 50) {
            std::cout << std::dec << "[GPU] 3D Title capture trigger: scene=" << s_scene_count
                      << " draws_in_frame=" << m_draws_this_frame << "\n";
            m_pending_captures.push_back("captures/04_3d_title.bmp");
            m_cap_3d_title_saved = true;
        }
        if (!m_cap_menu_nav_saved && s_scene_count == 400) {
            std::cout << std::dec << "[GPU] Menu Nav capture trigger: scene=" << s_scene_count
                      << " draws_in_frame=" << m_draws_this_frame << "\n";
            m_pending_captures.push_back("captures/05_menu_nav.bmp");
            m_cap_menu_nav_saved = true;
        }
        if (!m_cap_later_saved && s_scene_count == 350) {
            m_pending_captures.push_back("captures/04_later.bmp");
            m_cap_later_saved = true;
        }
        if (!m_cap_main_menu_saved && s_scene_count == 600) {
            std::cout << std::dec << "[GPU] Main Menu capture trigger: scene=" << s_scene_count
                      << " draws_in_frame=" << m_draws_this_frame << "\n";
            m_pending_captures.push_back("captures/06_main_menu.bmp");
            m_cap_main_menu_saved = true;
        }
        if (!m_cap_gameplay_saved && s_scene_count >= 715 && m_draws_this_frame >= 100) {
            std::cout << std::dec << "[GPU] 3D Scene capture trigger: scene=" << s_scene_count
                      << " draws_in_frame=" << m_draws_this_frame << "\n";
            m_pending_captures.push_back("captures/07_gameplay.bmp");
            m_cap_gameplay_saved = true;
        }
        if (s_scene_count == 770) m_pending_captures.push_back("captures/08_hub_scrolled.bmp");
        if (s_scene_count == 1000) m_pending_captures.push_back("captures/09_story_adv.bmp");
        if (s_scene_count == 1250) m_pending_captures.push_back("captures/10_story_stage.bmp");
        if (s_scene_count == 1420) m_pending_captures.push_back("captures/11_combat_3d.bmp");
    }

    m_draws_this_frame = 0;
    m_drew_real_tex_this_frame = false;
}

void GPURenderer::swap_buffers() {
    uint32_t fps_cap = m_fps_limit.load(std::memory_order_acquire);
    bool use_vsync = m_vsync.load(std::memory_order_acquire);

    // Pre-swap hybrid sleep + spin software frame pacer for unlocked-engine caps (e.g. 120 FPS).
    // (30 FPS and non-VSync 60 FPS are already paced pre-swap in sceDisplayWaitSetFrameBufMulti.)
    if (fps_cap > 0 && fps_cap != 30 && !(fps_cap == 60)) {
        auto frame_dur = std::chrono::microseconds(1000000 / fps_cap);
        m_next_frame_time += frame_dur;
        auto now = std::chrono::steady_clock::now();
        if (m_next_frame_time > now) {
            auto sleep_margin = std::chrono::microseconds(1500);
            if (m_next_frame_time - now > sleep_margin) {
                std::this_thread::sleep_until(m_next_frame_time - sleep_margin);
            }
            while (std::chrono::steady_clock::now() < m_next_frame_time) {
                std::this_thread::yield();
            }
        } else if (now - m_next_frame_time > frame_dur * 2) {
            m_next_frame_time = now;
        }
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_initialized || !m_window) return;
        ScopedGLContext gl_guard(m_window, m_gl_context);
        if (m_swap_interval_dirty.exchange(false, std::memory_order_acq_rel)) {
            if (fps_cap == 60 && use_vsync) {
                if (SDL_GL_SetSwapInterval(-1) != 0) SDL_GL_SetSwapInterval(1);
            } else {
                SDL_GL_SetSwapInterval(0);
            }
        }

        int dw = 960, dh = 544;
        SDL_GL_GetDrawableSize(m_window, &dw, &dh);
        if (dw <= 0) dw = 960;
        if (dh <= 0) dh = 544;

        const uint32_t aa_mode = m_aa_mode.load(std::memory_order_acquire);
        if (!m_drew_to_default_fb && m_last_rendered_fbo_va != 0 && m_fbos.count(m_last_rendered_fbo_va)) {
            int vx = 0, vy = 0, vw = dw, vh = dh;
            constexpr float target_aspect = 960.0f / 544.0f;
            float win_aspect = static_cast<float>(dw) / static_cast<float>(dh);
            if (win_aspect > target_aspect + 0.005f) {
                vw = static_cast<int>(dh * target_aspect + 0.5f);
                vx = (dw - vw) / 2;
            } else if (win_aspect < target_aspect - 0.005f) {
                vh = static_cast<int>(dw / target_aspect + 0.5f);
                vy = (dh - vh) / 2;
            }
            const auto& fbo_st = m_fbos[m_last_rendered_fbo_va];
            int src_w = static_cast<int>(fbo_st.gl_width ? fbo_st.gl_width : fbo_st.width);
            int src_h = static_cast<int>(fbo_st.gl_height ? fbo_st.gl_height : fbo_st.height);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
            glDisable(GL_SCISSOR_TEST);
            glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            if (aa_mode == 1u || aa_mode == 2u) {
                // Apply post-process FXAA or 3-pass SMAA at full internal resolution, flipping Vita Y to GL Y
                present_with_aa(fbo_st.color_tex, src_w, src_h, vx, vy, vw, vh, aa_mode, true);
            } else {
                glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_st.fbo);
                // FBO is rendered with uFlipY=1 (top-down Vita convention), so flip Y when blitting directly to default FB
                glBlitFramebuffer(0, src_h, src_w, 0, vx, vy, vx + vw, vy + vh, GL_COLOR_BUFFER_BIT, GL_LINEAR);
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
            }
        } else if (m_drew_to_default_fb && (aa_mode == 1u || aa_mode == 2u)) {
            ensure_aa_src_target(static_cast<uint32_t>(dw), static_cast<uint32_t>(dh));
            glDisable(GL_SCISSOR_TEST);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, m_aa_src_fbo);
            glBlitFramebuffer(0, 0, dw, dh, 0, 0, dw, dh, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            present_with_aa(m_aa_src_tex, dw, dh, 0, 0, dw, dh, aa_mode, false);
        }
        if (!m_pending_captures.empty()) {
            for (const auto& path : m_pending_captures) {
                save_screenshot_unlocked(path);
            }
            m_pending_captures.clear();
        }
        {
            std::lock_guard<std::mutex> olk(m_overlay_mtx);
            static const bool s_capture_ui = (std::getenv("SK_CAPTURE_UI") != nullptr && std::string(std::getenv("SK_CAPTURE_UI")) == "1");
            if (s_capture_ui && (m_frame_count == 60 || m_frame_count == 70 || m_frame_count == 80 || m_frame_count == 90)) {
                if (!m_overlay.is_open()) m_overlay.toggle();
                if (m_frame_count == 60) m_overlay.set_tab(OverlayMenu::Tab::Graphics);
                if (m_frame_count == 70) m_overlay.set_tab(OverlayMenu::Tab::Mods);
                if (m_frame_count == 80) m_overlay.set_tab(OverlayMenu::Tab::Saves);
                if (m_frame_count == 90) m_overlay.set_tab(OverlayMenu::Tab::Controller);
            }
            m_overlay.render(dw, dh, m_current_fps);
            if (s_capture_ui && (m_frame_count == 60 || m_frame_count == 70 || m_frame_count == 80 || m_frame_count == 90)) {
                glFinish();
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                std::vector<uint8_t> px(dw * dh * 4), flipped(dw * dh * 4);
                glPixelStorei(GL_PACK_ALIGNMENT, 1);
                glReadPixels(0, 0, dw, dh, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
                for (int y = 0; y < dh; ++y)
                    std::memcpy(flipped.data() + y * dw * 4, px.data() + (dh - 1 - y) * dw * 4, dw * 4);
                const char* name = (m_frame_count == 60) ? "captures/ui_graphics.bmp"
                                 : (m_frame_count == 70) ? "captures/ui_mods.bmp"
                                 : (m_frame_count == 80) ? "captures/ui_saves.bmp"
                                                         : "captures/ui_controller.bmp";
                save_rgba_bmp(name, flipped.data(), static_cast<uint32_t>(dw), static_cast<uint32_t>(dh));
            }
        }
        m_drew_to_default_fb = false;
        g_cleared_fbos_this_frame.clear();
        SDL_GL_SwapWindow(m_window);

        // Count real presented frames (not per-FBO end_scene passes) for accurate FPS reporting
        m_frame_count++;
        auto now = std::chrono::steady_clock::now();
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_last_stat_time).count();
        if (elapsed_ms >= 1000) {
            uint64_t df = m_frame_count - m_last_stat_frame;
            m_current_fps = static_cast<uint32_t>((df * 1000 + elapsed_ms / 2) / elapsed_ms);
            m_last_stat_frame = m_frame_count;
            uint32_t cur_cap = m_fps_limit.load(std::memory_order_acquire);
            std::string cap_str = (cur_cap == 0) ? "Illimité" : (std::to_string(cur_cap) + " FPS");
            std::string title = "Senran Kagura: Estival Versus — " + std::to_string(m_current_fps) + " FPS (" + cap_str + ") | " +
                                std::to_string(dw) + "x" + std::to_string(dh) + " | F11: Plein écran | F5: FPS";
            {
                std::lock_guard<std::mutex> tlk(m_title_mtx);
                m_pending_title = std::move(title);
            }
            std::cout << std::dec << "[GPU] frame=" << m_frame_count
                      << " fps=" << m_current_fps
                      << " draws=" << m_draw_count
                      << " verts=" << m_vert_count
                      << " textures=" << m_textures.size()
                      << " shaders=" << (m_vprogs.size() + m_fprogs.size())
                      << " fbos=" << m_fbos.size() << "\n";
            m_last_stat_time = now;
        }
    }
}
