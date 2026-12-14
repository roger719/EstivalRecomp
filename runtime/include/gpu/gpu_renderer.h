#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <unordered_map>
#include <mutex>
#include <atomic>
#include <chrono>
#include <iostream>
#include <cstring>
#include <cmath>

#include <SDL2/SDL.h>
#if defined(__SWITCH__)
#include <switch.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <glad/glad.h>
#else
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>
#endif
#include "gpu/overlay_menu.h"

struct GxmCtrlState {
    uint32_t buttons = 0;
    uint8_t lx = 0x80;
    uint8_t ly = 0x80;
    uint8_t rx = 0x80;
    uint8_t ry = 0x80;
};

struct GxmViewport {
    float x = 0.0f;
    float y = 0.0f;
    float width = 960.0f;
    float height = 544.0f;
    float nearz = 0.5f; // SceGxm zOffset (0.5 => OpenGL [-1,1] NDC Z; 0.0 => D3D [0,1] NDC Z)
    float farz = 0.5f;  // SceGxm zScale  (0.5 => OpenGL [-1,1] NDC Z; 1.0 => D3D [0,1] NDC Z)
};

struct GxmRegionClip {
    uint32_t x_min = 0;
    uint32_t y_min = 0;
    uint32_t x_max = 960;
    uint32_t y_max = 544;
};

struct GxmAttrDesc {
    uint16_t stream_index = 0;
    uint16_t offset = 0;
    uint8_t format = 0;
    uint8_t component_count = 0;
    uint16_t reg_index = 0;
};

struct GxmStreamDesc {
    uint16_t stride = 0;
    uint16_t index_source = 0;
};

enum class GxpParamRole : uint8_t {
    None = 0,
    BoneMatrix,
    ShadowMatrix,
    WvpMatrix,
    ViewProjMatrix,
    ProjMatrix,
    ViewMatrix,
    WorldMatrix,
    ColorScale,
    EyePos,
    FogParam,
    OutlineParam,
    VsParamArray,
    UvOffset,
    UvScale,
    UvOffset2,
    UvScale2,
    AlphaParam,
    RendOffset,
    FpParamArray,
    CharaParam,
    ShadowSampler,
    MaskSampler,
    HeightSampler,
    BreakSampler,
    BlendSampler,
    PrimarySampler,
    ShadowColor,
    FogColor,
};

struct GxpParamInfo {
    std::string name;
    uint8_t category = 0;      // 0=ATTR, 1=UNIFORM, 2=SAMPLER, 3=AUX, 4=UBUF
    uint8_t type = 0;          // 0=F32, 1=F16, ...
    uint8_t comp_count = 0;
    uint8_t container_idx = 0; // 0..13=ubuf slot, 14=default ubuf
    uint8_t semantic = 0;      // 4=BLENDINDICES, 5=BLENDWEIGHT, 6=COLOR, 9=NORMAL, 11=POSITION, 14=TEXCOORD
    uint8_t semantic_idx = 0;
    GxpParamRole role = GxpParamRole::None;
    uint32_t array_size = 1;
    uint32_t res_index = 0;
};

struct GxmResolvedAttr {
    uint16_t stream_index = 0;
    uint16_t offset = 0;
    uint16_t stride = 0;
    uint8_t format = 0;
    uint8_t comp_count = 0;
    uint8_t kind = 0; // 1=POS, 2=UV0, 3=COL, 4=NORM, 5=BWGT, 6=BIDX, 7=UV2
};

struct GxmVertexProgramState {
    uint32_t prog_va = 0;
    uint32_t gxp_va = 0;
    std::vector<GxmAttrDesc> attributes;
    std::vector<GxmStreamDesc> streams;
    std::vector<GxpParamInfo> params;
    std::vector<GxpParamInfo> active_uniforms;
    std::vector<GxmResolvedAttr> resolved_attrs;
    bool has_uv = false;
    bool has_normal = false;
    bool has_skin = false;
    bool has_uv2 = false;
    bool has_uv2_xform_param = false;
};

struct GxmFragmentProgramState {
    uint32_t prog_va = 0;
    uint32_t gxp_va = 0;
    uint32_t blend_info = 0;
    bool uses_native_color = false;
    std::vector<GxpParamInfo> params;
    std::vector<GxpParamInfo> active_params;
};

struct GxmTextureState {
    uint32_t data_va = 0;
    uint32_t palette_va = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    uint32_t format = 0;
    uint32_t type = 0;
    uint8_t u_addr_mode = 0; // SceGxmTextureAddrMode (0=REPEAT, 1=MIRROR, 2=CLAMP, 3=MIRROR_CLAMP, 5/7=CLAMP_BORDER)
    uint8_t v_addr_mode = 0;
    bool wrap_dirty = true;
    bool is_button_icon_tex = false;
    GLuint gl_tex_id = 0;
    bool uploaded = false;
    uint64_t content_hash = 0;
    uint64_t last_hash_frame = ~0ULL;
};

struct GxmFboState {
    GLuint fbo = 0;
    GLuint color_tex = 0;
    GLuint depth_rb = 0;
    GLuint msaa_fbo = 0;
    GLuint msaa_color_rb = 0;
    GLuint msaa_depth_rb = 0;
    uint32_t msaa_w = 0;
    uint32_t msaa_h = 0;
    uint32_t msaa_samples = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t gl_width = 0;
    uint32_t gl_height = 0;
};

class GPURenderer {
private:
#if defined(__SWITCH__)
    NWindow* m_nwin = nullptr;
    EGLDisplay m_egl_display = EGL_NO_DISPLAY;
    EGLContext m_egl_context = EGL_NO_CONTEXT;
    EGLSurface m_egl_surface = EGL_NO_SURFACE;
    PadState m_pad{};
    bool m_prev_touch_down = false;
    AppletOperationMode m_last_op_mode = AppletOperationMode_Handheld;
#else
    SDL_Window* m_window = nullptr;
    SDL_GLContext m_gl_context = nullptr;
#endif
    bool m_initialized = false;
    std::mutex m_mutex;

    GxmViewport m_viewport;
    GxmRegionClip m_region_clip;
    uint32_t m_current_vprog = 0;
    uint32_t m_current_fprog = 0;
    uint32_t m_current_vstreams[16] = {};
    uint32_t m_current_ftextures[16] = {};
    uint32_t m_current_vubuf = 0;
    uint32_t m_current_fubuf = 0;
    uint32_t m_vubufs[16] = {};
    uint32_t m_fubufs[16] = {};

    uint32_t m_depth_func = 0x00C00000u; // SCE_GXM_DEPTH_FUNC_LESS_EQUAL
    bool m_depth_write = true;
    uint32_t m_cull_mode = 0;            // SCE_GXM_CULL_NONE
    uint32_t m_stencil_func = 0x0E000000u; // SCE_GXM_STENCIL_FUNC_ALWAYS
    uint32_t m_stencil_sfail = 0;
    uint32_t m_stencil_dfail = 0;
    uint32_t m_stencil_dpass = 0;
    uint8_t  m_stencil_cmask = 0xFF;
    uint8_t  m_stencil_wmask = 0x00;
    uint8_t  m_stencil_ref = 0;
    bool     m_fragment_enable = true;

    std::unordered_map<uint32_t, GxmTextureState> m_textures;
    std::unordered_map<uint32_t, GxmVertexProgramState> m_vprogs;
    std::unordered_map<uint32_t, GxmFragmentProgramState> m_fprogs;
    std::unordered_map<uint32_t, GxmFboState> m_fbos;

    uint32_t m_active_fbo_va = 0;
    bool m_active_fbo_is_msaa = false;
    uint32_t m_last_rendered_fbo_va = 0;
    bool m_drew_to_default_fb = false;

    GLuint m_default_shader_program = 0; // 2D/UI & FBO blit shader
    GLuint m_stage_shader_program = 0;   // 3D Stage + Shadow Map + Fog shader
    GLuint m_cel_shader_program = 0;     // 3D Skinned Anime Cel-Shading + Rim shader

    // Anti-Aliasing post-process & MSAA resources (0=Off, 1=FXAA, 2=SMAA, 3=MSAA 4x)
    std::atomic<uint32_t> m_aa_mode{2};
    std::atomic<uint32_t> m_controller_layout{0}; // 0=PlayStation, 1=Xbox, 2=Nintendo, 3=Keyboard
    std::atomic<bool> m_swap_ab{false};           // Swap South/East (Confirm/Cancel)
    std::atomic<bool> m_cpu_boost{false};         // Switch: 1.78GHz CPU Boost toggle
    GLuint m_aa_quad_vao = 0;
    GLuint m_fxaa_prog = 0;
    GLuint m_smaa_edge_prog = 0;
    GLuint m_smaa_weight_prog = 0;
    GLuint m_smaa_blend_prog = 0;
    GLuint m_aa_edges_fbo = 0;
    GLuint m_aa_edges_tex = 0;
    GLuint m_aa_weights_fbo = 0;
    GLuint m_aa_weights_tex = 0;
    GLuint m_aa_src_fbo = 0;
    GLuint m_aa_src_tex = 0;
    uint32_t m_aa_fbo_w = 0;
    uint32_t m_aa_fbo_h = 0;
    uint32_t m_aa_src_w = 0;
    uint32_t m_aa_src_h = 0;
    struct AaLocs {
        GLint fxaa_tex = -1, fxaa_texel = -1, fxaa_flipy = -1;
        GLint edge_tex = -1, edge_texel = -1, edge_flipy = -1;
        GLint weight_tex = -1, weight_texel = -1, weight_flipy = -1;
        GLint blend_color = -1, blend_weight = -1, blend_texel = -1, blend_flipy = -1;
    } m_aa_loc;

    struct DefaultLocs {
        GLint uWVP = -1, uScreenSpace = -1, uUseWVP = -1, uRemapDepth = -1, uFlipY = -1, uMatColor = -1, uTexture = -1, uHasTexture = -1;
        GLint uMaskTexture = -1, uHasMaskTexture = -1, uPremulAlpha = -1, uAlphaRef = -1, uUvXform = -1;
    } m_def_loc;
    struct StageLocs {
        GLint uWVP = -1, uModel = -1, uShadowMat = -1, uShadowMap = -1, uUseShadow = -1, uShadowColor = -1;
        GLint uUseFog = -1, uFogColor = -1, uFogParam = -1, uEyePos = -1, uLightDir = -1, uAlphaTest = -1;
        GLint uRemapDepth = -1, uFlipY = -1, uMatColor = -1, uTexture = -1, uHasTexture = -1, uUvXform = -1;
    } m_stage_loc;
    struct CelLocs {
        GLint uWVP = -1, uModel = -1, uUseSkin = -1, uRemapDepth = -1, uOutlineWidth = -1, uBones = -1;
        GLint uUseLighting = -1, uIgnoreVertColor = -1, uIsOutline = -1, uColorAdd = -1, uEyePos = -1;
        GLint uLightDir = -1, uAlphaTest = -1, uFlipY = -1, uMatColor = -1, uTexture = -1, uHasTexture = -1;
        GLint uMaskTexture = -1, uHasMaskTexture = -1, uPremulAlpha = -1, uUvXform = -1;
        GLint uUseBreak = -1, uBreakTexture = -1, uHeightTexture = -1, uBreakWave = -1, uBreakEdgeColor = -1;
    } m_cel_loc;

    GLuint m_default_vao = 0;
    GLuint m_default_vbo = 0;
    GLuint m_default_ebo = 0;

    struct StaticMeshEntry {
        GLuint vao = 0;
        GLuint vbo = 0;
        GLuint ebo = 0;
        uint64_t sig_hash = 0;
        uint64_t last_used_frame = 0;
        bool has_uv = false;
        bool has_normal = false;
        bool has_skin = false;
        float uv2_y_min = 0.0f;
        float uv2_y_max = 0.0f;
    };
    std::unordered_map<uint64_t, StaticMeshEntry> m_mesh_cache;

    struct FrameBreakInfo {
        uint64_t frame = 0;
        float wave = 0.0f;
        float uv2_y_min = 0.0f;
        float uv2_y_max = 0.0f;
    };
    std::unordered_map<uint64_t, FrameBreakInfo> m_frame_break_map;

    uint64_t m_frame_count = 0;
    uint64_t m_draw_count = 0;
    uint64_t m_draws_this_frame = 0;
    bool m_drew_real_tex_this_frame = false;
    uint64_t m_vert_count = 0;
    bool m_ppm_120_saved = false;
    bool m_ppm_300_saved = false;
    bool m_ppm_title_saved = false;
    bool m_ppm_menu_saved = false;
    bool m_cap_criware_saved = false;
    bool m_cap_after_intro_saved = false;
    bool m_cap_title_menu_saved = false;
    bool m_cap_3d_title_saved = false;
    bool m_cap_menu_nav_saved = false;
    bool m_cap_later_saved = false;
    bool m_cap_main_menu_saved = false;
    bool m_cap_gameplay_saved = false;
    int m_tex_dump_count = 0;
    std::vector<std::string> m_pending_captures;
    std::chrono::steady_clock::time_point m_last_stat_time;
    SDL_GameController* m_controller = nullptr;
    std::mutex m_ctrl_mtx;
    GxmCtrlState m_ctrl_state;
    uint32_t m_kb_buttons = 0;
    bool m_kb_ls[4] = {}; // up, down, left, right
    bool m_kb_rs[4] = {}; // up, down, left, right

    std::atomic<float> m_render_scale{2.0f};
    uint32_t m_win_width = 1280;
    uint32_t m_win_height = 720;
    bool m_fullscreen = false;
    std::atomic<uint32_t> m_fps_limit{60}; // 0 = unlimited, 30, 60, 120
    std::atomic<bool> m_vsync{true};
    std::atomic<bool> m_swap_interval_dirty{true};
    uint64_t m_last_stat_frame = 0;
    uint32_t m_current_fps = 0;
    uint64_t m_perf_gl_ns = 0;
    uint64_t m_perf_swap_ns = 0;
    uint64_t m_perf_vtx_ns = 0;
    uint64_t m_perf_unif_ns = 0;
    uint64_t m_perf_drw_ns = 0;
    uint64_t m_perf_draws_accum = 0;

    // Bit-exact bone matrix palette cache (updated ONLY right after glUniformMatrix4fv(uBones))
    float m_prev_bones_raw[64 * 16] = {};
    uint32_t m_prev_bones_count = 0;
    uint32_t m_prev_bones_stride = 0;
    uint32_t m_prev_bones_uploaded_n = 0;
    bool m_prev_bones_valid = false;
    bool m_bones_gl_inited = false;

    struct GlStateCache {
        bool valid = false;
        GLuint prog = 0;
        GLuint vao = 0;
        int active_tex = -1;
        GLuint bound_tex[5] = {};
        bool depth_test = false;
        GLenum depth_func = GL_LEQUAL;
        bool depth_mask = true;
        bool cull_face = false;
        GLenum cull_mode = GL_BACK;
        bool poly_offset = false;
        bool stencil_test = false;
        GLenum stencil_func = GL_ALWAYS;
        GLint stencil_ref = 0;
        GLuint stencil_cmask = 0xFFu;
        GLenum stencil_sfail = GL_KEEP;
        GLenum stencil_dfail = GL_KEEP;
        GLenum stencil_dpass = GL_KEEP;
        GLuint stencil_wmask = 0;
        bool blend = false;
        GLenum blend_eq_rgb = GL_FUNC_ADD;
        GLenum blend_eq_a = GL_FUNC_ADD;
        GLenum blend_srgb = GL_ONE;
        GLenum blend_drgb = GL_ZERO;
        GLenum blend_sa = GL_ONE;
        GLenum blend_da = GL_ZERO;
        uint8_t color_mask = 0x0Fu;
        bool scissor = false;
        GLint scissor_x = 0, scissor_y = 0;
        GLsizei scissor_w = 0, scissor_h = 0;
        void invalidate() {
            valid = false;
            prog = 0;
            vao = 0;
            active_tex = -1;
            for (int i = 0; i < 5; ++i) bound_tex[i] = 0;
        }
    } m_gl_cache;

    // Per-program uniform shadow caches (GL uniform values belong to each program object and
    // cannot be clobbered by other programs such as overlay or AA post-process).
    struct DefUnifCache {
        bool valid = false;
        float uWVP[16] = {};
        bool has_wvp = false;
        GLint uScreenSpace = -1, uUseWVP = -1, uRemapDepth = -1, uFlipY = -1;
        GLint uPremulAlpha = -1, uHasMaskTexture = -1, uHasTexture = -1;
        float uAlphaRef = -1.0f;
        float uMatColor[4] = {-1,-1,-1,-1};
        float uUvXform[4] = {1,1,0,0};
    } m_def_ucache;

    struct StageUnifCache {
        bool valid = false;
        float uWVP[16] = {}, uModel[16] = {}, uShadowMat[16] = {};
        bool has_wvp = false;
        GLint uUseShadow = -1, uUseFog = -1, uAlphaTest = -1, uRemapDepth = -1, uFlipY = -1, uHasTexture = -1;
        float uShadowColor[4] = {-1,-1,-1,-1}, uFogColor[4] = {-1,-1,-1,-1}, uFogParam[4] = {-1,-1,-1,-1};
        float uEyePos[3] = {-1e9f,-1e9f,-1e9f}, uMatColor[4] = {-1,-1,-1,-1};
        float uUvXform[4] = {1,1,0,0};
    } m_stage_ucache;

    struct CelUnifCache {
        bool valid = false;
        float uWVP[16] = {}, uModel[16] = {};
        bool has_wvp = false;
        GLint uUseSkin = -1, uRemapDepth = -1, uUseLighting = -1, uIgnoreVertColor = -1, uIsOutline = -1;
        GLint uAlphaTest = -1, uFlipY = -1, uPremulAlpha = -1, uHasMaskTexture = -1, uUseBreak = -1, uHasTexture = -1;
        float uOutlineWidth = -1.0f, uBreakWave = -1e9f;
        float uColorAdd[3] = {-1e9f,-1e9f,-1e9f}, uEyePos[3] = {-1e9f,-1e9f,-1e9f};
        float uMatColor[4] = {-1,-1,-1,-1}, uBreakEdgeColor[3] = {-1,-1,-1};
        float uUvXform[4] = {1,1,0,0};
    } m_cel_ucache;

    // Persistent-mapped double-half ring buffers for dynamic VBO/EBO (eliminates glMapBufferRange/Unmap per draw)
    uint8_t* m_persist_vbo_ptr = nullptr;
    size_t m_persist_vbo_half = 0;
    size_t m_persist_vbo_off = 0;
    int m_persist_vbo_cur_half = 0;
    GLsync m_persist_vbo_fence[2] = {nullptr, nullptr};

    uint8_t* m_persist_ebo_ptr = nullptr;
    size_t m_persist_ebo_half = 0;
    size_t m_persist_ebo_off = 0;
    int m_persist_ebo_cur_half = 0;
    GLsync m_persist_ebo_fence[2] = {nullptr, nullptr};
    bool m_persist_inited = false;
    bool m_persist_ok = false;
    std::string m_pending_title;
    std::mutex m_title_mtx;
    std::chrono::steady_clock::time_point m_next_frame_time;

    OverlayMenu m_overlay;
    std::mutex m_overlay_mtx;
    bool m_prev_menu_combo = false;
    bool m_prev_nav[8] = {}; // up, down, left, right, confirm, cancel, prev_tab, next_tab
    bool m_kb_tab_prev = false;
    bool m_kb_tab_next = false;
    bool m_kb_escape = false;
    bool m_was_renaming = false;
    std::string m_last_error;

public:
    static GPURenderer& instance();

    bool init(uint32_t width = 1280, uint32_t height = 720, bool fullscreen = false, uint32_t fps_limit = 60, bool vsync = true, float render_scale = 2.0f);
    void shutdown();
    const std::string& last_error() const { return m_last_error; }
    bool is_initialized() const { return m_initialized; }

    void set_render_scale(float scale);
    void set_fullscreen(bool fs);
    void set_fps_limit(uint32_t fps_limit);
    void set_vsync(bool vsync);
    void set_resolution(uint32_t width, uint32_t height);
    void set_aa_mode(uint32_t mode);
    void set_controller_layout(uint32_t layout);
    void set_swap_ab(bool swap_ab);
    void set_cpu_boost(bool enable);
    uint32_t get_aa_mode() const { return m_aa_mode.load(std::memory_order_acquire); }
    uint32_t get_controller_layout() const { return m_controller_layout.load(std::memory_order_acquire); }
    bool get_swap_ab() const { return m_swap_ab.load(std::memory_order_acquire); }
    uint32_t get_fps_limit() const { return m_fps_limit.load(std::memory_order_acquire); }
    bool get_vsync() const { return m_vsync.load(std::memory_order_acquire); }

    void pump_events();
    void poll_ctrl_state(GxmCtrlState& out);
    void poll_sdl_events(uint32_t& ctrl_buttons);

    void set_viewport(float x, float y, float w, float h, float nearz, float farz);
    void set_region_clip(uint32_t x_min, uint32_t y_min, uint32_t x_max, uint32_t y_max);

    void register_texture(uint32_t tex_va, uint32_t data_va, uint32_t w, uint32_t h, uint32_t stride, uint32_t format, uint32_t type, bool force_reupload = false);
    void invalidate_texture_data(uint32_t data_va);
    void set_texture_palette(uint32_t tex_va, uint32_t palette_va);
    void set_texture_addr_mode(uint32_t tex_va, bool is_v, uint32_t mode);
    void register_vertex_program(uint32_t prog_va, uint32_t gxp_va, const std::vector<GxmAttrDesc>& attrs, const std::vector<GxmStreamDesc>& streams, const uint8_t* mem_base = nullptr);
    void register_fragment_program(uint32_t prog_va, uint32_t gxp_va, uint32_t blend_info, const uint8_t* mem_base = nullptr);

    void set_vertex_program(uint32_t prog_va);
    void set_fragment_program(uint32_t prog_va);
    void set_vertex_stream(uint32_t stream_idx, uint32_t stream_va);
    void set_fragment_texture(uint32_t tex_idx, uint32_t tex_va);
    void set_vertex_uniform_buffer(uint32_t ubuf_va);
    void set_fragment_uniform_buffer(uint32_t ubuf_va);
    void set_vertex_uniform_buffer_slot(uint32_t slot, uint32_t ubuf_va);
    void set_fragment_uniform_buffer_slot(uint32_t slot, uint32_t ubuf_va);
    void set_depth_func(uint32_t func);
    void set_depth_write(uint32_t mode);
    void set_cull_mode(uint32_t mode);
    void set_stencil_func(uint32_t func, uint32_t sfail, uint32_t dfail, uint32_t dpass, uint8_t cmask, uint8_t wmask);
    void set_stencil_ref(uint8_t ref);
    void set_fragment_program_enable(bool enable);

    void draw(uint32_t prim_type, uint32_t index_type, uint32_t index_data_va, uint32_t index_count, const uint8_t* mem_base);
    void begin_scene(uint32_t color_data_va = 0, uint32_t width = 0, uint32_t height = 0, bool is_depth_only = false);
    void end_scene();
    void swap_buffers();
    void save_screenshot(const std::string& path);
    bool is_title_reached() const { return m_title_reached.load(std::memory_order_acquire); }

private:
    std::atomic<bool> m_title_reached{false};
    void make_gl_current_unlocked();
    void release_gl_current_unlocked();
    void get_drawable_size_unlocked(int& dw, int& dh) const;
    void save_screenshot_unlocked(const std::string& path);
    void save_rgba_bmp(const std::string& path, const uint8_t* rgba, uint32_t w, uint32_t h);
    void init_default_shaders();
    void init_aa_shaders();
    void ensure_aa_targets(uint32_t w, uint32_t h);
    void ensure_aa_src_target(uint32_t w, uint32_t h);
    void resolve_active_msaa_unlocked();
    void invalidate_button_textures();
    void present_with_aa(GLuint src_tex, int src_w, int src_h, int vx, int vy, int vw, int vh, uint32_t aa_mode, bool flip_y);
    GLuint ensure_texture_uploaded(uint32_t tex_va, const uint8_t* mem_base);
    void save_debug_ppm(const char* filename);
    static void unswizzle_morton(const uint8_t* src, uint8_t* dst, uint32_t width, uint32_t height, uint32_t bpp);
    static void untile_32x32(const uint8_t* src, uint8_t* dst, uint32_t width, uint32_t height, uint32_t bpp);
};
