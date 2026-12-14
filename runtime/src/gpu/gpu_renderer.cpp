#include "gpu/gpu_renderer.h"
#include "gpu/button_icons.h"
#include <fstream>
#include <algorithm>
#include <filesystem>
#include <unordered_set>
#include <thread>
#include <condition_variable>
#include <set>

namespace {
static std::thread::id g_gl_owner_thread{};
} // namespace

void GPURenderer::make_gl_current_unlocked() {
    auto self = std::this_thread::get_id();
    if (g_gl_owner_thread == self) return;
#if defined(__SWITCH__)
    if (m_egl_display != EGL_NO_DISPLAY && m_egl_surface != EGL_NO_SURFACE && m_egl_context != EGL_NO_CONTEXT) {
        eglMakeCurrent(m_egl_display, m_egl_surface, m_egl_surface, m_egl_context);
        g_gl_owner_thread = self;
    }
#else
    if (m_window && m_gl_context) {
        SDL_GL_MakeCurrent(m_window, m_gl_context);
        g_gl_owner_thread = self;
    }
#endif
}

void GPURenderer::release_gl_current_unlocked() {
#if defined(__SWITCH__)
    if (m_egl_display != EGL_NO_DISPLAY) {
        eglMakeCurrent(m_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
#else
    if (m_window) {
        SDL_GL_MakeCurrent(m_window, nullptr);
    }
#endif
    g_gl_owner_thread = {};
}

void GPURenderer::get_drawable_size_unlocked(int& dw, int& dh) const {
#if defined(__SWITCH__)
    dw = static_cast<int>(m_win_width > 0 ? m_win_width : 1280);
    dh = static_cast<int>(m_win_height > 0 ? m_win_height : 720);
#else
    if (m_window) {
        SDL_GL_GetDrawableSize(m_window, &dw, &dh);
    } else {
        dw = 960;
        dh = 544;
    }
#endif
}

#if defined(__SWITCH__)
extern void switch_set_boot_stage(const char* stage);
#endif

static std::mutex g_touch_mtx;
static uint32_t g_touch_count = 0;
static uint8_t g_touch_ids[8] = {};
static int16_t g_touch_xs[8] = {};
static int16_t g_touch_ys[8] = {};

uint32_t gpu_poll_touch_points(uint8_t ids[8], int16_t xs[8], int16_t ys[8]) {
    std::lock_guard<std::mutex> lk(g_touch_mtx);
    uint32_t n = g_touch_count;
    if (n > 8) n = 8;
    for (uint32_t i = 0; i < n; ++i) {
        ids[i] = g_touch_ids[i];
        xs[i]  = g_touch_xs[i];
        ys[i]  = g_touch_ys[i];
    }
    return n;
}

static inline float half_to_float(uint16_t h) {
#if defined(__aarch64__)
    __fp16 f16;
    std::memcpy(&f16, &h, 2);
    return static_cast<float>(f16);
#else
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
#endif
}

static inline void read_attr_vec4(const uint8_t* ptr, uint8_t fmt, uint8_t comp, float out[4]) {
    out[0] = 0.0f; out[1] = 0.0f; out[2] = 0.0f; out[3] = 1.0f;
    const uint8_t n = (comp < 4) ? comp : 4;
    switch (fmt) {
        case 9: // F32 (most common)
            std::memcpy(out, ptr, static_cast<size_t>(n) * 4u);
            break;
        case 8: { // F16
            uint16_t h[4];
            std::memcpy(h, ptr, static_cast<size_t>(n) * 2u);
            for (uint8_t c = 0; c < n; ++c) out[c] = half_to_float(h[c]);
            break;
        }
        case 4: // U8N
            for (uint8_t c = 0; c < n; ++c) out[c] = static_cast<float>(ptr[c]) * (1.0f / 255.0f);
            break;
        case 5: // S8N
            for (uint8_t c = 0; c < n; ++c) out[c] = std::clamp(static_cast<int8_t>(ptr[c]) * (1.0f / 127.0f), -1.0f, 1.0f);
            break;
        case 6: { // U16N
            uint16_t v[4];
            std::memcpy(v, ptr, static_cast<size_t>(n) * 2u);
            for (uint8_t c = 0; c < n; ++c) out[c] = static_cast<float>(v[c]) * (1.0f / 65535.0f);
            break;
        }
        case 7: { // S16N
            int16_t v[4];
            std::memcpy(v, ptr, static_cast<size_t>(n) * 2u);
            for (uint8_t c = 0; c < n; ++c) out[c] = std::clamp(static_cast<float>(v[c]) * (1.0f / 32767.0f), -1.0f, 1.0f);
            break;
        }
        case 0:
            for (uint8_t c = 0; c < n; ++c) out[c] = static_cast<float>(ptr[c]);
            break;
        case 1:
            for (uint8_t c = 0; c < n; ++c) out[c] = static_cast<float>(static_cast<int8_t>(ptr[c]));
            break;
        case 2: {
            uint16_t v[4];
            std::memcpy(v, ptr, static_cast<size_t>(n) * 2u);
            for (uint8_t c = 0; c < n; ++c) out[c] = static_cast<float>(v[c]);
            break;
        }
        case 3: {
            int16_t v[4];
            std::memcpy(v, ptr, static_cast<size_t>(n) * 2u);
            for (uint8_t c = 0; c < n; ++c) out[c] = static_cast<float>(v[c]);
            break;
        }
        default: break;
    }
}

static std::unordered_set<uint32_t> g_cleared_fbos_this_frame;

struct TexDataKey {
    uint32_t data_va;
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint32_t type;
    uint32_t palette_va;
    bool operator==(const TexDataKey& o) const {
        return data_va == o.data_va && width == o.width && height == o.height &&
               format == o.format && type == o.type && palette_va == o.palette_va;
    }
};
struct TexDataKeyHash {
    size_t operator()(const TexDataKey& k) const {
        uint64_t h = (static_cast<uint64_t>(k.data_va) << 32) ^ k.format;
        h ^= (static_cast<uint64_t>(k.width) << 16) ^ k.height;
        h ^= (static_cast<uint64_t>(k.type) << 1) ^ k.palette_va;
        return std::hash<uint64_t>{}(h);
    }
};
struct TexDataCacheEntry {
    GLuint gl_tex_id = 0;
    uint64_t content_hash = 0;
    uint64_t last_hash_frame = ~0ULL;
    uint64_t last_used_frame = 0;
};
static std::unordered_map<TexDataKey, TexDataCacheEntry, TexDataKeyHash> g_tex_data_cache;

#if defined(__SWITCH__)
static uint64_t g_perf_misc_ns = 0;
static uint64_t g_perf_tex_ns = 0;
static uint64_t g_perf_tex_uploads = 0;
static uint64_t g_perf_unpack_ns = 0;
static uint64_t g_perf_sync_ns = 0;
static uint64_t g_perf_dyn_verts = 0;
static uint64_t g_perf_cached_draws = 0;
static uint64_t g_perf_blit_ns = 0;
static uint64_t g_perf_newm_ns = 0;
static uint64_t g_perf_gldraw_ns = 0;

struct AsyncOutVert {
    float pos[4];
    float uv[2];
    float col[4];
    float norm[3];
    float bweight[4];
    float bindices[4];
    float uv2[2];
};

enum class AsyncCmdType : uint8_t {
    SetViewport = 0,
    BeginScene  = 1,
    EndScene    = 2,
    Draw        = 3,
    SwapBuffers = 4,
};

struct AsyncDrawData {
    GLuint active_prog = 0;
    GLenum gl_prim = GL_TRIANGLES;
    uint32_t index_count = 0;
    bool is_fbo_blit = false;
    bool is_screen_space = false;
    bool is_ortho_ui = false;
    bool is_3d_draw = false;
    bool is_outline_pass = false;
    bool has_uv = false;
    bool has_normal = false;
    bool has_skin = false;
    int use_wvp = 0;
    int use_skin = 0;
    bool has_shadow_mat = false;
    bool has_fog_param = false;
    bool has_fog_col = false;
    bool has_alpha_param = false;
    bool use_break_dissolve = false;
    GLint flip_y = 0;
    GLint remap_depth_3d = 0;
    GLint premul_alpha = 0;
    float outline_width = 0.0f;
    float alpha_ref = 0.0f;
    float break_wave = 0.0f;
    float wvp_mat[16] = {};
    float world_mat[16] = {};
    float shadow_mat[16] = {};
    float mat_col[4] = {};
    float shadow_col[4] = {};
    float fog_col[4] = {};
    float fog_param[4] = {};
    float uv_xform[4] = {1,1,0,0};
    float eye_pos[3] = {};
    float color_add[3] = {};
    float break_edge_col[3] = {};

    bool bones_dirty = false;
    uint32_t bones_offset = 0;
    uint32_t uploaded_bones = 0;

    uint32_t primary_tex_va = 0;
    uint32_t mask_tex_va = 0;
    uint32_t shadow_tex_va = 0;
    uint32_t break_tex_va = 0;
    uint32_t height_tex_va = 0;

    GLuint cached_vao = 0;
    uint32_t vert_offset = 0;
    uint32_t vert_count = 0;
    uint32_t idx_offset = 0;
    bool cache_new_mesh = false;
    bool raw_unpack = false;
    bool raw_has_uv2 = false;
    uint8_t raw_plan_count = 0;
    struct RawAttrPlan {
        uint32_t pool_off;
        uint16_t stride;
        uint8_t format;
        uint8_t comp_count;
        uint8_t kind;
    } raw_plans[12];
    uint64_t mesh_key = 0;
    uint64_t mesh_sig = 0;
    float uv2_ymin = 0.0f;
    float uv2_ymax = 0.0f;

    uint32_t depth_func = 0x00C00000u;
    bool depth_write = true;
    uint32_t cull_mode = 0;
    uint32_t stencil_func = 0x0E000000u;
    uint32_t stencil_sfail = 0;
    uint32_t stencil_dfail = 0;
    uint32_t stencil_dpass = 0;
    uint8_t stencil_cmask = 0xFF;
    uint8_t stencil_wmask = 0;
    uint8_t stencil_ref = 0;
    bool fragment_enable = true;
    uint32_t fp_blend_info = 0;
    bool fp_native_color = false;
    GxmRegionClip region_clip{};
    const uint8_t* mem_base = nullptr;
};

struct AsyncCmd {
    AsyncCmdType type = AsyncCmdType::Draw;
    uint32_t u0 = 0, u1 = 0, u2 = 0;
    bool b0 = false;
    float f0 = 0, f1 = 0, f2 = 0, f3 = 0, f4 = 0, f5 = 0;
};

struct AsyncFramePacket {
    std::vector<AsyncCmd> cmds;
    std::vector<AsyncDrawData> draws;
    std::vector<AsyncOutVert> verts_pool;
    std::vector<uint8_t> raw_verts_pool;
    std::vector<uint32_t> indices_pool;
    std::vector<float> bones_pool;

    void clear() {
        cmds.clear();
        draws.clear();
        verts_pool.clear();
        raw_verts_pool.clear();
        indices_pool.clear();
        bones_pool.clear();
    }
};

struct AsyncGlRuntime {
    AsyncFramePacket pkts[2];
    AsyncFramePacket photo_pkt;
    int rec_idx = 0;
    int submit_idx = -1;
    bool photo_ready = false;
    bool photo_busy = false;
    bool stop = false;
    std::atomic<bool> running{false};
    std::thread::id worker_id{};
    std::mutex mtx;
    std::condition_variable cv_worker;
    std::condition_variable cv_done;
    std::thread worker;
    std::mutex mesh_cache_mtx;
    std::mutex tex_mtx;
    std::mutex prog_mtx;
    struct DeferredMeshDel { GLuint vao, vbo, ebo; };
    std::vector<DeferredMeshDel> deferred_del_cur;
    std::vector<DeferredMeshDel> deferred_del_prev;

    // Guest-thread-private mirrors (never touched by Core 2)
    uint32_t guest_active_fbo_va = 0;
    GxmViewport guest_viewport{};
    std::unordered_set<uint32_t> guest_known_fbos;
    uint64_t guest_frame_count = 0;
    uint64_t guest_vtx_ticks = 0;
    uint64_t guest_unif_ticks = 0;
    uint64_t guest_draws_frame = 0;

    // Cross-thread perf accumulators (guest flushes once/frame, Core 2 reads & resets at 1 Hz)
    std::atomic<uint64_t> perf_vtx_ns{0};
    std::atomic<uint64_t> perf_unif_ns{0};
    std::atomic<uint64_t> perf_draws_accum{0};

    bool is_worker() const {
        return running.load(std::memory_order_acquire) && std::this_thread::get_id() == worker_id;
    }
};

static AsyncGlRuntime g_async_gl;

struct PhotoModeState {
    std::atomic<bool> active{false};
    std::mutex mtx;
    float yaw = 0.0f;
    float pitch = 0.0f;
    float roll = 0.0f;
    float pan_x = 0.0f;
    float pan_y = 0.0f;
    float dolly = 0.0f;
    float fov_scale = 1.0f;
    int filter_mode = 0;     // 0..8
    int blur_level = 0;      // 0..4
    int focus_level = 0;     // 0=Auto, 1..10
    int menu_sel = 0;        // 0..5
    bool hide_hud = true;
    bool show_help = true;
    bool capture_req = false;
    bool prev_r3 = false;
    bool prev_a = false;
    bool prev_b = false;
    bool prev_x = false;
    bool prev_y = false;
    bool prev_plus = false;
    bool prev_du = false;
    bool prev_dd = false;
    bool prev_dl = false;
    bool prev_dr = false;
    float flash_alpha = 0.0f;
    int toast_frames = 0;
    std::string toast_msg;
    uint32_t photo_seq = 1;

    void reset_camera() {
        yaw = pitch = roll = 0.0f;
        pan_x = pan_y = dolly = 0.0f;
        fov_scale = 1.0f;
    }

    void reset_all() {
        reset_camera();
        filter_mode = 0;
        blur_level = 0;
        focus_level = 0;
    }
};
static PhotoModeState g_photo_mode;

static void photo_mat4_mul(const float a[16], const float b[16], float out[16]) {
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
}

// Extract the world vertical axis (0, 1, 0) expressed in the initial game view space,
// so horizontal camera yaw always rotates cleanly around the true world vertical (zero horizon tilt).
static void extract_photo_world_up(const AsyncFramePacket& pkt, GLuint stage_prog, float up_out[3]) {
    up_out[0] = 0.0f; up_out[1] = 1.0f; up_out[2] = 0.0f;
    constexpr float aspect = 960.0f / 544.0f;
    constexpr float sy = 2.41421356f;
    constexpr float sx = sy / aspect;

    for (const auto& d : pkt.draws) {
        if (!d.is_3d_draw || d.is_ortho_ui || !d.use_wvp || d.is_fbo_blit) continue;
        if (stage_prog != 0 && d.active_prog != stage_prog) continue;
        const float* W = d.world_mat;
        float s0 = W[0]*W[0] + W[1]*W[1] + W[2]*W[2];
        float s1 = W[4]*W[4] + W[5]*W[5] + W[6]*W[6];
        float s2 = W[8]*W[8] + W[9]*W[9] + W[10]*W[10];
        if (s0 < 1e-5f || s1 < 1e-5f || s2 < 1e-5f) continue;
        float lx = W[1] / s0;
        float ly = W[5] / s1;
        float lz = W[9] / s2;
        const float* M = d.wvp_mat;
        float cx = M[0]*lx + M[4]*ly + M[8]*lz;
        float cy = M[1]*lx + M[5]*ly + M[9]*lz;
        float cw = M[3]*lx + M[7]*ly + M[11]*lz;
        float ux = cx / sx;
        float uy = cy / sy;
        float uz = -cw;
        float len = std::sqrt(ux*ux + uy*uy + uz*uz);
        if (len > 1e-4f && (uy / len) > 0.35f) {
            up_out[0] = ux / len;
            up_out[1] = uy / len;
            up_out[2] = uz / len;
            return;
        }
    }
}

static void build_photo_clip_matrix(float out[16], float yaw, float pitch, float roll,
                                    float cam_x, float cam_y, float cam_z, float fov_scale,
                                    bool is_d3d_depth, const float world_up[3]) {
    auto ident = [](float m[16]) {
        std::memset(m, 0, 64);
        m[0] = m[5] = m[10] = m[15] = 1.0f;
    };
    if (std::fabs(yaw) < 1e-5f && std::fabs(pitch) < 1e-5f && std::fabs(roll) < 1e-5f &&
        std::fabs(cam_x) < 1e-5f && std::fabs(cam_y) < 1e-5f && std::fabs(cam_z) < 1e-5f &&
        std::fabs(fov_scale - 1.0f) < 1e-5f) {
        ident(out);
        return;
    }
    // PS Vita perspective projection P_orig (aspect 960/544, fovY ~45 deg, near=0.1, far=10000)
    constexpr float aspect = 960.0f / 544.0f;
    constexpr float sy = 2.41421356f;
    constexpr float sx = sy / aspect;
    constexpr float zn = 0.1f, zf = 10000.0f;
    const float sz = is_d3d_depth ? (-zf / (zf - zn)) : (-(zf + zn) / (zf - zn));
    const float tz = is_d3d_depth ? (-(zf * zn) / (zf - zn)) : (-(2.0f * zf * zn) / (zf - zn));

    float P_new[16] = {};
    P_new[0]  = sx * fov_scale;
    P_new[5]  = sy * fov_scale;
    P_new[10] = sz;
    P_new[11] = -1.0f;
    P_new[14] = tz;

    float P_inv[16] = {};
    P_inv[0]  = 1.0f / sx;
    P_inv[5]  = 1.0f / sy;
    P_inv[11] = 1.0f / tz;
    P_inv[14] = -1.0f;
    P_inv[15] = sz / tz;

    // 6-DoF free camera in view space:
    // Yaw rotates around true world_up (Rodrigues) so the horizon stays strictly level even if the
    // initial game camera had a pitch tilt. Pitch then tilts around screen X, Roll around Z.
    float T_move[16];
    ident(T_move);
    T_move[12] = -cam_x;
    T_move[13] = -cam_y;
    T_move[14] = -cam_z;

    float cy = std::cos(yaw),   sy_r = std::sin(yaw);
    float cp = std::cos(pitch), sp_r = std::sin(pitch);
    float cr = std::cos(roll),  sr_r = std::sin(roll);

    const float ux = world_up[0], uy = world_up[1], uz = world_up[2];
    const float omc = 1.0f - cy;
    float Ry[16];
    ident(Ry);
    Ry[0]  = cy + ux*ux*omc;       Ry[4]  = ux*uy*omc - uz*sy_r;  Ry[8]  = ux*uz*omc + uy*sy_r;
    Ry[1]  = uy*ux*omc + uz*sy_r;  Ry[5]  = cy + uy*uy*omc;       Ry[9]  = uy*uz*omc - ux*sy_r;
    Ry[2]  = uz*ux*omc - uy*sy_r;  Ry[6]  = uz*uy*omc + ux*sy_r;  Ry[10] = cy + uz*uz*omc;

    float Rx[16], Rz[16];
    ident(Rx); Rx[5] = cp; Rx[6] = -sp_r; Rx[9] = sp_r; Rx[10] = cp;
    ident(Rz); Rz[0] = cr; Rz[1] = sr_r;  Rz[4] = -sr_r; Rz[5] = cr;

    float m1[16], m2[16], m3[16], m4[16];
    photo_mat4_mul(Ry, T_move, m1);
    photo_mat4_mul(Rx, m1, m2);
    photo_mat4_mul(Rz, m2, m3);
    photo_mat4_mul(P_new, m3, m4);
    photo_mat4_mul(m4, P_inv, out);
}

// Lazy-initialized OpenGL post-processing pipeline for Photo Mode (Color Filters + Depth-of-Field Bokeh)
struct PhotoPostGl {
    GLuint prog = 0;
    GLuint fbo = 0;
    GLuint color_tex = 0;
    GLuint depth_tex = 0;
    int tex_w = 0, tex_h = 0;
    GLint loc_color = -1;
    GLint loc_depth = -1;
    GLint loc_texel = -1;
    GLint loc_depth_flip = -1;
    GLint loc_filter = -1;
    GLint loc_blur = -1;
    GLint loc_focus = -1;

    bool ensure_init(int w, int h) {
        if (w <= 0 || h <= 0) return false;
        if (prog == 0) {
            const char* vs_src = R"(
                #version 330 core
                const vec2 pos[3] = vec2[](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
                const vec2 uvs[3] = vec2[](vec2(0.0, 0.0), vec2(2.0, 0.0), vec2(0.0, 2.0));
                out vec2 vUV;
                void main() {
                    gl_Position = vec4(pos[gl_VertexID], 0.0, 1.0);
                    vUV = uvs[gl_VertexID];
                }
            )";
            const char* fs_src = R"(
                #version 330 core
                in vec2 vUV;
                out vec4 FragColor;
                uniform sampler2D uColorTex;
                uniform sampler2D uDepthTex;
                uniform vec2 uTexelSize;
                uniform int uDepthFlipY;
                uniform int uFilterMode;
                uniform float uBlurStrength;
                uniform float uFocusDist;

                float sampleLinDepth(vec2 uv) {
                    vec2 duv = (uDepthFlipY != 0) ? vec2(uv.x, 1.0 - uv.y) : uv;
                    float d = texture(uDepthTex, clamp(duv, vec2(0.001), vec2(0.999))).r;
                    float zn = 0.1;
                    float zf = 200.0;
                    return (zn * zf) / max(zf - d * (zf - zn), 0.0001);
                }

                vec3 applyFilter(vec3 c, vec2 uv, int mode) {
                    if (mode == 1) { // Vivid
                        float l = dot(c, vec3(0.299, 0.587, 0.114));
                        c = mix(vec3(l), c, 1.38);
                        c = (c - 0.5) * 1.08 + 0.5;
                    } else if (mode == 2) { // Warm / Sunset
                        c = vec3(c.r * 1.12 + 0.03, c.g * 1.02 + 0.01, c.b * 0.86);
                        c = (c - 0.5) * 1.05 + 0.5;
                    } else if (mode == 3) { // Cool / Cinema
                        c = vec3(c.r * 0.90, c.g * 0.99, c.b * 1.14 + 0.02);
                        c = (c - 0.5) * 1.08 + 0.5;
                    } else if (mode == 4) { // Sepia
                        c = vec3(
                            dot(c, vec3(0.393, 0.769, 0.189)),
                            dot(c, vec3(0.349, 0.686, 0.168)),
                            dot(c, vec3(0.272, 0.534, 0.131))
                        );
                    } else if (mode == 5) { // B&W
                        float l = dot(c, vec3(0.299, 0.587, 0.114));
                        l = (l - 0.5) * 1.18 + 0.5;
                        c = vec3(l);
                    } else if (mode == 6) { // Pastel / Anime
                        float l = dot(c, vec3(0.299, 0.587, 0.114));
                        c = mix(vec3(l), c, 0.85);
                        c = mix(c, vec3(1.0, 0.96, 0.98), 0.14);
                        c = pow(max(c, vec3(0.0)), vec3(0.92));
                    } else if (mode == 7) { // Neon / Cyber
                        c = (c - 0.5) * 1.22 + 0.5;
                        c = vec3(c.r * 1.08 + 0.02, c.g * 0.92, c.b * 1.24 + 0.05);
                    } else if (mode == 8) { // Vintage
                        float l = dot(c, vec3(0.299, 0.587, 0.114));
                        c = mix(vec3(l), c, 0.78);
                        c = vec3(c.r * 1.06 + 0.03, c.g * 1.01 + 0.02, c.b * 0.90 + 0.04);
                        float dist = length(uv - vec2(0.5));
                        c *= smoothstep(0.95, 0.35, dist) * 0.32 + 0.68;
                    }
                    return clamp(c, 0.0, 1.0);
                }

                void main() {
                    vec3 col = texture(uColorTex, vUV).rgb;
                    if (uBlurStrength > 0.01) {
                        float focusZ;
                        if (uFocusDist <= 0.01) {
                            float c0 = sampleLinDepth(vec2(0.50, 0.50));
                            float c1 = sampleLinDepth(vec2(0.47, 0.50));
                            float c2 = sampleLinDepth(vec2(0.53, 0.50));
                            float c3 = sampleLinDepth(vec2(0.50, 0.46));
                            float c4 = sampleLinDepth(vec2(0.50, 0.54));
                            focusZ = min(c0, min(min(c1, c2), min(c3, c4)));
                        } else {
                            focusZ = mix(0.6, 28.0, uFocusDist);
                        }
                        float z = sampleLinDepth(vUV);
                        float coc = clamp((z - focusZ * 1.12) / max(focusZ * 1.25, 0.6), 0.0, 1.0) * uBlurStrength;
                        if (coc > 0.02) {
                            float radius = coc * 14.0;
                            vec3 acc = col;
                            float wsum = 1.0;
                            const float golden = 2.39996323;
                            for (int i = 1; i <= 16; ++i) {
                                float r = sqrt(float(i) / 16.0) * radius;
                                float ang = float(i) * golden;
                                vec2 off = vec2(cos(ang), sin(ang)) * r * uTexelSize;
                                vec2 suv = clamp(vUV + off, vec2(0.001), vec2(0.999));
                                float sz = sampleLinDepth(suv);
                                float w = smoothstep(focusZ * 1.02, focusZ * 1.18, sz);
                                acc += texture(uColorTex, suv).rgb * w;
                                wsum += w;
                            }
                            col = acc / wsum;
                        }
                    }
                    if (uFilterMode != 0) {
                        col = applyFilter(col, vUV, uFilterMode);
                    }
                    FragColor = vec4(col, 1.0);
                }
            )";
            auto comp = [](GLenum type, const char* src) -> GLuint {
                GLuint sh = glCreateShader(type);
                glShaderSource(sh, 1, &src, nullptr);
                glCompileShader(sh);
                GLint ok = 0;
                glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
                if (!ok) { glDeleteShader(sh); return 0; }
                return sh;
            };
            GLuint vs = comp(GL_VERTEX_SHADER, vs_src);
            GLuint fs = comp(GL_FRAGMENT_SHADER, fs_src);
            if (!vs || !fs) {
                if (vs) glDeleteShader(vs);
                if (fs) glDeleteShader(fs);
                return false;
            }
            prog = glCreateProgram();
            glAttachShader(prog, vs);
            glAttachShader(prog, fs);
            glLinkProgram(prog);
            glDeleteShader(vs);
            glDeleteShader(fs);
            GLint ok = 0;
            glGetProgramiv(prog, GL_LINK_STATUS, &ok);
            if (!ok) { glDeleteProgram(prog); prog = 0; return false; }
            loc_color      = glGetUniformLocation(prog, "uColorTex");
            loc_depth      = glGetUniformLocation(prog, "uDepthTex");
            loc_texel      = glGetUniformLocation(prog, "uTexelSize");
            loc_depth_flip = glGetUniformLocation(prog, "uDepthFlipY");
            loc_filter     = glGetUniformLocation(prog, "uFilterMode");
            loc_blur       = glGetUniformLocation(prog, "uBlurStrength");
            loc_focus      = glGetUniformLocation(prog, "uFocusDist");
        }
        if (fbo == 0 || tex_w != w || tex_h != h) {
            if (fbo == 0) glGenFramebuffers(1, &fbo);
            if (color_tex == 0) glGenTextures(1, &color_tex);
            if (depth_tex == 0) glGenTextures(1, &depth_tex);

            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, color_tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

            glBindTexture(GL_TEXTURE_2D, depth_tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH24_STENCIL8, w, h, 0, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glBindTexture(GL_TEXTURE_2D, 0);

            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color_tex, 0);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, depth_tex, 0);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            tex_w = w; tex_h = h;
        }
        return true;
    }

    void apply(GLuint quad_vao, int dw, int dh, GLuint depth_src_fbo, int depth_src_w, int depth_src_h,
               bool depth_flip_y, int filter_mode, int blur_level, int focus_level) {
        if (filter_mode == 0 && blur_level == 0) return;
        if (!ensure_init(dw, dh) || quad_vao == 0) return;

        glDisable(GL_SCISSOR_TEST);
        // Copy current presented color buffer from default FB 0 -> photo_post fbo
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
        glBlitFramebuffer(0, 0, dw, dh, 0, 0, dw, dh, GL_COLOR_BUFFER_BIT, GL_NEAREST);

        // Copy depth buffer from main 3D FBO (or default FB) -> photo_post depth_tex
        if (blur_level > 0) {
            glBindFramebuffer(GL_READ_FRAMEBUFFER, depth_src_fbo);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
            glBlitFramebuffer(0, 0, depth_src_w, depth_src_h, 0, 0, dw, dh, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
        }

        // Render full-screen post-process back to default FB 0
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, dw, dh);
        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);
        glDisable(GL_STENCIL_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_BLEND);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

        glUseProgram(prog);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, color_tex);
        glUniform1i(loc_color, 0);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, depth_tex);
        glUniform1i(loc_depth, 1);
        glUniform2f(loc_texel, 1.0f / static_cast<float>(dw), 1.0f / static_cast<float>(dh));
        glUniform1i(loc_depth_flip, depth_flip_y ? 1 : 0);
        glUniform1i(loc_filter, filter_mode);
        glUniform1f(loc_blur, static_cast<float>(blur_level) * 0.25f);
        glUniform1f(loc_focus, (focus_level <= 0) ? 0.0f : (static_cast<float>(focus_level) / 10.0f));

        glBindVertexArray(quad_vao);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindVertexArray(0);
        glActiveTexture(GL_TEXTURE0);
    }
};
static PhotoPostGl g_photo_post;
#endif

static std::atomic<bool> g_photo_mode_enabled{true};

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

#if defined(__SWITCH__)
    m_last_error.clear();
    auto fail_egl = [&](const char* step) -> bool {
        EGLint err = eglGetError();
        char buf[192];
        std::snprintf(buf, sizeof(buf), "%s (eglGetError=0x%04x)", step, static_cast<unsigned>(err));
        m_last_error = buf;
        std::cerr << "[GPURenderer] Erreur " << m_last_error << "\n";
        if (m_egl_display != EGL_NO_DISPLAY) {
            eglMakeCurrent(m_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            if (m_egl_context != EGL_NO_CONTEXT) { eglDestroyContext(m_egl_display, m_egl_context); m_egl_context = EGL_NO_CONTEXT; }
            if (m_egl_surface != EGL_NO_SURFACE) { eglDestroySurface(m_egl_display, m_egl_surface); m_egl_surface = EGL_NO_SURFACE; }
            eglTerminate(m_egl_display);
            m_egl_display = EGL_NO_DISPLAY;
        }
        return false;
    };

    // Initialize Switch HID (Joy-Con / Pro Controller / Touch) & SDL2 Audio only (avoid SDL2 video fighting NWindow/EGL)
    switch_set_boot_stage("[6/6] GPU: HID + SDL_Init(AUDIO)");
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&m_pad);
    hidInitializeTouchScreen();
    if (SDL_Init(SDL_INIT_AUDIO) < 0) {
        std::cerr << "[GPURenderer] Warning SDL_Init(AUDIO): " << SDL_GetError() << "\n";
    }

    switch_set_boot_stage("[6/6] GPU: nwindowGetDefault + SetDimensions");
    m_last_op_mode = appletGetOperationMode();
    bool docked = (m_last_op_mode == AppletOperationMode_Console);
    m_win_width = docked ? 1920u : 1280u;
    m_win_height = docked ? 1080u : 720u;
    width = m_win_width;
    height = m_win_height;
    m_fullscreen = true;

    m_nwin = nwindowGetDefault();
    if (!m_nwin) {
        m_last_error = "nwindowGetDefault() returned NULL";
        std::cerr << "[GPURenderer] Erreur " << m_last_error << "\n";
        return false;
    }
    nwindowSetDimensions(m_nwin, m_win_width, m_win_height);

    switch_set_boot_stage("[6/6] GPU: eglGetDisplay + eglInitialize");
    m_egl_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (m_egl_display == EGL_NO_DISPLAY) {
        return fail_egl("eglGetDisplay(EGL_DEFAULT_DISPLAY) failed");
    }
    if (!eglInitialize(m_egl_display, nullptr, nullptr)) {
        return fail_egl("eglInitialize() failed");
    }
    if (!eglBindAPI(EGL_OPENGL_API)) {
        return fail_egl("eglBindAPI(EGL_OPENGL_API) failed");
    }

    switch_set_boot_stage("[6/6] GPU: eglChooseConfig");
    static const EGLint fb_attribs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
        EGL_RED_SIZE,        8,
        EGL_GREEN_SIZE,      8,
        EGL_BLUE_SIZE,       8,
        EGL_ALPHA_SIZE,      8,
        EGL_DEPTH_SIZE,      24,
        EGL_STENCIL_SIZE,    8,
        EGL_NONE
    };
    EGLConfig egl_cfg = nullptr;
    EGLint num_cfg = 0;
    if (!eglChooseConfig(m_egl_display, fb_attribs, &egl_cfg, 1, &num_cfg) || num_cfg == 0) {
        static const EGLint fb_attribs_fallback[] = {
            EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
            EGL_RED_SIZE,        8,
            EGL_GREEN_SIZE,      8,
            EGL_BLUE_SIZE,       8,
            EGL_ALPHA_SIZE,      8,
            EGL_DEPTH_SIZE,      24,
            EGL_NONE
        };
        if (!eglChooseConfig(m_egl_display, fb_attribs_fallback, &egl_cfg, 1, &num_cfg) || num_cfg == 0) {
            return fail_egl("eglChooseConfig() failed");
        }
    }

    switch_set_boot_stage("[6/6] GPU: eglCreateWindowSurface");
    m_egl_surface = eglCreateWindowSurface(m_egl_display, egl_cfg, m_nwin, nullptr);
    if (m_egl_surface == EGL_NO_SURFACE) {
        return fail_egl("eglCreateWindowSurface() failed");
    }

    switch_set_boot_stage("[6/6] GPU: eglCreateContext");
    static const EGLint ctx_attribs[] = {
        EGL_CONTEXT_OPENGL_PROFILE_MASK_KHR, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT_KHR,
        EGL_CONTEXT_MAJOR_VERSION_KHR, 4,
        EGL_CONTEXT_MINOR_VERSION_KHR, 3,
        EGL_NONE
    };
    m_egl_context = eglCreateContext(m_egl_display, egl_cfg, EGL_NO_CONTEXT, ctx_attribs);
    if (m_egl_context == EGL_NO_CONTEXT) {
        // Fallback to OpenGL 3.3 Core if 4.3 Core unavailable
        static const EGLint ctx_attribs_33[] = {
            EGL_CONTEXT_OPENGL_PROFILE_MASK_KHR, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT_KHR,
            EGL_CONTEXT_MAJOR_VERSION_KHR, 3,
            EGL_CONTEXT_MINOR_VERSION_KHR, 3,
            EGL_NONE
        };
        m_egl_context = eglCreateContext(m_egl_display, egl_cfg, EGL_NO_CONTEXT, ctx_attribs_33);
    }
    if (m_egl_context == EGL_NO_CONTEXT) {
        return fail_egl("eglCreateContext(OpenGL 4.3/3.3 Core) failed");
    }

    switch_set_boot_stage("[6/6] GPU: eglMakeCurrent + gladLoadGLLoader");
    if (!eglMakeCurrent(m_egl_display, m_egl_surface, m_egl_surface, m_egl_context)) {
        return fail_egl("eglMakeCurrent() failed");
    }
    g_gl_owner_thread = std::this_thread::get_id();

    if (!gladLoadGLLoader(reinterpret_cast<GLADloadproc>(eglGetProcAddress))) {
        return fail_egl("gladLoadGLLoader() failed");
    }
    switch_set_boot_stage("[6/6] GPU: first eglSwapBuffers");
    eglSwapInterval(m_egl_display, (m_fps_limit.load() == 60 && m_vsync.load()) ? 1 : 0);
    m_swap_interval_dirty.store(false);
    glClearColor(0.05f, 0.05f, 0.12f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    eglSwapBuffers(m_egl_display, m_egl_surface);
    std::cout << "[Controls] Switch: Bouton [-] (Minus) = Menu Paramètres | Dock/Portable auto 1080p/720p\n";
#else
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
#endif
    glViewport(0, 0, width, height);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

#if defined(__SWITCH__)
    switch_set_boot_stage("[6/6] GPU: init_default_shaders");
#endif
    init_default_shaders();
#if defined(__SWITCH__)
    switch_set_boot_stage("[6/6] GPU: init_aa_shaders");
#endif
    init_aa_shaders();
#if defined(__SWITCH__)
    switch_set_boot_stage("[6/6] GPU: m_overlay.init_gl");
#endif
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
    g_photo_mode_enabled.store(init_cfg.photo_mode_enabled, std::memory_order_release);
#if defined(__SWITCH__)
    if (init_cfg.cpu_boost) {
        set_cpu_boost(true);
    }
#endif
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
        [this](bool en) { set_cpu_boost(en); },
        [](bool en) { g_photo_mode_enabled.store(en, std::memory_order_release); },
    });

    release_gl_current_unlocked();
    m_last_stat_time = std::chrono::steady_clock::now();
    m_initialized = true;
#if defined(__SWITCH__)
    // Launch dedicated Host-Only OpenGL Render Thread pinned to Switch Core 2.
    // All guest ARMv7 lifted threads stay untouched; Core 2 exclusively owns the EGL context
    // and executes GL commands in parallel with next frame's guest CPU simulation!
    g_async_gl.pkts[0].cmds.reserve(1024);
    g_async_gl.pkts[0].draws.reserve(1024);
    g_async_gl.pkts[0].verts_pool.reserve(16384);
    g_async_gl.pkts[0].raw_verts_pool.reserve(512 * 1024);
    g_async_gl.pkts[0].indices_pool.reserve(32768);
    g_async_gl.pkts[0].bones_pool.reserve(16384);
    g_async_gl.pkts[1].cmds.reserve(1024);
    g_async_gl.pkts[1].draws.reserve(1024);
    g_async_gl.pkts[1].verts_pool.reserve(16384);
    g_async_gl.pkts[1].raw_verts_pool.reserve(512 * 1024);
    g_async_gl.pkts[1].indices_pool.reserve(32768);
    g_async_gl.pkts[1].bones_pool.reserve(16384);
    g_async_gl.rec_idx = 0;
    g_async_gl.submit_idx = -1;
    g_async_gl.stop = false;
    g_async_gl.guest_active_fbo_va = 0;
    g_async_gl.guest_viewport = m_viewport;
    g_async_gl.guest_known_fbos.clear();
    g_async_gl.guest_frame_count = 0;

    std::atomic<bool> worker_ready{false};
    g_async_gl.worker = std::thread([this, &worker_ready]() {
        svcSetThreadCoreMask(CUR_THREAD_HANDLE, 2, 1u << 2);
        svcSetThreadPriority(CUR_THREAD_HANDLE, 0x2B);
        g_async_gl.worker_id = std::this_thread::get_id();
        make_gl_current_unlocked();
        g_async_gl.running.store(true, std::memory_order_release);
        worker_ready.store(true, std::memory_order_release);

        auto bind_tex_cached = [this](int unit, GLuint tex_id) {
            if (m_gl_cache.bound_tex[unit] != tex_id) {
                if (m_gl_cache.active_tex != unit) {
                    glActiveTexture(GL_TEXTURE0 + unit);
                    m_gl_cache.active_tex = unit;
                }
                glBindTexture(GL_TEXTURE_2D, tex_id);
                m_gl_cache.bound_tex[unit] = tex_id;
            }
        };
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

        bool s_vao_init = false;
        size_t s_vbo_cap = 0, s_vbo_off = 0, s_ebo_cap = 0, s_ebo_off = 0;
        uint64_t s_last_mesh_evict_frame = 0;
        std::vector<AsyncOutVert> worker_verts;
        worker_verts.reserve(4096);

        for (;;) {
            int pkt_idx = -1;
            {
                std::unique_lock<std::mutex> lk(g_async_gl.mtx);
                g_async_gl.cv_worker.wait(lk, []() {
                    return g_async_gl.submit_idx >= 0 || g_async_gl.photo_ready || g_async_gl.stop;
                });
                if (g_async_gl.stop && g_async_gl.submit_idx < 0 && !g_async_gl.photo_ready) break;
                if (g_async_gl.photo_ready && g_photo_mode.active.load(std::memory_order_acquire)) {
                    pkt_idx = 2;
                    g_async_gl.photo_busy = true;
                } else if (g_async_gl.photo_ready && !g_photo_mode.active.load(std::memory_order_acquire)) {
                    g_async_gl.photo_ready = false;
                    lk.unlock();
                    g_async_gl.cv_done.notify_one();
                    continue;
                } else {
                    pkt_idx = g_async_gl.submit_idx;
                }
            }

            const bool is_photo_frame = (pkt_idx == 2);
            const AsyncFramePacket& pkt = is_photo_frame ? g_async_gl.photo_pkt : g_async_gl.pkts[pkt_idx];
            bool photo_hide_hud = false;
            bool photo_cur_depth_only = false;
            float photo_C_gl[16]      = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
            float photo_C_d3d[16]     = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
            float photo_C_sky_gl[16]  = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
            float photo_C_sky_d3d[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
            if (is_photo_frame) {
                float pyaw, ppitch, proll, pcamx, pcamy, pcamz, pfov;
                {
                    std::lock_guard<std::mutex> plk(g_photo_mode.mtx);
                    pyaw = g_photo_mode.yaw;
                    ppitch = g_photo_mode.pitch;
                    proll = g_photo_mode.roll;
                    pcamx = g_photo_mode.pan_x;
                    pcamy = g_photo_mode.pan_y;
                    pcamz = g_photo_mode.dolly;
                    pfov = g_photo_mode.fov_scale;
                    photo_hide_hud = g_photo_mode.hide_hud;
                }
                float world_up[3];
                extract_photo_world_up(pkt, m_stage_shader_program, world_up);
                build_photo_clip_matrix(photo_C_gl,      pyaw, ppitch, proll, pcamx, pcamy, pcamz, pfov, false, world_up);
                build_photo_clip_matrix(photo_C_d3d,     pyaw, ppitch, proll, pcamx, pcamy, pcamz, pfov, true,  world_up);
                build_photo_clip_matrix(photo_C_sky_gl,  pyaw, ppitch, proll, 0.0f,  0.0f,  0.0f,  pfov, false, world_up);
                build_photo_clip_matrix(photo_C_sky_d3d, pyaw, ppitch, proll, 0.0f,  0.0f,  0.0f,  pfov, true,  world_up);
                m_def_ucache.valid = false;   m_def_ucache.has_wvp = false;
                m_stage_ucache.valid = false; m_stage_ucache.has_wvp = false;
                m_cel_ucache.valid = false;   m_cel_ucache.has_wvp = false;
            }

            for (const AsyncCmd& cmd : pkt.cmds) {
                switch (cmd.type) {
                    case AsyncCmdType::SetViewport:
                        this->set_viewport(cmd.f0, cmd.f1, cmd.f2, cmd.f3, cmd.f4, cmd.f5);
                        break;
                    case AsyncCmdType::BeginScene:
                        photo_cur_depth_only = cmd.b0;
                        this->begin_scene(cmd.u0, cmd.u1, cmd.u2, cmd.b0);
                        break;
                    case AsyncCmdType::EndScene:
                        this->end_scene();
                        break;
                    case AsyncCmdType::SwapBuffers:
                        this->swap_buffers();
                        if (!g_async_gl.deferred_del_prev.empty()) {
                            for (const auto& dm : g_async_gl.deferred_del_prev) {
                                if (dm.vao) {
                                    if (m_gl_cache.vao == dm.vao) m_gl_cache.vao = 0;
                                    glDeleteVertexArrays(1, &dm.vao);
                                }
                                if (dm.vbo) glDeleteBuffers(1, &dm.vbo);
                                if (dm.ebo) glDeleteBuffers(1, &dm.ebo);
                            }
                            g_async_gl.deferred_del_prev.clear();
                        }
                        if (!g_async_gl.deferred_del_cur.empty()) {
                            g_async_gl.deferred_del_prev.swap(g_async_gl.deferred_del_cur);
                        }
                        break;
                    case AsyncCmdType::Draw: {
                        auto t_drw0 = std::chrono::steady_clock::now();
                        const AsyncDrawData& d = pkt.draws[cmd.u0];
                        const bool is_2d_hud = (!d.is_fbo_blit) && (d.is_screen_space || d.is_ortho_ui || !d.use_wvp);
                        if (is_photo_frame && photo_hide_hud && is_2d_hud) {
                            break;
                        }
                        float eff_wvp_buf[16];
                        const float* eff_wvp = d.wvp_mat;
                        if (is_photo_frame && !is_2d_hud && !d.is_fbo_blit && !photo_cur_depth_only) {
                            const bool use_d3d = (d.remap_depth_3d != 0);
                            const float* pmat = d.is_3d_draw
                                ? (use_d3d ? photo_C_d3d : photo_C_gl)
                                : (use_d3d ? photo_C_sky_d3d : photo_C_sky_gl);
                            photo_mat4_mul(pmat, d.wvp_mat, eff_wvp_buf);
                            eff_wvp = eff_wvp_buf;
                        }

                        if (d.is_fbo_blit && m_active_fbo_va != 0 && m_fbos.count(m_active_fbo_va)) {
                            auto t_bl0 = std::chrono::steady_clock::now();
                            int dw = 960, dh = 544;
                            get_drawable_size_unlocked(dw, dh);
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
                            m_gl_cache.invalidate();
                            g_perf_blit_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t_bl0).count());
                        }

                        if (m_gl_cache.prog != d.active_prog) {
                            glUseProgram(d.active_prog);
                            m_gl_cache.prog = d.active_prog;
                        }

                        GLuint mask_gl = (!d.is_fbo_blit && d.mask_tex_va != 0)
                                             ? ensure_texture_uploaded(d.mask_tex_va, d.mem_base)
                                             : 0;
                        GLint loc_has_tex = -1;
                        GLint* cached_has_tex_ptr = nullptr;
                        if (d.active_prog == m_default_shader_program) {
                            auto& uc = m_def_ucache;
                            if (d.use_wvp && (!uc.has_wvp || std::memcmp(uc.uWVP, eff_wvp, 64) != 0)) {
                                glUniformMatrix4fv(m_def_loc.uWVP, 1, GL_FALSE, eff_wvp);
                                std::memcpy(uc.uWVP, eff_wvp, 64);
                                uc.has_wvp = true;
                            }
                            GLint v_ss = d.is_screen_space ? 1 : 0;
                            if (!uc.valid || uc.uScreenSpace != v_ss) { glUniform1i(m_def_loc.uScreenSpace, v_ss); uc.uScreenSpace = v_ss; }
                            if (!uc.valid || uc.uUseWVP != d.use_wvp) { glUniform1i(m_def_loc.uUseWVP, d.use_wvp); uc.uUseWVP = d.use_wvp; }
                            GLint v_rd = (!d.is_screen_space && d.use_wvp && !d.is_ortho_ui) ? d.remap_depth_3d : 0;
                            if (!uc.valid || uc.uRemapDepth != v_rd) { glUniform1i(m_def_loc.uRemapDepth, v_rd); uc.uRemapDepth = v_rd; }
                            if (!uc.valid || uc.uFlipY != d.flip_y) { glUniform1i(m_def_loc.uFlipY, d.flip_y); uc.uFlipY = d.flip_y; }
                            if (!uc.valid || std::memcmp(uc.uMatColor, d.mat_col, 16) != 0) {
                                glUniform4fv(m_def_loc.uMatColor, 1, d.mat_col);
                                std::memcpy(uc.uMatColor, d.mat_col, 16);
                            }
                            if (!uc.valid || std::memcmp(uc.uUvXform, d.uv_xform, 16) != 0) {
                                glUniform4fv(m_def_loc.uUvXform, 1, d.uv_xform);
                                std::memcpy(uc.uUvXform, d.uv_xform, 16);
                            }
                            if (!uc.valid || uc.uPremulAlpha != d.premul_alpha) { glUniform1i(m_def_loc.uPremulAlpha, d.premul_alpha); uc.uPremulAlpha = d.premul_alpha; }
                            float v_ar = (!d.is_fbo_blit && d.has_alpha_param) ? d.alpha_ref : 0.0f;
                            if (!uc.valid || uc.uAlphaRef != v_ar) { glUniform1f(m_def_loc.uAlphaRef, v_ar); uc.uAlphaRef = v_ar; }
                            GLint v_hm = (mask_gl != 0) ? 1 : 0;
                            if (mask_gl != 0) bind_tex_cached(2, mask_gl);
                            if (!uc.valid || uc.uHasMaskTexture != v_hm) { glUniform1i(m_def_loc.uHasMaskTexture, v_hm); uc.uHasMaskTexture = v_hm; }
                            loc_has_tex = m_def_loc.uHasTexture;
                            cached_has_tex_ptr = &uc.uHasTexture;
                        } else if (d.active_prog == m_stage_shader_program) {
                            auto& uc = m_stage_ucache;
                            if (d.use_wvp && (!uc.has_wvp || std::memcmp(uc.uWVP, eff_wvp, 64) != 0)) {
                                glUniformMatrix4fv(m_stage_loc.uWVP, 1, GL_FALSE, eff_wvp);
                                std::memcpy(uc.uWVP, eff_wvp, 64);
                                uc.has_wvp = true;
                            }
                            if (!uc.valid || std::memcmp(uc.uModel, d.world_mat, 64) != 0) {
                                glUniformMatrix4fv(m_stage_loc.uModel, 1, GL_FALSE, d.world_mat);
                                std::memcpy(uc.uModel, d.world_mat, 64);
                            }
                            if (!uc.valid || std::memcmp(uc.uShadowMat, d.shadow_mat, 64) != 0) {
                                glUniformMatrix4fv(m_stage_loc.uShadowMat, 1, GL_FALSE, d.shadow_mat);
                                std::memcpy(uc.uShadowMat, d.shadow_mat, 64);
                            }
                            GLuint shadow_gl = (d.shadow_tex_va != 0) ? ensure_texture_uploaded(d.shadow_tex_va, d.mem_base) : 0;
                            GLint v_ush = (d.has_shadow_mat && shadow_gl != 0) ? 1 : 0;
                            if (v_ush) bind_tex_cached(1, shadow_gl);
                            if (!uc.valid || uc.uUseShadow != v_ush) { glUniform1i(m_stage_loc.uUseShadow, v_ush); uc.uUseShadow = v_ush; }
                            if (!uc.valid || std::memcmp(uc.uShadowColor, d.shadow_col, 16) != 0) {
                                glUniform4fv(m_stage_loc.uShadowColor, 1, d.shadow_col);
                                std::memcpy(uc.uShadowColor, d.shadow_col, 16);
                            }
                            GLint v_uf = (d.has_fog_param && d.has_fog_col) ? 1 : 0;
                            if (!uc.valid || uc.uUseFog != v_uf) { glUniform1i(m_stage_loc.uUseFog, v_uf); uc.uUseFog = v_uf; }
                            if (!uc.valid || std::memcmp(uc.uFogColor, d.fog_col, 16) != 0) {
                                glUniform4fv(m_stage_loc.uFogColor, 1, d.fog_col);
                                std::memcpy(uc.uFogColor, d.fog_col, 16);
                            }
                            if (!uc.valid || std::memcmp(uc.uFogParam, d.fog_param, 16) != 0) {
                                glUniform4fv(m_stage_loc.uFogParam, 1, d.fog_param);
                                std::memcpy(uc.uFogParam, d.fog_param, 16);
                            }
                            if (!uc.valid || std::memcmp(uc.uEyePos, d.eye_pos, 12) != 0) {
                                glUniform3fv(m_stage_loc.uEyePos, 1, d.eye_pos);
                                std::memcpy(uc.uEyePos, d.eye_pos, 12);
                            }
                            GLint v_at = d.depth_write ? 1 : 0;
                            if (!uc.valid || uc.uAlphaTest != v_at) { glUniform1i(m_stage_loc.uAlphaTest, v_at); uc.uAlphaTest = v_at; }
                            if (!uc.valid || uc.uRemapDepth != d.remap_depth_3d) { glUniform1i(m_stage_loc.uRemapDepth, d.remap_depth_3d); uc.uRemapDepth = d.remap_depth_3d; }
                            if (!uc.valid || uc.uFlipY != d.flip_y) { glUniform1i(m_stage_loc.uFlipY, d.flip_y); uc.uFlipY = d.flip_y; }
                            if (!uc.valid || std::memcmp(uc.uMatColor, d.mat_col, 16) != 0) {
                                glUniform4fv(m_stage_loc.uMatColor, 1, d.mat_col);
                                std::memcpy(uc.uMatColor, d.mat_col, 16);
                            }
                            if (!uc.valid || std::memcmp(uc.uUvXform, d.uv_xform, 16) != 0) {
                                glUniform4fv(m_stage_loc.uUvXform, 1, d.uv_xform);
                                std::memcpy(uc.uUvXform, d.uv_xform, 16);
                            }
                            loc_has_tex = m_stage_loc.uHasTexture;
                            cached_has_tex_ptr = &uc.uHasTexture;
                        } else if (d.active_prog == m_cel_shader_program) {
                            auto& uc = m_cel_ucache;
                            if (d.use_wvp && (!uc.has_wvp || std::memcmp(uc.uWVP, eff_wvp, 64) != 0)) {
                                glUniformMatrix4fv(m_cel_loc.uWVP, 1, GL_FALSE, eff_wvp);
                                std::memcpy(uc.uWVP, eff_wvp, 64);
                                uc.has_wvp = true;
                            }
                            if (!uc.valid || std::memcmp(uc.uModel, d.world_mat, 64) != 0) {
                                glUniformMatrix4fv(m_cel_loc.uModel, 1, GL_FALSE, d.world_mat);
                                std::memcpy(uc.uModel, d.world_mat, 64);
                            }
                            if (!uc.valid || uc.uUseSkin != d.use_skin) { glUniform1i(m_cel_loc.uUseSkin, d.use_skin); uc.uUseSkin = d.use_skin; }
                            GLint v_rd = (!d.is_ortho_ui) ? d.remap_depth_3d : 0;
                            if (!uc.valid || uc.uRemapDepth != v_rd) { glUniform1i(m_cel_loc.uRemapDepth, v_rd); uc.uRemapDepth = v_rd; }
                            float v_ow = d.is_outline_pass ? d.outline_width : 0.0f;
                            if (!uc.valid || uc.uOutlineWidth != v_ow) { glUniform1f(m_cel_loc.uOutlineWidth, v_ow); uc.uOutlineWidth = v_ow; }
                            if (d.use_skin && d.bones_dirty && d.uploaded_bones > 0) {
                                glUniformMatrix4fv(m_cel_loc.uBones, static_cast<GLsizei>(d.uploaded_bones), GL_FALSE,
                                                   pkt.bones_pool.data() + d.bones_offset);
                            }
                            GLint v_ul = (!d.is_ortho_ui && d.has_normal) ? 1 : 0;
                            if (!uc.valid || uc.uUseLighting != v_ul) { glUniform1i(m_cel_loc.uUseLighting, v_ul); uc.uUseLighting = v_ul; }
                            GLint v_ivc = (!d.is_ortho_ui && d.use_skin) ? 1 : 0;
                            if (!uc.valid || uc.uIgnoreVertColor != v_ivc) { glUniform1i(m_cel_loc.uIgnoreVertColor, v_ivc); uc.uIgnoreVertColor = v_ivc; }
                            GLint v_io = (!d.is_ortho_ui && d.is_outline_pass) ? 1 : 0;
                            if (!uc.valid || uc.uIsOutline != v_io) { glUniform1i(m_cel_loc.uIsOutline, v_io); uc.uIsOutline = v_io; }
                            if (!uc.valid || std::memcmp(uc.uColorAdd, d.color_add, 12) != 0) {
                                glUniform3fv(m_cel_loc.uColorAdd, 1, d.color_add);
                                std::memcpy(uc.uColorAdd, d.color_add, 12);
                            }
                            if (!uc.valid || std::memcmp(uc.uEyePos, d.eye_pos, 12) != 0) {
                                glUniform3fv(m_cel_loc.uEyePos, 1, d.eye_pos);
                                std::memcpy(uc.uEyePos, d.eye_pos, 12);
                            }
                            GLint v_at = (!d.is_ortho_ui && d.depth_write) ? 1 : 0;
                            if (!uc.valid || uc.uAlphaTest != v_at) { glUniform1i(m_cel_loc.uAlphaTest, v_at); uc.uAlphaTest = v_at; }
                            if (!uc.valid || uc.uFlipY != d.flip_y) { glUniform1i(m_cel_loc.uFlipY, d.flip_y); uc.uFlipY = d.flip_y; }
                            if (!uc.valid || std::memcmp(uc.uMatColor, d.mat_col, 16) != 0) {
                                glUniform4fv(m_cel_loc.uMatColor, 1, d.mat_col);
                                std::memcpy(uc.uMatColor, d.mat_col, 16);
                            }
                            if (!uc.valid || std::memcmp(uc.uUvXform, d.uv_xform, 16) != 0) {
                                glUniform4fv(m_cel_loc.uUvXform, 1, d.uv_xform);
                                std::memcpy(uc.uUvXform, d.uv_xform, 16);
                            }
                            if (!uc.valid || uc.uPremulAlpha != d.premul_alpha) { glUniform1i(m_cel_loc.uPremulAlpha, d.premul_alpha); uc.uPremulAlpha = d.premul_alpha; }
                            GLint v_hm = (mask_gl != 0) ? 1 : 0;
                            if (mask_gl != 0) bind_tex_cached(2, mask_gl);
                            if (!uc.valid || uc.uHasMaskTexture != v_hm) { glUniform1i(m_cel_loc.uHasMaskTexture, v_hm); uc.uHasMaskTexture = v_hm; }
                            GLuint break_gl = (d.use_break_dissolve && d.break_tex_va != 0)
                                                  ? ensure_texture_uploaded(d.break_tex_va, d.mem_base) : 0;
                            GLuint height_gl = (d.use_break_dissolve && d.height_tex_va != 0)
                                                   ? ensure_texture_uploaded(d.height_tex_va, d.mem_base) : 0;
                            GLint v_ub = (d.use_break_dissolve && break_gl != 0 && height_gl != 0) ? 1 : 0;
                            if (v_ub) {
                                bind_tex_cached(3, break_gl);
                                bind_tex_cached(4, height_gl);
                                if (!uc.valid || uc.uBreakWave != d.break_wave) { glUniform1f(m_cel_loc.uBreakWave, d.break_wave); uc.uBreakWave = d.break_wave; }
                                if (!uc.valid || std::memcmp(uc.uBreakEdgeColor, d.break_edge_col, 12) != 0) {
                                    glUniform3fv(m_cel_loc.uBreakEdgeColor, 1, d.break_edge_col);
                                    std::memcpy(uc.uBreakEdgeColor, d.break_edge_col, 12);
                                }
                            }
                            if (!uc.valid || uc.uUseBreak != v_ub) { glUniform1i(m_cel_loc.uUseBreak, v_ub); uc.uUseBreak = v_ub; }
                            loc_has_tex = m_cel_loc.uHasTexture;
                            cached_has_tex_ptr = &uc.uHasTexture;
                        }

                        GLuint gl_tex = (d.has_uv && d.primary_tex_va != 0)
                                            ? ensure_texture_uploaded(d.primary_tex_va, d.mem_base) : 0;
                        GLint v_ht = (gl_tex != 0) ? 1 : 0;
                        if (gl_tex != 0) bind_tex_cached(0, gl_tex);
                        if (cached_has_tex_ptr) {
                            bool uc_valid = (d.active_prog == m_default_shader_program) ? m_def_ucache.valid
                                          : (d.active_prog == m_stage_shader_program)   ? m_stage_ucache.valid
                                                                                        : m_cel_ucache.valid;
                            if (!uc_valid || *cached_has_tex_ptr != v_ht) {
                                glUniform1i(loc_has_tex, v_ht);
                                *cached_has_tex_ptr = v_ht;
                            }
                            if (d.active_prog == m_default_shader_program) m_def_ucache.valid = true;
                            else if (d.active_prog == m_stage_shader_program) m_stage_ucache.valid = true;
                            else if (d.active_prog == m_cel_shader_program) m_cel_ucache.valid = true;
                        } else {
                            glUniform1i(loc_has_tex, v_ht);
                        }

                        GLint base_vertex = 0;
                        size_t draw_ebo_off = 0;
                        const AsyncOutVert* vptr = nullptr;
                        float uv2_ymin_local = d.uv2_ymin;
                        float uv2_ymax_local = d.uv2_ymax;
                        auto unpack_raw_into = [&](AsyncOutVert* dst, bool track_uv2_bounds) {
                            auto t_u0 = std::chrono::steady_clock::now();
                            const uint8_t* raw_base = pkt.raw_verts_pool.data();
                            const uint8_t plan_cnt = d.raw_plan_count;
                            for (uint32_t li = 0; li < d.vert_count; ++li) {
                                // Assemble in L1-cached stack struct so we NEVER read back from write-combined
                                // persistent-mapped GPU memory (m_persist_vbo_ptr) and issue a single sequential write!
                                AsyncOutVert ov;
                                ov.pos[0] = 0; ov.pos[1] = 0; ov.pos[2] = 0; ov.pos[3] = 1;
                                ov.uv[0] = 0; ov.uv[1] = 0;
                                ov.uv2[0] = 0; ov.uv2[1] = 0;
                                ov.col[0] = 1; ov.col[1] = 1; ov.col[2] = 1; ov.col[3] = 1;
                                ov.norm[0] = 0; ov.norm[1] = 1; ov.norm[2] = 0;
                                ov.bweight[0] = 1; ov.bweight[1] = 0; ov.bweight[2] = 0; ov.bweight[3] = 0;
                                ov.bindices[0] = 0; ov.bindices[1] = 0; ov.bindices[2] = 0; ov.bindices[3] = 0;
                                for (uint8_t pi = 0; pi < plan_cnt; ++pi) {
                                    const auto& ap = d.raw_plans[pi];
                                    const uint8_t* src = raw_base + ap.pool_off + static_cast<size_t>(li) * ap.stride;
                                    if (ap.format == 9) {
                                        const uint8_t n = (ap.comp_count < 4) ? ap.comp_count : 4;
                                        switch (ap.kind) {
                                            case 1: std::memcpy(ov.pos, src, static_cast<size_t>(n) * 4u); break;
                                            case 2: std::memcpy(ov.uv, src, static_cast<size_t>(n < 2 ? n : 2) * 4u); break;
                                            case 3: std::memcpy(ov.col, src, static_cast<size_t>(n) * 4u); break;
                                            case 4: std::memcpy(ov.norm, src, static_cast<size_t>(n < 3 ? n : 3) * 4u); break;
                                            case 5: std::memcpy(ov.bweight, src, static_cast<size_t>(n) * 4u); break;
                                            case 6: std::memcpy(ov.bindices, src, static_cast<size_t>(n) * 4u); break;
                                            case 7: std::memcpy(ov.uv2, src, static_cast<size_t>(n < 2 ? n : 2) * 4u); break;
                                        }
                                    } else {
                                        float val[4];
                                        read_attr_vec4(src, ap.format, ap.comp_count, val);
                                        switch (ap.kind) {
                                            case 1: std::memcpy(ov.pos, val, 16); break;
                                            case 2: ov.uv[0] = val[0]; ov.uv[1] = val[1]; break;
                                            case 3: std::memcpy(ov.col, val, 16); break;
                                            case 4: ov.norm[0] = val[0]; ov.norm[1] = val[1]; ov.norm[2] = val[2]; break;
                                            case 5: std::memcpy(ov.bweight, val, 16); break;
                                            case 6: std::memcpy(ov.bindices, val, 16); break;
                                            case 7: ov.uv2[0] = val[0]; ov.uv2[1] = val[1]; break;
                                        }
                                    }
                                }
                                if (!d.raw_has_uv2) {
                                    ov.uv2[0] = ov.uv[0];
                                    ov.uv2[1] = ov.uv[1];
                                }
                                if (track_uv2_bounds) {
                                    if (li == 0) {
                                        uv2_ymin_local = ov.uv2[1];
                                        uv2_ymax_local = ov.uv2[1];
                                    } else {
                                        if (ov.uv2[1] < uv2_ymin_local) uv2_ymin_local = ov.uv2[1];
                                        if (ov.uv2[1] > uv2_ymax_local) uv2_ymax_local = ov.uv2[1];
                                    }
                                }
                                std::memcpy(dst + li, &ov, sizeof(AsyncOutVert));
                            }
                            g_perf_unpack_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t_u0).count());
                        };
                        const bool direct_persist_unpack = (d.cached_vao == 0 && d.raw_unpack && !d.cache_new_mesh &&
                                                            !d.is_fbo_blit && m_persist_ok &&
                                                            static_cast<size_t>(d.vert_count) * sizeof(AsyncOutVert) <= m_persist_vbo_half &&
                                                            static_cast<size_t>(d.index_count) * sizeof(uint32_t) <= m_persist_ebo_half);
                        if (d.cached_vao == 0 && !direct_persist_unpack) {
                            if (d.raw_unpack) {
                                worker_verts.resize(d.vert_count);
                                unpack_raw_into(worker_verts.data(), d.cache_new_mesh);
                                if (d.is_fbo_blit) {
                                    float max_v = 0.0f;
                                    for (const auto& ov : worker_verts) {
                                        if (ov.uv[1] > max_v) max_v = ov.uv[1];
                                    }
                                    if (max_v > 0.01f && max_v <= 0.55f) {
                                        for (auto& ov : worker_verts) ov.uv[1] *= 2.0f;
                                    }
                                }
                                vptr = worker_verts.data();
                            } else {
                                vptr = pkt.verts_pool.data() + d.vert_offset;
                            }
                        }
                        if (d.cached_vao != 0) {
                            g_perf_cached_draws++;
                            if (m_gl_cache.vao != d.cached_vao) {
                                glBindVertexArray(d.cached_vao);
                                m_gl_cache.vao = d.cached_vao;
                            }
                        } else if (d.cache_new_mesh) {
                            auto t_nm0 = std::chrono::steady_clock::now();
                            const uint32_t* iptr = pkt.indices_pool.data() + d.idx_offset;
                            StaticMeshEntry entry;
                            entry.sig_hash = d.mesh_sig;
                            entry.last_used_frame = m_frame_count;
                            entry.has_uv = d.has_uv;
                            entry.has_normal = d.has_normal;
                            entry.has_skin = d.has_skin;
                            entry.uv2_y_min = uv2_ymin_local;
                            entry.uv2_y_max = uv2_ymax_local;
                            glGenVertexArrays(1, &entry.vao);
                            glGenBuffers(1, &entry.vbo);
                            glGenBuffers(1, &entry.ebo);
                            glBindVertexArray(entry.vao);
                            m_gl_cache.vao = entry.vao;
                            glBindBuffer(GL_ARRAY_BUFFER, entry.vbo);
                            glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(d.vert_count * sizeof(AsyncOutVert)), vptr, GL_STATIC_DRAW);
                            glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(AsyncOutVert), (void*)offsetof(AsyncOutVert, pos));
                            glEnableVertexAttribArray(0);
                            glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(AsyncOutVert), (void*)offsetof(AsyncOutVert, uv));
                            glEnableVertexAttribArray(1);
                            glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(AsyncOutVert), (void*)offsetof(AsyncOutVert, col));
                            glEnableVertexAttribArray(2);
                            glVertexAttribPointer(3, 3, GL_FLOAT, GL_FALSE, sizeof(AsyncOutVert), (void*)offsetof(AsyncOutVert, norm));
                            glEnableVertexAttribArray(3);
                            glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, sizeof(AsyncOutVert), (void*)offsetof(AsyncOutVert, bweight));
                            glEnableVertexAttribArray(4);
                            glVertexAttribPointer(5, 4, GL_FLOAT, GL_FALSE, sizeof(AsyncOutVert), (void*)offsetof(AsyncOutVert, bindices));
                            glEnableVertexAttribArray(5);
                            glVertexAttribPointer(6, 2, GL_FLOAT, GL_FALSE, sizeof(AsyncOutVert), (void*)offsetof(AsyncOutVert, uv2));
                            glEnableVertexAttribArray(6);
                            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, entry.ebo);
                            glBufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(d.index_count * sizeof(uint32_t)), iptr, GL_STATIC_DRAW);

                            std::lock_guard<std::mutex> mlk(g_async_gl.mesh_cache_mtx);
                            if (m_mesh_cache.size() >= 2048 && m_frame_count >= s_last_mesh_evict_frame + 60) {
                                s_last_mesh_evict_frame = m_frame_count;
                                for (auto it = m_mesh_cache.begin(); it != m_mesh_cache.end(); ) {
                                    if (m_frame_count > it->second.last_used_frame + 300) {
                                        if (m_gl_cache.vao == it->second.vao) m_gl_cache.vao = 0;
                                        g_async_gl.deferred_del_cur.push_back({it->second.vao, it->second.vbo, it->second.ebo});
                                        it = m_mesh_cache.erase(it);
                                    } else {
                                        ++it;
                                    }
                                }
                            }
                            auto old_it = m_mesh_cache.find(d.mesh_key);
                            if (old_it != m_mesh_cache.end()) {
                                if (m_gl_cache.vao == old_it->second.vao) m_gl_cache.vao = 0;
                                g_async_gl.deferred_del_cur.push_back({old_it->second.vao, old_it->second.vbo, old_it->second.ebo});
                                m_mesh_cache.erase(old_it);
                            }
                            m_mesh_cache.emplace(d.mesh_key, entry);
                            g_perf_newm_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t_nm0).count());
                        } else {
                            const uint32_t* iptr = pkt.indices_pool.data() + d.idx_offset;
                            if (m_gl_cache.vao != m_default_vao) {
                                glBindVertexArray(m_default_vao);
                                m_gl_cache.vao = m_default_vao;
                            }
                            if (!s_vao_init) {
                                glBindBuffer(GL_ARRAY_BUFFER, m_default_vbo);
                                glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(AsyncOutVert), (void*)offsetof(AsyncOutVert, pos));
                                glEnableVertexAttribArray(0);
                                glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(AsyncOutVert), (void*)offsetof(AsyncOutVert, uv));
                                glEnableVertexAttribArray(1);
                                glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(AsyncOutVert), (void*)offsetof(AsyncOutVert, col));
                                glEnableVertexAttribArray(2);
                                glVertexAttribPointer(3, 3, GL_FLOAT, GL_FALSE, sizeof(AsyncOutVert), (void*)offsetof(AsyncOutVert, norm));
                                glEnableVertexAttribArray(3);
                                glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, sizeof(AsyncOutVert), (void*)offsetof(AsyncOutVert, bweight));
                                glEnableVertexAttribArray(4);
                                glVertexAttribPointer(5, 4, GL_FLOAT, GL_FALSE, sizeof(AsyncOutVert), (void*)offsetof(AsyncOutVert, bindices));
                                glEnableVertexAttribArray(5);
                                glVertexAttribPointer(6, 2, GL_FLOAT, GL_FALSE, sizeof(AsyncOutVert), (void*)offsetof(AsyncOutVert, uv2));
                                glEnableVertexAttribArray(6);
                                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m_default_ebo);
                                s_vao_init = true;
                            }
                            const size_t vbo_bytes = static_cast<size_t>(d.vert_count) * sizeof(AsyncOutVert);
                            const size_t vbo_stride = sizeof(AsyncOutVert);
                            const size_t ebo_bytes = static_cast<size_t>(d.index_count) * sizeof(uint32_t);
                            g_perf_dyn_verts += d.vert_count;
                            if (m_persist_ok && vbo_bytes <= m_persist_vbo_half && ebo_bytes <= m_persist_ebo_half) {
                                if (m_persist_vbo_off + vbo_bytes > m_persist_vbo_half) {
                                    auto t_s0 = std::chrono::steady_clock::now();
                                    if (m_persist_vbo_fence[m_persist_vbo_cur_half]) glDeleteSync(m_persist_vbo_fence[m_persist_vbo_cur_half]);
                                    m_persist_vbo_fence[m_persist_vbo_cur_half] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
                                    m_persist_vbo_cur_half ^= 1;
                                    if (m_persist_vbo_fence[m_persist_vbo_cur_half]) {
                                        glClientWaitSync(m_persist_vbo_fence[m_persist_vbo_cur_half], GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ULL);
                                        glDeleteSync(m_persist_vbo_fence[m_persist_vbo_cur_half]);
                                        m_persist_vbo_fence[m_persist_vbo_cur_half] = nullptr;
                                    }
                                    m_persist_vbo_off = 0;
                                    g_perf_sync_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t_s0).count());
                                }
                                size_t abs_vbo_off = static_cast<size_t>(m_persist_vbo_cur_half) * m_persist_vbo_half + m_persist_vbo_off;
                                base_vertex = static_cast<GLint>(abs_vbo_off / vbo_stride);
                                if (direct_persist_unpack) {
                                    unpack_raw_into(reinterpret_cast<AsyncOutVert*>(m_persist_vbo_ptr + abs_vbo_off), false);
                                } else {
                                    std::memcpy(m_persist_vbo_ptr + abs_vbo_off, vptr, vbo_bytes);
                                }
                                m_persist_vbo_off += vbo_bytes;

                                if (m_persist_ebo_off + ebo_bytes > m_persist_ebo_half) {
                                    auto t_s0 = std::chrono::steady_clock::now();
                                    if (m_persist_ebo_fence[m_persist_ebo_cur_half]) glDeleteSync(m_persist_ebo_fence[m_persist_ebo_cur_half]);
                                    m_persist_ebo_fence[m_persist_ebo_cur_half] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
                                    m_persist_ebo_cur_half ^= 1;
                                    if (m_persist_ebo_fence[m_persist_ebo_cur_half]) {
                                        glClientWaitSync(m_persist_ebo_fence[m_persist_ebo_cur_half], GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ULL);
                                        glDeleteSync(m_persist_ebo_fence[m_persist_ebo_cur_half]);
                                        m_persist_ebo_fence[m_persist_ebo_cur_half] = nullptr;
                                    }
                                    m_persist_ebo_off = 0;
                                    g_perf_sync_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t_s0).count());
                                }
                                size_t abs_ebo_off = static_cast<size_t>(m_persist_ebo_cur_half) * m_persist_ebo_half + m_persist_ebo_off;
                                draw_ebo_off = abs_ebo_off;
                                std::memcpy(m_persist_ebo_ptr + abs_ebo_off, iptr, ebo_bytes);
                                m_persist_ebo_off += ebo_bytes;
                            } else {
                                glBindBuffer(GL_ARRAY_BUFFER, m_default_vbo);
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
                                glBufferSubData(GL_ARRAY_BUFFER, static_cast<GLintptr>(s_vbo_off), static_cast<GLsizeiptr>(vbo_bytes), vptr);
                                s_vbo_off += vbo_bytes;

                                if (s_ebo_cap == 0 || ebo_bytes > s_ebo_cap) {
                                    s_ebo_cap = std::max<size_t>(ebo_bytes * 4, 4u * 1024u * 1024u);
                                    glBufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(s_ebo_cap), nullptr, GL_STREAM_DRAW);
                                    s_ebo_off = 0;
                                } else if (s_ebo_off + ebo_bytes > s_ebo_cap) {
                                    glBufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(s_ebo_cap), nullptr, GL_STREAM_DRAW);
                                    s_ebo_off = 0;
                                }
                                draw_ebo_off = s_ebo_off;
                                glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLintptr>(s_ebo_off), static_cast<GLsizeiptr>(ebo_bytes), iptr);
                                s_ebo_off += ebo_bytes;
                            }
                        }

                        if (d.is_fbo_blit) {
                            glDisable(GL_DEPTH_TEST);
                            glDepthMask(GL_FALSE);
                            glDisable(GL_STENCIL_TEST);
                            glDisable(GL_CULL_FACE);
                            glDisable(GL_POLYGON_OFFSET_FILL);
                            glDisable(GL_BLEND);
                            glDisable(GL_SCISSOR_TEST);
                            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                            m_gl_cache.valid = false;
                        } else {
                            auto& gc = m_gl_cache;
                            const bool cv = gc.valid;
                            bool want_stencil = (d.stencil_func != 0x0E000000u || d.stencil_wmask != 0);
                            if (!cv || gc.stencil_test != want_stencil) {
                                if (want_stencil) glEnable(GL_STENCIL_TEST); else glDisable(GL_STENCIL_TEST);
                                gc.stencil_test = want_stencil;
                            }
                            if (want_stencil) {
                                GLenum sf = to_gl_stencil_func(d.stencil_func);
                                GLenum sfail = to_gl_stencil_op(d.stencil_sfail);
                                GLenum dfail = to_gl_stencil_op(d.stencil_dfail);
                                GLenum dpass = to_gl_stencil_op(d.stencil_dpass);
                                if (!cv || gc.stencil_func != sf || gc.stencil_ref != static_cast<GLint>(d.stencil_ref) || gc.stencil_cmask != static_cast<GLuint>(d.stencil_cmask)) {
                                    glStencilFunc(sf, d.stencil_ref, d.stencil_cmask);
                                    gc.stencil_func = sf; gc.stencil_ref = d.stencil_ref; gc.stencil_cmask = d.stencil_cmask;
                                }
                                if (!cv || gc.stencil_sfail != sfail || gc.stencil_dfail != dfail || gc.stencil_dpass != dpass) {
                                    glStencilOp(sfail, dfail, dpass);
                                    gc.stencil_sfail = sfail; gc.stencil_dfail = dfail; gc.stencil_dpass = dpass;
                                }
                                if (!cv || gc.stencil_wmask != static_cast<GLuint>(d.stencil_wmask)) {
                                    glStencilMask(d.stencil_wmask);
                                    gc.stencil_wmask = d.stencil_wmask;
                                }
                            }
                            bool want_depth_test = !d.is_screen_space;
                            bool want_depth_mask = !d.is_screen_space && d.depth_write;
                            bool want_cull = false;
                            GLenum want_cull_mode = GL_BACK;
                            bool want_poly_off = false;
                            if (!d.is_screen_space) {
                                GLenum dfunc = GL_LEQUAL;
                                switch (d.depth_func) {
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
                                if (!cv || gc.depth_func != dfunc) { glDepthFunc(dfunc); gc.depth_func = dfunc; }
                                if (d.is_outline_pass && !d.is_ortho_ui) {
                                    want_cull = true;
                                    want_cull_mode = (m_active_fbo_va != 0) ? GL_BACK : GL_FRONT;
                                    want_poly_off = true;
                                } else if (d.is_3d_draw && d.cull_mode == 1) {
                                    want_cull = true;
                                    want_cull_mode = (m_active_fbo_va != 0) ? GL_FRONT : GL_BACK;
                                } else if (d.is_3d_draw && d.cull_mode == 2) {
                                    want_cull = true;
                                    want_cull_mode = (m_active_fbo_va != 0) ? GL_BACK : GL_FRONT;
                                }
                            }
                            if (!cv || gc.depth_test != want_depth_test) {
                                if (want_depth_test) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
                                gc.depth_test = want_depth_test;
                            }
                            if (!cv || gc.depth_mask != want_depth_mask) {
                                glDepthMask(want_depth_mask ? GL_TRUE : GL_FALSE);
                                gc.depth_mask = want_depth_mask;
                            }
                            if (!cv || gc.cull_face != want_cull) {
                                if (want_cull) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
                                gc.cull_face = want_cull;
                            }
                            if (want_cull && (!cv || gc.cull_mode != want_cull_mode)) {
                                glCullFace(want_cull_mode);
                                gc.cull_mode = want_cull_mode;
                            }
                            if (!cv || gc.poly_offset != want_poly_off) {
                                if (want_poly_off) { glEnable(GL_POLYGON_OFFSET_FILL); glPolygonOffset(3.0f, 6.0f); }
                                else { glDisable(GL_POLYGON_OFFSET_FILL); }
                                gc.poly_offset = want_poly_off;
                            }
                            uint8_t want_cmask = 0x0Fu;
                            bool want_blend = false;
                            GLenum want_eq_rgb = GL_FUNC_ADD, want_eq_a = GL_FUNC_ADD;
                            GLenum want_srgb = GL_ONE, want_drgb = GL_ZERO, want_sa = GL_ONE, want_da = GL_ZERO;
                            if (d.fp_blend_info != 0) {
                                uint8_t cmask = static_cast<uint8_t>(d.fp_blend_info & 0xFFu);
                                uint32_t cfunc = (d.fp_blend_info >> 8) & 0xFu;
                                uint32_t afunc = (d.fp_blend_info >> 12) & 0xFu;
                                uint32_t csrc = (d.fp_blend_info >> 16) & 0xFu;
                                uint32_t cdst = (d.fp_blend_info >> 20) & 0xFu;
                                uint32_t asrc = (d.fp_blend_info >> 24) & 0xFu;
                                uint32_t adst = (d.fp_blend_info >> 28) & 0xFu;
                                if (cmask != 0) {
                                    want_cmask = ((cmask & 0x02u) ? 1u : 0u) | ((cmask & 0x04u) ? 2u : 0u) |
                                                 ((cmask & 0x08u) ? 4u : 0u) | ((cmask & 0x01u) ? 8u : 0u);
                                }
                                if (cfunc != 0 || afunc != 0) {
                                    want_blend = true;
                                    want_eq_rgb = to_gl_blend_func(cfunc);
                                    want_eq_a   = to_gl_blend_func(afunc);
                                    want_srgb   = cfunc ? to_gl_blend_factor(csrc) : GL_ONE;
                                    want_drgb   = cfunc ? to_gl_blend_factor(cdst) : GL_ZERO;
                                    want_sa     = afunc ? to_gl_blend_factor(asrc) : GL_ONE;
                                    want_da     = afunc ? to_gl_blend_factor(adst) : GL_ZERO;
                                } else if (d.fp_native_color) {
                                    want_blend = true;
                                    want_srgb = GL_SRC_ALPHA; want_drgb = GL_ONE_MINUS_SRC_ALPHA;
                                    want_sa   = GL_SRC_ALPHA; want_da   = GL_ONE_MINUS_SRC_ALPHA;
                                }
                            } else if (!d.is_3d_draw) {
                                want_blend = true;
                                want_srgb = GL_SRC_ALPHA; want_drgb = GL_ONE_MINUS_SRC_ALPHA;
                                want_sa   = GL_SRC_ALPHA; want_da   = GL_ONE_MINUS_SRC_ALPHA;
                            }
                            if (!d.fragment_enable) want_cmask = 0;
                            if (!cv || gc.color_mask != want_cmask) {
                                glColorMask((want_cmask & 1u) != 0, (want_cmask & 2u) != 0, (want_cmask & 4u) != 0, (want_cmask & 8u) != 0);
                                gc.color_mask = want_cmask;
                            }
                            if (!cv || gc.blend != want_blend) {
                                if (want_blend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
                                gc.blend = want_blend;
                            }
                            if (want_blend) {
                                if (!cv || gc.blend_eq_rgb != want_eq_rgb || gc.blend_eq_a != want_eq_a) {
                                    glBlendEquationSeparate(want_eq_rgb, want_eq_a);
                                    gc.blend_eq_rgb = want_eq_rgb; gc.blend_eq_a = want_eq_a;
                                }
                                if (!cv || gc.blend_srgb != want_srgb || gc.blend_drgb != want_drgb || gc.blend_sa != want_sa || gc.blend_da != want_da) {
                                    glBlendFuncSeparate(want_srgb, want_drgb, want_sa, want_da);
                                    gc.blend_srgb = want_srgb; gc.blend_drgb = want_drgb; gc.blend_sa = want_sa; gc.blend_da = want_da;
                                }
                            }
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
                            bool want_scissor = false;
                            GLint gl_sx = 0, gl_sy = 0;
                            GLsizei gl_sw = 0, gl_sh = 0;
                            if (d.region_clip.x_max > d.region_clip.x_min && d.region_clip.y_max > d.region_clip.y_min &&
                                (d.region_clip.x_min > 0 || d.region_clip.y_min > 0 ||
                                 d.region_clip.x_max < target_w || d.region_clip.y_max < target_h)) {
                                uint32_t sx = std::min(d.region_clip.x_min, target_w);
                                uint32_t sy_top = std::min(d.region_clip.y_min, target_h);
                                uint32_t sw = std::min(d.region_clip.x_max, target_w) - sx;
                                uint32_t sh = std::min(d.region_clip.y_max, target_h) - sy_top;
                                if (sw > 0 && sh > 0) {
                                    want_scissor = true;
                                    gl_sx = static_cast<GLint>(sx * sc_x + 0.5f);
                                    gl_sy = (m_active_fbo_va != 0)
                                                ? static_cast<GLint>(sy_top * sc_y + 0.5f)
                                                : static_cast<GLint>((target_h - (sy_top + sh)) * sc_y + 0.5f);
                                    gl_sw = static_cast<GLsizei>(sw * sc_x + 0.5f);
                                    gl_sh = static_cast<GLsizei>(sh * sc_y + 0.5f);
                                }
                            }
                            if (!cv || gc.scissor != want_scissor) {
                                if (want_scissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
                                gc.scissor = want_scissor;
                            }
                            if (want_scissor && (!cv || gc.scissor_x != gl_sx || gc.scissor_y != gl_sy || gc.scissor_w != gl_sw || gc.scissor_h != gl_sh)) {
                                glScissor(gl_sx, gl_sy, gl_sw, gl_sh);
                                gc.scissor_x = gl_sx; gc.scissor_y = gl_sy; gc.scissor_w = gl_sw; gc.scissor_h = gl_sh;
                            }
                            gc.valid = true;
                        }

                        auto t_gd0 = std::chrono::steady_clock::now();
                        glDrawElementsBaseVertex(d.gl_prim, static_cast<GLsizei>(d.index_count), GL_UNSIGNED_INT,
                                                 reinterpret_cast<const void*>(draw_ebo_off), base_vertex);
                        auto t_drw1 = std::chrono::steady_clock::now();
                        g_perf_gldraw_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t_drw1 - t_gd0).count());
                        if (m_active_fbo_va == 0 && d.is_fbo_blit) {
                            m_drew_to_default_fb = true;
                        }
                        m_perf_drw_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t_drw1 - t_drw0).count());
                        break;
                    }
                }
            }

            if (!is_photo_frame) {
                {
                    std::lock_guard<std::mutex> lk(g_async_gl.mtx);
                    g_async_gl.submit_idx = -1;
                }
                g_async_gl.cv_done.notify_one();
            } else {
                {
                    std::lock_guard<std::mutex> lk(g_async_gl.mtx);
                    g_async_gl.photo_busy = false;
                    if (!g_photo_mode.active.load(std::memory_order_acquire)) {
                        g_async_gl.photo_ready = false;
                    }
                }
                g_async_gl.cv_done.notify_one();
                if (g_photo_mode.active.load(std::memory_order_acquire) && !m_vsync.load(std::memory_order_relaxed)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(16));
                }
            }
        }
        release_gl_current_unlocked();
        g_async_gl.running.store(false, std::memory_order_release);
    });
    while (!worker_ready.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    std::cout << "[GPURenderer] Switch Async OpenGL Render Thread started on Core 2.\n";
#endif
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

void GPURenderer::set_cpu_boost(bool enable) {
    (void)enable;
    // Disabled: Horizon OS ApmCpuBoostMode_FastLoad downclocks Tegra X1 GPU to 76.8 MHz
    // (designed only for loading screens), which severely degrades gameplay FPS.
    m_cpu_boost.store(false, std::memory_order_release);
#if defined(__SWITCH__)
    appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
#endif
}

void GPURenderer::invalidate_button_textures() {
#if defined(__SWITCH__)
    std::lock_guard<std::mutex> lock(g_async_gl.tex_mtx);
#else
    std::lock_guard<std::mutex> lock(m_mutex);
#endif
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
#if !defined(__SWITCH__)
    if (m_window) {
        SDL_SetWindowFullscreen(m_window, m_fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
    }
#endif
}

void GPURenderer::set_fps_limit(uint32_t fps_limit) {
    m_fps_limit.store(fps_limit, std::memory_order_release);
    m_swap_interval_dirty.store(true, std::memory_order_release);
}

void GPURenderer::set_resolution(uint32_t width, uint32_t height) {
#if defined(__SWITCH__)
    (void)width; (void)height;
#else
    m_win_width = width;
    m_win_height = height;
    if (m_window && !m_fullscreen) {
        SDL_SetWindowSize(m_window, static_cast<int>(width), static_cast<int>(height));
        SDL_SetWindowPosition(m_window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    }
#endif
}

void GPURenderer::shutdown() {
#if defined(__SWITCH__)
    if (g_async_gl.worker.joinable()) {
        {
            std::lock_guard<std::mutex> lk(g_async_gl.mtx);
            g_async_gl.stop = true;
        }
        g_async_gl.cv_worker.notify_one();
        g_async_gl.worker.join();
    }
#endif
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_initialized) return;

#if defined(__SWITCH__)
    bool has_ctx = (m_egl_display != EGL_NO_DISPLAY && m_egl_context != EGL_NO_CONTEXT);
#else
    bool has_ctx = (m_window && m_gl_context);
#endif
    if (has_ctx) {
        make_gl_current_unlocked();
        m_overlay.shutdown_gl();
        for (auto& [dk, ent] : g_tex_data_cache) {
            if (ent.gl_tex_id != 0) glDeleteTextures(1, &ent.gl_tex_id);
        }
        g_tex_data_cache.clear();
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
        for (int i = 0; i < 2; ++i) {
            if (m_persist_vbo_fence[i]) { glDeleteSync(m_persist_vbo_fence[i]); m_persist_vbo_fence[i] = nullptr; }
            if (m_persist_ebo_fence[i]) { glDeleteSync(m_persist_ebo_fence[i]); m_persist_ebo_fence[i] = nullptr; }
        }
        m_persist_vbo_ptr = nullptr;
        m_persist_ebo_ptr = nullptr;
        m_persist_inited = false;
        m_persist_ok = false;
        if (m_default_vbo) { glDeleteBuffers(1, &m_default_vbo); m_default_vbo = 0; }
        if (m_default_ebo) { glDeleteBuffers(1, &m_default_ebo); m_default_ebo = 0; }
        for (auto& [k, me] : m_mesh_cache) {
            if (me.vao) glDeleteVertexArrays(1, &me.vao);
            if (me.vbo) glDeleteBuffers(1, &me.vbo);
            if (me.ebo) glDeleteBuffers(1, &me.ebo);
        }
        m_mesh_cache.clear();
#if defined(__SWITCH__)
        for (const auto& dm : g_async_gl.deferred_del_prev) {
            if (dm.vao) glDeleteVertexArrays(1, &dm.vao);
            if (dm.vbo) glDeleteBuffers(1, &dm.vbo);
            if (dm.ebo) glDeleteBuffers(1, &dm.ebo);
        }
        g_async_gl.deferred_del_prev.clear();
        for (const auto& dm : g_async_gl.deferred_del_cur) {
            if (dm.vao) glDeleteVertexArrays(1, &dm.vao);
            if (dm.vbo) glDeleteBuffers(1, &dm.vbo);
            if (dm.ebo) glDeleteBuffers(1, &dm.ebo);
        }
        g_async_gl.deferred_del_cur.clear();
#endif
        release_gl_current_unlocked();
    }

#if defined(__SWITCH__)
    if (m_cpu_boost.load(std::memory_order_acquire)) {
        appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
        m_cpu_boost.store(false, std::memory_order_release);
    }
    if (m_egl_display != EGL_NO_DISPLAY) {
        if (m_egl_context != EGL_NO_CONTEXT) {
            eglDestroyContext(m_egl_display, m_egl_context);
            m_egl_context = EGL_NO_CONTEXT;
        }
        if (m_egl_surface != EGL_NO_SURFACE) {
            eglDestroySurface(m_egl_display, m_egl_surface);
            m_egl_surface = EGL_NO_SURFACE;
        }
        eglTerminate(m_egl_display);
        m_egl_display = EGL_NO_DISPLAY;
    }
    m_nwin = nullptr;
#else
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
#endif
    SDL_Quit();
    m_initialized = false;
}

void GPURenderer::pump_events() {
    if (!m_initialized) return;

#if defined(__SWITCH__)
    // Dynamic Dock / Handheld resolution adaptation
    AppletOperationMode op_mode = appletGetOperationMode();
    if (op_mode != m_last_op_mode) {
        m_last_op_mode = op_mode;
        bool docked = (op_mode == AppletOperationMode_Console);
        uint32_t nw = docked ? 1920u : 1280u;
        uint32_t nh = docked ? 1080u : 720u;
        std::lock_guard<std::mutex> lk(m_mutex);
        m_win_width = nw;
        m_win_height = nh;
        if (m_nwin) {
            nwindowSetDimensions(m_nwin, nw, nh);
        }
    }

    padUpdate(&m_pad);
    u64 k = padGetButtons(&m_pad);
    HidAnalogStickState ls = padGetStickPos(&m_pad, 0);
    HidAnalogStickState rs = padGetStickPos(&m_pad, 1);

    GxmCtrlState st;
    bool swap_ab = m_swap_ab.load(std::memory_order_acquire);
    if (k & HidNpadButton_Up)                       st.buttons |= 0x00000010u;
    if (k & HidNpadButton_Right)                    st.buttons |= 0x00000020u;
    if (k & HidNpadButton_Down)                     st.buttons |= 0x00000040u;
    if (k & HidNpadButton_Left)                     st.buttons |= 0x00000080u;
    if (k & HidNpadButton_B)                        st.buttons |= swap_ab ? 0x00002000u : 0x00004000u; // South = Cross (or Circle if swapped)
    if (k & HidNpadButton_A)                        st.buttons |= swap_ab ? 0x00004000u : 0x00002000u; // East  = Circle (or Cross if swapped)
    if (k & HidNpadButton_Y)                        st.buttons |= 0x00008000u; // West  = Square
    if (k & HidNpadButton_X)                        st.buttons |= 0x00001000u; // North = Triangle
    if (k & (HidNpadButton_L | HidNpadButton_ZL))   st.buttons |= 0x00000100u; // L
    if (k & (HidNpadButton_R | HidNpadButton_ZR))   st.buttons |= 0x00000200u; // R
    if (k & HidNpadButton_Plus)                     st.buttons |= 0x00000008u; // Start

    auto stick_to_u8 = [](s32 v, bool invert) -> uint8_t {
        if (invert) v = -v;
        if (std::abs(v) < 6000) return 0x80;
        int scaled = (static_cast<int>(v) + 32768) >> 8;
        return static_cast<uint8_t>(std::clamp(scaled, 0, 255));
    };
    st.lx = stick_to_u8(ls.x, false);
    st.ly = stick_to_u8(ls.y, true);  // libnx stick Y is up-positive; Vita SceCtrlData.ly is up-zero
    st.rx = stick_to_u8(rs.x, false);
    st.ry = stick_to_u8(rs.y, true);

    // Minus button toggles the in-game settings overlay (disabled while Photo Mode is active)
    bool menu_combo = (k & HidNpadButton_Minus) != 0;
    if (menu_combo && !m_prev_menu_combo && !g_photo_mode.active.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> olk(m_overlay_mtx);
        m_overlay.toggle();
    }
    m_prev_menu_combo = menu_combo;

    // Touchscreen tap support when the overlay menu is open + Vita SceTouch forwarding
    HidTouchScreenState touch_st{};
    const bool has_touch = (hidGetTouchScreenStates(&touch_st, 1) > 0 && touch_st.count > 0);
    if (has_touch) {
        if (!m_prev_touch_down) {
            m_prev_touch_down = true;
            std::lock_guard<std::mutex> olk(m_overlay_mtx);
            if (m_overlay.is_open()) {
                int dw = static_cast<int>(m_win_width > 0 ? m_win_width : 1280);
                int dh = static_cast<int>(m_win_height > 0 ? m_win_height : 720);
                int mx = static_cast<int>(touch_st.touches[0].x) * dw / 1280;
                int my = static_cast<int>(touch_st.touches[0].y) * dh / 720;
                m_overlay.handle_mouse_click(mx, my, dw, dh);
            }
        }
    } else {
        m_prev_touch_down = false;
    }

    bool menu_open = false;
    {
        std::lock_guard<std::mutex> olk(m_overlay_mtx);
        menu_open = m_overlay.is_open();
        if (menu_open) {
            bool cur[8] = {
                (st.buttons & 0x00000010u) != 0 || st.ly < 0x40,
                (st.buttons & 0x00000040u) != 0 || st.ly > 0xC0,
                (st.buttons & 0x00000080u) != 0 || st.lx < 0x40,
                (st.buttons & 0x00000020u) != 0 || st.lx > 0xC0,
                (k & HidNpadButton_A) != 0 || (k & HidNpadButton_Plus) != 0,
                (k & HidNpadButton_B) != 0,
                (st.buttons & 0x00000100u) != 0,
                (st.buttons & 0x00000200u) != 0,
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

    // Photo Mode: Right Stick click (R3) toggles Photo Mode when settings overlay is closed
    bool photo_active = g_photo_mode.active.load(std::memory_order_acquire);
    {
        const bool r3_now = (k & HidNpadButton_StickR) != 0;
        const bool a_now = (k & HidNpadButton_A) != 0;
        const bool b_now = (k & HidNpadButton_B) != 0;
        const bool x_now = (k & HidNpadButton_X) != 0;
        const bool y_now = (k & HidNpadButton_Y) != 0;
        const bool plus_now = (k & HidNpadButton_Plus) != 0;
        std::lock_guard<std::mutex> plk(g_photo_mode.mtx);
        if (!menu_open && r3_now && !g_photo_mode.prev_r3) {
            if (photo_active || g_photo_mode_enabled.load(std::memory_order_acquire)) {
                photo_active = !photo_active;
                if (photo_active) {
                    g_photo_mode.reset_all();
                    g_photo_mode.capture_req = false;
                    g_photo_mode.flash_alpha = 0.0f;
                    g_photo_mode.toast_frames = 0;
                    g_photo_mode.prev_a = a_now;
                    g_photo_mode.prev_b = b_now;
                    g_photo_mode.prev_x = x_now;
                    g_photo_mode.prev_y = y_now;
                    g_photo_mode.prev_plus = plus_now;
                    g_photo_mode.prev_du = (k & HidNpadButton_Up) != 0;
                    g_photo_mode.prev_dd = (k & HidNpadButton_Down) != 0;
                    g_photo_mode.prev_dl = (k & HidNpadButton_Left) != 0;
                    g_photo_mode.prev_dr = (k & HidNpadButton_Right) != 0;
                }
                g_photo_mode.active.store(photo_active, std::memory_order_release);
            }
        }
        g_photo_mode.prev_r3 = r3_now;

        if (photo_active) {
            auto norm_axis = [](s32 v) -> float {
                constexpr float dz = 5500.0f;
                const float av = std::fabs(static_cast<float>(v));
                if (av <= dz) return 0.0f;
                const float t = std::clamp((av - dz) / (32768.0f - dz), 0.0f, 1.0f);
                const float shaped = t * t; // smooth quadratic response for precise framing
                return (v < 0) ? -shaped : shaped;
            };
            const float lx_f = norm_axis(ls.x);
            const float ly_f = norm_axis(ls.y);
            const float rx_f = norm_axis(rs.x);
            const float ry_f = norm_axis(rs.y);

            // Right stick: look around (yaw right+, pitch up+)
            g_photo_mode.yaw += rx_f * 0.018f;
            if (g_photo_mode.yaw > 6.2831853f) g_photo_mode.yaw -= 6.2831853f;
            if (g_photo_mode.yaw < -6.2831853f) g_photo_mode.yaw += 6.2831853f;
            g_photo_mode.pitch = std::clamp(g_photo_mode.pitch + ry_f * 0.015f, -1.25f, 1.25f);

            // Left stick: move camera relative to current look direction (forward/back + strafe)
            const float cy = std::cos(g_photo_mode.yaw);
            const float sy = std::sin(g_photo_mode.yaw);
            const float cp = std::cos(g_photo_mode.pitch);
            const float sp = std::sin(g_photo_mode.pitch);
            const float fwd_x = sy * cp;
            const float fwd_y = sp;
            const float fwd_z = -cy * cp;
            const float rgt_x = cy;
            const float rgt_z = sy;

            constexpr float move_spd = 0.025f;
            g_photo_mode.pan_x = std::clamp(g_photo_mode.pan_x + (rgt_x * lx_f + fwd_x * ly_f) * move_spd, -25.0f, 25.0f);
            g_photo_mode.pan_y = std::clamp(g_photo_mode.pan_y + (fwd_y * ly_f) * move_spd, -15.0f, 15.0f);
            g_photo_mode.dolly = std::clamp(g_photo_mode.dolly + (rgt_z * lx_f + fwd_z * ly_f) * move_spd, -25.0f, 25.0f);

            if (k & (HidNpadButton_R | HidNpadButton_ZR))
                g_photo_mode.pan_y = std::clamp(g_photo_mode.pan_y + 0.020f, -15.0f, 15.0f);
            if (k & (HidNpadButton_L | HidNpadButton_ZL))
                g_photo_mode.pan_y = std::clamp(g_photo_mode.pan_y - 0.020f, -15.0f, 15.0f);

            // D-Pad navigates the unified Photo Mode settings panel (6 rows)
            const bool du_now = (k & HidNpadButton_Up) != 0;
            const bool dd_now = (k & HidNpadButton_Down) != 0;
            const bool dl_now = (k & HidNpadButton_Left) != 0;
            const bool dr_now = (k & HidNpadButton_Right) != 0;
            constexpr int kPhotoRows = 6;
            if (du_now && !g_photo_mode.prev_du) {
                g_photo_mode.menu_sel = (g_photo_mode.menu_sel + kPhotoRows - 1) % kPhotoRows;
            }
            if (dd_now && !g_photo_mode.prev_dd) {
                g_photo_mode.menu_sel = (g_photo_mode.menu_sel + 1) % kPhotoRows;
            }
            const bool dl_edge = dl_now && !g_photo_mode.prev_dl;
            const bool dr_edge = dr_now && !g_photo_mode.prev_dr;

            switch (g_photo_mode.menu_sel) {
                case 0: // Zoom (FOV)
                    if (dr_now) g_photo_mode.fov_scale = std::min(3.5f, g_photo_mode.fov_scale * 1.010f);
                    if (dl_now) g_photo_mode.fov_scale = std::max(0.45f, g_photo_mode.fov_scale / 1.010f);
                    break;
                case 1: // Inclinaison (Roll)
                    if (dr_now) g_photo_mode.roll = std::clamp(g_photo_mode.roll + 0.012f, -1.5707963f, 1.5707963f);
                    if (dl_now) g_photo_mode.roll = std::clamp(g_photo_mode.roll - 0.012f, -1.5707963f, 1.5707963f);
                    break;
                case 2: // Filtre Couleur (0..8)
                    if (dr_edge) g_photo_mode.filter_mode = (g_photo_mode.filter_mode + 1) % 9;
                    if (dl_edge) g_photo_mode.filter_mode = (g_photo_mode.filter_mode + 8) % 9;
                    break;
                case 3: // Flou Arriere (0..4)
                    if (dr_edge) g_photo_mode.blur_level = std::min(4, g_photo_mode.blur_level + 1);
                    if (dl_edge) g_photo_mode.blur_level = std::max(0, g_photo_mode.blur_level - 1);
                    break;
                case 4: // Mise au Point (0=Auto, 1..10)
                    if (dr_edge) g_photo_mode.focus_level = (g_photo_mode.focus_level + 1) % 11;
                    if (dl_edge) g_photo_mode.focus_level = (g_photo_mode.focus_level + 10) % 11;
                    break;
                case 5: // HUD du Jeu
                    if (dr_edge || dl_edge) g_photo_mode.hide_hud = !g_photo_mode.hide_hud;
                    break;
                default: break;
            }
            g_photo_mode.prev_du = du_now;
            g_photo_mode.prev_dd = dd_now;
            g_photo_mode.prev_dl = dl_now;
            g_photo_mode.prev_dr = dr_now;

            if (a_now && !g_photo_mode.prev_a) g_photo_mode.capture_req = true;
            if (y_now && !g_photo_mode.prev_y) g_photo_mode.hide_hud = !g_photo_mode.hide_hud;
            if (x_now && !g_photo_mode.prev_x) g_photo_mode.show_help = !g_photo_mode.show_help;
            if (plus_now && !g_photo_mode.prev_plus) g_photo_mode.reset_all();
            if (b_now && !g_photo_mode.prev_b) {
                photo_active = false;
                g_photo_mode.active.store(false, std::memory_order_release);
            }
            g_photo_mode.prev_a = a_now;
            g_photo_mode.prev_b = b_now;
            g_photo_mode.prev_x = x_now;
            g_photo_mode.prev_y = y_now;
            g_photo_mode.prev_plus = plus_now;
        }
    }

    const bool suppress_game_input = menu_open || photo_active;
    {
        std::lock_guard<std::mutex> clock(m_ctrl_mtx);
        m_ctrl_state = suppress_game_input ? GxmCtrlState{} : st;
    }
    {
        std::lock_guard<std::mutex> tlk(g_touch_mtx);
        if (suppress_game_input || !has_touch) {
            g_touch_count = 0;
        } else {
            uint32_t cnt = static_cast<uint32_t>(touch_st.count);
            if (cnt > 8) cnt = 8;
            g_touch_count = cnt;
            for (uint32_t i = 0; i < cnt; ++i) {
                g_touch_ids[i] = static_cast<uint8_t>(touch_st.touches[i].finger_id & 0x7Fu);
                int sx = std::clamp(static_cast<int>(touch_st.touches[i].x), 0, 1279);
                int sy = std::clamp(static_cast<int>(touch_st.touches[i].y), 0, 719);
                g_touch_xs[i] = static_cast<int16_t>((sx * 1919) / 1279);
                g_touch_ys[i] = static_cast<int16_t>((sy * 1087) / 719);
            }
        }
    }
#else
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
#endif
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
        uniform vec4 uUvXform;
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
            FragTexCoord = aTexCoord * uUvXform.xy + uUvXform.zw;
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
        uniform float uAlphaRef;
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
            if (uAlphaRef > 0.0 && col.a < uAlphaRef) {
                discard;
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
        uniform int uRemapDepth;
        uniform mat4 uWVP;
        uniform mat4 uModel;
        uniform mat4 uShadowMat;
        uniform int uUseShadow;
        uniform vec4 uUvXform;
        void main() {
            vec4 localPos = vec4(aPos.xyz, 1.0);
            vec4 worldPos = uModel * localPos;
            vec4 outPos = uWVP * localPos;
            if (uRemapDepth != 0) outPos.z = outPos.z * 2.0 - outPos.w;
            if (uFlipY != 0) outPos.y = -outPos.y;
            gl_Position = outPos;
            FragTexCoord = aTexCoord * uUvXform.xy + uUvXform.zw;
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
        uniform vec4 uUvXform;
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
            FragTexCoord = aTexCoord * uUvXform.xy + uUvXform.zw;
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
        uniform int uUseBreak;
        uniform sampler2D uBreakTexture;
        uniform sampler2D uHeightTexture;
        uniform float uBreakWave;
        uniform vec3 uBreakEdgeColor;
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
            } else {
                float breakGlow = 0.0;
                if (uUseBreak != 0) {
                    float v_rel = (FragMaskTexCoord.y - uBreakWave) * 0.85 + 0.5;
                    float h = texture(uHeightTexture, vec2(0.5, clamp(v_rel, 0.0, 1.0))).r;
                    float brk = texture(uBreakTexture, FragMaskTexCoord).r;
                    float d = h * 1.18 - (brk * 0.92 + 0.04);
                    if (d < 0.0) discard;
                    float edge = 0.18;
                    if (d < edge && h < 0.995) {
                        float g = 1.0 - (d / edge);
                        breakGlow = g * g;
                    }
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
                    float invNdv = 1.0 - max(dot(N, V), 0.0);
                    float rim = (invNdv * invNdv * invNdv) * smoothstep(-0.2, 0.4, ndl);
                    col.rgb = col.rgb * celLight + col.rgb * (0.16 * rim);
                }
                if (breakGlow > 0.001) {
                    col.rgb = mix(col.rgb, uBreakEdgeColor * 1.55, clamp(breakGlow * 1.25, 0.0, 1.0));
                    col.rgb += uBreakEdgeColor * (breakGlow * 0.65);
                }
                if (uPremulAlpha != 0) {
                    col.rgb *= col.a;
                }
                FragColorOut = col;
            }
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
        m_def_loc.uAlphaRef       = glGetUniformLocation(m_default_shader_program, "uAlphaRef");
        m_def_loc.uUvXform        = glGetUniformLocation(m_default_shader_program, "uUvXform");
        glUseProgram(m_default_shader_program);
        glUniform1i(m_def_loc.uTexture, 0);
        glUniform1i(m_def_loc.uMaskTexture, 2);
        glUniform4f(m_def_loc.uUvXform, 1.0f, 1.0f, 0.0f, 0.0f);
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
        m_stage_loc.uRemapDepth  = glGetUniformLocation(m_stage_shader_program, "uRemapDepth");
        m_stage_loc.uFlipY       = glGetUniformLocation(m_stage_shader_program, "uFlipY");
        m_stage_loc.uMatColor    = glGetUniformLocation(m_stage_shader_program, "uMatColor");
        m_stage_loc.uTexture     = glGetUniformLocation(m_stage_shader_program, "uTexture");
        m_stage_loc.uHasTexture  = glGetUniformLocation(m_stage_shader_program, "uHasTexture");
        m_stage_loc.uUvXform     = glGetUniformLocation(m_stage_shader_program, "uUvXform");
        glUseProgram(m_stage_shader_program);
        glUniform1i(m_stage_loc.uTexture, 0);
        glUniform1i(m_stage_loc.uShadowMap, 1);
        glUniform3f(m_stage_loc.uLightDir, 0.4f, 0.85f, 0.35f);
        glUniform4f(m_stage_loc.uUvXform, 1.0f, 1.0f, 0.0f, 0.0f);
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
        m_cel_loc.uUvXform         = glGetUniformLocation(m_cel_shader_program, "uUvXform");
        m_cel_loc.uUseBreak        = glGetUniformLocation(m_cel_shader_program, "uUseBreak");
        m_cel_loc.uBreakTexture    = glGetUniformLocation(m_cel_shader_program, "uBreakTexture");
        m_cel_loc.uHeightTexture   = glGetUniformLocation(m_cel_shader_program, "uHeightTexture");
        m_cel_loc.uBreakWave       = glGetUniformLocation(m_cel_shader_program, "uBreakWave");
        m_cel_loc.uBreakEdgeColor  = glGetUniformLocation(m_cel_shader_program, "uBreakEdgeColor");
        glUseProgram(m_cel_shader_program);
        glUniform1i(m_cel_loc.uTexture, 0);
        glUniform1i(m_cel_loc.uMaskTexture, 2);
        glUniform1i(m_cel_loc.uBreakTexture, 3);
        glUniform1i(m_cel_loc.uHeightTexture, 4);
        glUniform3f(m_cel_loc.uLightDir, 0.4f, 0.85f, 0.35f);
        glUniform4f(m_cel_loc.uUvXform, 1.0f, 1.0f, 0.0f, 0.0f);
    }
    glUseProgram(0);
    m_gl_cache.invalidate();
    m_def_ucache = DefUnifCache{};
    m_stage_ucache = StageUnifCache{};
    m_cel_ucache = CelUnifCache{};
    m_prev_bones_valid = false;
    m_bones_gl_inited = false;
    m_prev_bones_uploaded_n = 0;

    glGenVertexArrays(1, &m_default_vao);
    glGenBuffers(1, &m_default_vbo);
    glGenBuffers(1, &m_default_ebo);

    // Initialize persistent-mapped double-half ring buffers (ARB_buffer_storage / GL 4.4+)
    // Eliminates 400-800 glMapBufferRange/glUnmapBuffer Mesa driver calls per frame!
    if (!m_persist_inited) {
        m_persist_inited = true;
        m_persist_ok = false;
        using PfnBufferStorage = void (*)(GLenum, GLsizeiptr, const void*, GLbitfield);
#if defined(__SWITCH__)
        auto pfn_buf_storage = reinterpret_cast<PfnBufferStorage>(eglGetProcAddress("glBufferStorage"));
#else
        auto pfn_buf_storage = reinterpret_cast<PfnBufferStorage>(SDL_GL_GetProcAddress("glBufferStorage"));
#endif
        constexpr GLbitfield kPersistFlags = 0x0002u | 0x0040u | 0x0080u; // MAP_WRITE | MAP_PERSISTENT | MAP_COHERENT
        if (pfn_buf_storage) {
            constexpr size_t kVertStride = 23u * sizeof(float); // sizeof(OutVert) = 92 bytes
            constexpr size_t kHalfVbo = ((8u * 1024u * 1024u) / kVertStride) * kVertStride;
            constexpr size_t kHalfEbo = 4u * 1024u * 1024u;
            glGetError();
            glBindBuffer(GL_ARRAY_BUFFER, m_default_vbo);
            pfn_buf_storage(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(kHalfVbo * 2u), nullptr, kPersistFlags);
            void* vptr = glMapBufferRange(GL_ARRAY_BUFFER, 0, static_cast<GLsizeiptr>(kHalfVbo * 2u), kPersistFlags);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m_default_ebo);
            pfn_buf_storage(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(kHalfEbo * 2u), nullptr, kPersistFlags);
            void* eptr = glMapBufferRange(GL_ELEMENT_ARRAY_BUFFER, 0, static_cast<GLsizeiptr>(kHalfEbo * 2u), kPersistFlags);
            if (vptr && eptr && glGetError() == GL_NO_ERROR) {
                m_persist_vbo_ptr = static_cast<uint8_t*>(vptr);
                m_persist_vbo_half = kHalfVbo;
                m_persist_vbo_off = 0;
                m_persist_vbo_cur_half = 0;
                m_persist_ebo_ptr = static_cast<uint8_t*>(eptr);
                m_persist_ebo_half = kHalfEbo;
                m_persist_ebo_off = 0;
                m_persist_ebo_cur_half = 0;
                m_persist_ok = true;
                std::cout << "[GPURenderer] Persistent-mapped ring buffers enabled (VBO 16MB, EBO 8MB).\n";
            } else {
                // Recreate clean buffers for fallback path
                glDeleteBuffers(1, &m_default_vbo);
                glDeleteBuffers(1, &m_default_ebo);
                glGenBuffers(1, &m_default_vbo);
                glGenBuffers(1, &m_default_ebo);
            }
        }
    }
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
            } else {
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
            } else {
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
            } else {
                bool horiz = max(a.x, a.w) > max(a.y, a.z);
                vec2 blendOffset = horiz ? vec2(a.x, a.w) : vec2(a.y, a.z);
                vec2 blendWeight = blendOffset / max(blendOffset.x + blendOffset.y, 1e-5);

                vec2 d1 = horiz ? vec2( blendOffset.x * uTexelSize.x, 0.0) : vec2(0.0,  blendOffset.x * uTexelSize.y);
                vec2 d2 = horiz ? vec2(-blendOffset.y * uTexelSize.x, 0.0) : vec2(0.0, -blendOffset.y * uTexelSize.y);

                vec3 c1 = texture(uColorTex, vUV + d1).rgb;
                vec3 c2 = texture(uColorTex, vUV + d2).rgb;
                FragColor = vec4(blendWeight.x * c1 + blendWeight.y * c2, 1.0);
            }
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
#if defined(__SWITCH__)
    if (g_async_gl.running.load(std::memory_order_acquire) && !g_async_gl.is_worker()) {
        g_async_gl.guest_viewport = {x, y, w, h, nearz, farz};
        AsyncCmd cmd;
        cmd.type = AsyncCmdType::SetViewport;
        cmd.f0 = x; cmd.f1 = y; cmd.f2 = w; cmd.f3 = h; cmd.f4 = nearz; cmd.f5 = farz;
        g_async_gl.pkts[g_async_gl.rec_idx].cmds.push_back(cmd);
        return;
    }
#endif
    std::lock_guard<std::mutex> lock(m_mutex);
    m_viewport = {x, y, w, h, nearz, farz};
    if (m_initialized && w > 0 && h > 0) {
        make_gl_current_unlocked();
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
            get_drawable_size_unlocked(dw, dh);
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
    m_region_clip = {x_min, y_min, x_max, y_max};
}

void GPURenderer::register_texture(uint32_t tex_va, uint32_t data_va, uint32_t w, uint32_t h, uint32_t stride, uint32_t format, uint32_t type, bool force_reupload) {
#if defined(__SWITCH__)
    std::lock_guard<std::mutex> lock(g_async_gl.tex_mtx);
#else
    std::lock_guard<std::mutex> lock(m_mutex);
#endif
    auto& st = m_textures[tex_va];
    if (st.uploaded && st.gl_tex_id != 0 &&
        st.data_va == data_va && st.width == w && st.height == h &&
        st.stride == stride && st.format == format && st.type == type) {
        // Always re-verify the 32-point content_hash on next draw (catches both dynamic linear UI updates
        // AND Dressing Room outfit swaps that reuse the same CDRAM address / SceGxmTexture slot!)
        st.last_hash_frame = ~0ULL;
        return;
    }
    st.data_va = data_va;
    st.width = w;
    st.height = h;
    st.stride = stride;
    st.format = format;
    st.type = type;
    st.gl_tex_id = 0;
    st.uploaded = false;
    st.last_hash_frame = ~0ULL;
}

void GPURenderer::invalidate_texture_data(uint32_t data_va) {
    if (data_va == 0) return;
#if defined(__SWITCH__)
    std::lock_guard<std::mutex> lock(g_async_gl.tex_mtx);
#else
    std::lock_guard<std::mutex> lock(m_mutex);
#endif
    for (auto& kv : m_textures) {
        if (kv.second.data_va == data_va) {
            kv.second.uploaded = false;
        }
    }
}

void GPURenderer::set_texture_palette(uint32_t tex_va, uint32_t palette_va) {
#if defined(__SWITCH__)
    std::lock_guard<std::mutex> lock(g_async_gl.tex_mtx);
#else
    std::lock_guard<std::mutex> lock(m_mutex);
#endif
    auto& st = m_textures[tex_va];
    if (st.palette_va == palette_va) return;
    st.palette_va = palette_va;
    st.uploaded = false;
}

void GPURenderer::set_texture_addr_mode(uint32_t tex_va, bool is_v, uint32_t mode) {
#if defined(__SWITCH__)
    std::lock_guard<std::mutex> lock(g_async_gl.tex_mtx);
#else
    std::lock_guard<std::mutex> lock(m_mutex);
#endif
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
                else if (lname.find("break") != std::string::npos)
                    info.role = GxpParamRole::BreakSampler;
                else if (lname.find("height") != std::string::npos)
                    info.role = GxpParamRole::HeightSampler;
                else if (lname.find("blend") != std::string::npos)
                    info.role = GxpParamRole::BlendSampler;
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
                    if (lname == "m_colorscale" || lname == "m_color" || lname.find("diffuse") != std::string::npos || lname.find("matcolor") != std::string::npos)
                        info.role = GxpParamRole::ColorScale;
                    else if (lname == "m_eyepos") info.role = GxpParamRole::EyePos;
                    else if (lname == "m_fogparameter") info.role = GxpParamRole::FogParam;
                    else if (lname == "m_outlineparam") info.role = GxpParamRole::OutlineParam;
                    else if (lname == "m_uvoffset") info.role = GxpParamRole::UvOffset;
                    else if (lname == "m_uvscale") info.role = GxpParamRole::UvScale;
                    else if (lname == "m_uvoffset2") info.role = GxpParamRole::UvOffset2;
                    else if (lname == "m_uvscale2") info.role = GxpParamRole::UvScale2;
                    else if (lname == "m_alphaparam") info.role = GxpParamRole::AlphaParam;
                    else if (lname == "m_rendoffset") info.role = GxpParamRole::RendOffset;
                    else if (lname == "m_charaparameter") info.role = GxpParamRole::CharaParam;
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
#if defined(__SWITCH__)
    std::lock_guard<std::mutex> lock(g_async_gl.prog_mtx);
#else
    std::lock_guard<std::mutex> lock(m_mutex);
#endif
    auto params = parse_gxp_params(mem_base, gxp_va);
    bool has_uv2_xform = false;
    for (const auto& p : params) {
        if (p.role == GxpParamRole::UvOffset2 || p.role == GxpParamRole::UvScale2) {
            has_uv2_xform = true;
            break;
        }
    }
    static const bool s_dump_vfx = (std::getenv("SK_DUMP_VFX") != nullptr && std::string(std::getenv("SK_DUMP_VFX")) == "1");
    if (s_dump_vfx) {
        static std::set<std::string> s_seen_vp;
        std::string sig;
        for (const auto& p : params) {
            if (p.category == 1 || p.category == 2) {
                sig += (p.category == 2 ? " S:" : " U:") + p.name +
                       "[c" + std::to_string(p.comp_count) + "a" + std::to_string(p.array_size) +
                       "@r" + std::to_string(p.res_index) + "k" + std::to_string(p.container_idx) + "]";
            }
        }
        if (s_seen_vp.insert(sig).second) {
            std::cout << "[VFX-VP]" << sig << "\n";
        }
    }
    std::vector<GxpParamInfo> active_uniforms;
    active_uniforms.reserve(12);
    const GxpParamInfo* attr_sem_lut[64] = {};
    bool use_reflection_attrs = false;
    for (const auto& p : params) {
        if (p.category == 1 && p.role != GxpParamRole::None) {
            active_uniforms.push_back(p);
        } else if (p.category == 0 && p.res_index < 64) {
            attr_sem_lut[p.res_index] = &p;
            use_reflection_attrs = true;
        }
    }
    bool has_uv = false, has_normal = false, has_skin = false, has_uv2 = false;
    std::vector<GxmResolvedAttr> resolved_attrs;
    resolved_attrs.reserve(attrs.size());
    int attr_idx = 0;
    for (const auto& attr : attrs) {
        uint8_t kind = 0;
        if (use_reflection_attrs) {
            const GxpParamInfo* pi = (attr.reg_index < 64) ? attr_sem_lut[attr.reg_index] : nullptr;
            if (pi) {
                uint8_t sem = pi->semantic;
                if (sem == 11) kind = 1;
                else if (sem == 14 && pi->semantic_idx == 0) { kind = 2; has_uv = true; }
                else if (sem == 14 && pi->semantic_idx == 1) { kind = 7; has_uv2 = true; }
                else if (sem == 6 || sem == 7) kind = 3;
                else if (sem == 9) { kind = 4; has_normal = true; }
                else if (sem == 5) { kind = 5; has_skin = true; }
                else if (sem == 4) { kind = 6; has_skin = true; }
            }
        } else {
            if (attr_idx == 0) kind = 1;
            else if (attr.component_count == 2 && attr_idx <= 2) { kind = 2; has_uv = true; }
            else kind = 3;
        }
        if (kind != 0 && attr.stream_index < streams.size()) {
            resolved_attrs.push_back(GxmResolvedAttr{
                attr.stream_index, attr.offset, streams[attr.stream_index].stride,
                attr.format, attr.component_count, kind
            });
        }
        attr_idx++;
    }
    m_vprogs[prog_va] = GxmVertexProgramState{
        prog_va, gxp_va, attrs, streams, std::move(params), std::move(active_uniforms),
        std::move(resolved_attrs), has_uv, has_normal, has_skin, has_uv2, has_uv2_xform
    };
}

void GPURenderer::register_fragment_program(uint32_t prog_va, uint32_t gxp_va, uint32_t blend_info, const uint8_t* mem_base) {
#if defined(__SWITCH__)
    std::lock_guard<std::mutex> lock(g_async_gl.prog_mtx);
#else
    std::lock_guard<std::mutex> lock(m_mutex);
#endif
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
                sig += (p.category == 2 ? " S:" : " U:") + p.name +
                       "[c" + std::to_string(p.comp_count) + "a" + std::to_string(p.array_size) +
                       "@r" + std::to_string(p.res_index) + "k" + std::to_string(p.container_idx) + "]";
            }
        }
        if (s_seen_fp.insert(sig).second) {
            std::cout << "[VFX-FP] " << sig << "\n";
        }
    }
    std::vector<GxpParamInfo> active_params;
    active_params.reserve(8);
    for (const auto& p : params) {
        if (p.role != GxpParamRole::None) {
            active_params.push_back(p);
        }
    }
    m_fprogs[prog_va] = GxmFragmentProgramState{prog_va, gxp_va, blend_info, uses_native_color, std::move(params), std::move(active_params)};
}

void GPURenderer::set_vertex_program(uint32_t prog_va) { m_current_vprog = prog_va; }
void GPURenderer::set_fragment_program(uint32_t prog_va) { m_current_fprog = prog_va; }
void GPURenderer::set_vertex_stream(uint32_t stream_idx, uint32_t stream_va) {
    if (stream_idx < 16) m_current_vstreams[stream_idx] = stream_va;
}
void GPURenderer::set_fragment_texture(uint32_t tex_idx, uint32_t tex_va) {
    if (tex_idx < 16) m_current_ftextures[tex_idx] = tex_va;
}
void GPURenderer::set_vertex_uniform_buffer(uint32_t ubuf_va) {
    m_current_vubuf = ubuf_va;
    m_vubufs[0] = ubuf_va;
    m_vubufs[14] = ubuf_va;
}
void GPURenderer::set_fragment_uniform_buffer(uint32_t ubuf_va) {
    m_current_fubuf = ubuf_va;
    m_fubufs[0] = ubuf_va;
    m_fubufs[14] = ubuf_va;
}
void GPURenderer::set_vertex_uniform_buffer_slot(uint32_t slot, uint32_t ubuf_va) {
    if (slot < 16) m_vubufs[slot] = ubuf_va;
}
void GPURenderer::set_fragment_uniform_buffer_slot(uint32_t slot, uint32_t ubuf_va) {
    if (slot < 16) m_fubufs[slot] = ubuf_va;
}
void GPURenderer::set_depth_func(uint32_t func) {
    m_depth_func = func;
}
void GPURenderer::set_depth_write(uint32_t mode) {
    m_depth_write = (mode == 0);
}
void GPURenderer::set_cull_mode(uint32_t mode) {
    m_cull_mode = mode;
}
void GPURenderer::set_stencil_func(uint32_t func, uint32_t sfail, uint32_t dfail, uint32_t dpass, uint8_t cmask, uint8_t wmask) {
    m_stencil_func = func;
    m_stencil_sfail = sfail;
    m_stencil_dfail = dfail;
    m_stencil_dpass = dpass;
    m_stencil_cmask = cmask;
    m_stencil_wmask = wmask;
}
void GPURenderer::set_stencil_ref(uint8_t ref) {
    m_stencil_ref = ref;
}
void GPURenderer::set_fragment_program_enable(bool enable) {
    m_fragment_enable = enable;
}

GLuint GPURenderer::ensure_texture_uploaded(uint32_t tex_va, const uint8_t* mem_base) {
#if defined(__SWITCH__)
    auto t_tex0 = std::chrono::steady_clock::now();
    struct TexTimer {
        std::chrono::steady_clock::time_point t0;
        ~TexTimer() {
            g_perf_tex_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        }
    } tex_timer{t_tex0};
    std::lock_guard<std::mutex> tex_lk(g_async_gl.tex_mtx);
#endif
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

    // Secondary GL texture cache keyed by (data_va, w, h, format, type, palette_va):
    // prevents redundant CPU decode + glTexImage2D + glGenerateMipmap when 2D menus
    // reuse temporary/stack SceGxmTexture descriptors across different sprites!
    TexDataKey dk{tex.data_va, tex.width, tex.height, tex.format, tex.type, tex.palette_va};
    auto& cache_ent = g_tex_data_cache[dk];
    if (cache_ent.gl_tex_id != 0 && tex.gl_tex_id != cache_ent.gl_tex_id) {
        tex.gl_tex_id = cache_ent.gl_tex_id;
        tex.content_hash = cache_ent.content_hash;
        tex.last_hash_frame = cache_ent.last_hash_frame;
        tex.uploaded = true;
        tex.wrap_dirty = true;
    }
    cache_ent.last_used_frame = m_frame_count;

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

    // Fast 32-point sampled content hash:
    // - Uncompressed textures: re-check at most once per frame.
    // - Compressed DXT1/3/5 textures: only re-check when register_texture() sets last_hash_frame = ~0ULL
    //   (zero per-frame overhead in combat, yet catches Dressing Room outfit swaps reusing CDRAM!).
    bool is_yuv_video = (base_fmt == 0x90000000u || base_fmt == 0x91000000u || base_fmt == 0x92000000u);
    bool is_uncompressed = (base_fmt != 0x85000000u && base_fmt != 0x86000000u && base_fmt != 0x87000000u);
    if (tex.uploaded && tex.gl_tex_id != 0 &&
        (tex.last_hash_frame == m_frame_count || (!is_uncompressed && tex.last_hash_frame != ~0ULL))) {
        if (tex.wrap_dirty && !is_yuv_video) {
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, tex.gl_tex_id);
            m_gl_cache.active_tex = 0;
            m_gl_cache.bound_tex[0] = tex.gl_tex_id;
            apply_texture_wrap(tex);
        }
        return tex.gl_tex_id;
    }
    uint64_t cur_hash = 0;
    {
        size_t total_bytes = 0;
        if (!is_uncompressed) {
            size_t bw = (static_cast<size_t>(w) + 3u) / 4u;
            size_t bh = (static_cast<size_t>(h) + 3u) / 4u;
            total_bytes = bw * bh * ((base_fmt == 0x85000000u) ? 8u : 16u);
        } else {
            size_t bpp = (base_fmt == 0x0C000000u) ? 4u : ((base_fmt == 0x00000000u || base_fmt == 0x95000000u || base_fmt == 0x90000000u || base_fmt == 0x91000000u) ? 1u : 2u);
            total_bytes = static_cast<size_t>(w) * h * bpp;
        }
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
        if (cur_hash == 0 || cur_hash == tex.content_hash) {
            if (tex.wrap_dirty && !is_yuv_video) {
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, tex.gl_tex_id);
                m_gl_cache.active_tex = 0;
                m_gl_cache.bound_tex[0] = tex.gl_tex_id;
                apply_texture_wrap(tex);
            }
            return tex.gl_tex_id;
        }
    }
    tex.content_hash = cur_hash;

    const bool was_uploaded = (tex.uploaded && tex.gl_tex_id != 0);
#if defined(__SWITCH__)
    g_perf_tex_uploads++;
#endif
    if (tex.gl_tex_id == 0) {
        glGenTextures(1, &tex.gl_tex_id);
    }
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex.gl_tex_id);
    m_gl_cache.active_tex = 0;
    m_gl_cache.bound_tex[0] = tex.gl_tex_id;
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

    static thread_local std::vector<uint8_t> final_rgba;
    final_rgba.clear();
    bool used_hw_s3tc = false;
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
        static int s_s3tc_ok = -1;
        const bool is_btn_candidate = (base_fmt == 0x87000000u && ((w == 32 && h == 32) || (w == 256 && h == 128)));
        if (s_s3tc_ok != 0 && swizzle == 0 && !is_btn_candidate && (w & 3u) == 0 && (h & 3u) == 0 && w >= 4 && h >= 4) {
            GLenum gl_fmt = (base_fmt == 0x85000000u) ? 0x83F1u  // GL_COMPRESSED_RGBA_S3TC_DXT1_EXT
                          : (base_fmt == 0x86000000u) ? 0x83F2u  // GL_COMPRESSED_RGBA_S3TC_DXT3_EXT
                                                      : 0x83F3u; // GL_COMPRESSED_RGBA_S3TC_DXT5_EXT
            if (s_s3tc_ok < 0) glGetError();
            glCompressedTexImage2D(GL_TEXTURE_2D, 0, gl_fmt, static_cast<GLsizei>(w), static_cast<GLsizei>(h), 0,
                                   static_cast<GLsizei>(bw * bh * block_size), blk_src);
            if (s_s3tc_ok < 0) {
                s_s3tc_ok = (glGetError() == GL_NO_ERROR) ? 1 : 0;
                std::cout << "[GPURenderer] Hardware S3TC/DXT textures: " << (s_s3tc_ok ? "ENABLED" : "CPU fallback") << "\n";
            }
            if (s_s3tc_ok == 1) {
                used_hw_s3tc = true;
            }
        }
        if (!used_hw_s3tc) {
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
        if (base_fmt == 0x87000000u && ((w == 32 && h == 32) || (w == 256 && h == 128))) {
            auto lay = static_cast<ControllerLayout>(m_controller_layout.load(std::memory_order_acquire));
            bool sw  = m_swap_ab.load(std::memory_order_acquire);
            size_t raw_bytes = static_cast<size_t>(bw) * bh * block_size;
            if (ButtonIcons::patch_standalone_button_sprite(final_rgba.data(), w, h, src, raw_bytes, lay, sw)) {
                tex.is_button_icon_tex = true;
            }
        }
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, final_rgba.data());
        }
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
        if (tex.uploaded) {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, final_rgba.data());
        } else {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, final_rgba.data());
        }
    }

    // Generate mipmaps only on initial upload of uncompressed static 3D textures (avoid S3TC, linear 2D/UI, video & re-upload stalls)
    if (!was_uploaded && !used_hw_s3tc && w >= 16 && h >= 16 && tex.type != 0x60000000u && tex.type != 0xC0000000u && base_fmt != 0x12000000u && !is_yuv_video) {
        glGenerateMipmap(GL_TEXTURE_2D);
#if defined(__SWITCH__)
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
#else
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
#endif
    }

    if (m_tex_dump_count < 4 && !final_rgba.empty() && tex.data_va != 0x60000000u) {
        std::string tpath = "captures/tex_" + std::to_string(m_tex_dump_count++) + ".bmp";
        save_rgba_bmp(tpath, final_rgba.data(), w, h);
    }

    tex.uploaded = true;
    cache_ent.gl_tex_id = tex.gl_tex_id;
    cache_ent.content_hash = tex.content_hash;
    cache_ent.last_hash_frame = tex.last_hash_frame;
    cache_ent.last_used_frame = m_frame_count;
    return tex.gl_tex_id;
}

void GPURenderer::draw(uint32_t prim_type, uint32_t index_type, uint32_t index_data_va, uint32_t index_count, const uint8_t* mem_base) {
#if defined(__SWITCH__)
    const bool use_async = g_async_gl.running.load(std::memory_order_acquire) && !g_async_gl.is_worker();
    uint64_t t_draw_start = armGetSystemTick();
    struct DrawTimer {
        bool async_mode;
        uint64_t& acc_gl;
        uint64_t& acc_vtx;
        uint64_t& acc_unif;
        uint64_t& acc_drw;
        uint64_t t0;
        uint64_t t_stage;
        int stage = 0; // 0=vtx, 1=unif, 2=drw
        void enter_unif() {
            uint64_t now = armGetSystemTick();
            uint64_t dt = now - t_stage;
            if (async_mode) g_async_gl.guest_vtx_ticks += dt;
            else acc_vtx += armTicksToNs(dt);
            t_stage = now;
            stage = 1;
        }
        void enter_drw() {
            uint64_t now = armGetSystemTick();
            uint64_t dt = now - t_stage;
            if (async_mode) g_async_gl.guest_unif_ticks += dt;
            else acc_unif += armTicksToNs(dt);
            t_stage = now;
            stage = 2;
        }
        ~DrawTimer() {
            uint64_t now = armGetSystemTick();
            uint64_t rem = now - t_stage;
            if (async_mode) {
                if (stage == 0) g_async_gl.guest_vtx_ticks += rem;
                else g_async_gl.guest_unif_ticks += rem;
            } else {
                uint64_t rem_ns = armTicksToNs(rem);
                if (stage == 0) acc_vtx += rem_ns;
                else if (stage == 1) acc_unif += rem_ns;
                else acc_drw += rem_ns;
                acc_gl += armTicksToNs(now - t0);
            }
        }
    } draw_timer{use_async, m_perf_gl_ns, m_perf_vtx_ns, m_perf_unif_ns, m_perf_drw_ns, t_draw_start, t_draw_start, 0};
    std::unique_lock<std::mutex> lock(m_mutex, std::defer_lock);
    std::unique_lock<std::mutex> prog_lock(g_async_gl.prog_mtx, std::defer_lock);
    if (!use_async) {
        lock.lock();
    } else {
        prog_lock.lock();
    }
    if (!m_initialized || index_count == 0 || mem_base == nullptr) return;
    if (!use_async) {
        make_gl_current_unlocked();
        m_perf_draws_accum++;
    } else {
        g_async_gl.guest_draws_frame++;
    }
#else
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_initialized || index_count == 0 || mem_base == nullptr) return;
    make_gl_current_unlocked();
    m_perf_draws_accum++;
#endif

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
#if !defined(__SWITCH__)
    if ((s_debug_gpu || !m_cap_criware_saved) && m_current_ftextures[0] != 0) {
        auto tit = m_textures.find(m_current_ftextures[0]);
        is_real_tex = (tit != m_textures.end() && tit->second.data_va != 0x60000000u);
    }
#endif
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
                if (off + 16 < 0xF8000000ULL) {
                    uint64_t v0 = 0, v1 = 0;
                    std::memcpy(&v0, mem_base + off, 8);
                    std::memcpy(&v1, mem_base + off + 8, 8);
                    h = (h ^ v0) * 1099511628211ULL;
                    h = (h ^ v1) * 1099511628211ULL;
                }
            }
        }
        return h;
    };
    uint64_t mesh_key = 0;
    uint64_t mesh_sig = 0;
    bool mesh_cache_eligible = false;
    GLuint cached_vao = 0;
    float mesh_uv2_ymin = 0.0f;
    float mesh_uv2_ymax = 0.0f;
    if (!should_dump && index_count >= 36 && vp_it != m_vprogs.end() && !vp_it->second.streams.empty() && m_current_vstreams[0] >= 0x10000) {
        if (!vp_it->second.has_uv2_xform_param) {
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
#if defined(__SWITCH__)
            {
                std::lock_guard<std::mutex> mlk(g_async_gl.mesh_cache_mtx);
                auto cit = m_mesh_cache.find(mesh_key);
                if (cit != m_mesh_cache.end() && cit->second.sig_hash == mesh_sig) {
                    cit->second.last_used_frame = use_async ? g_async_gl.guest_frame_count : m_frame_count;
                    cached_vao = cit->second.vao;
                    has_uv = cit->second.has_uv;
                    has_normal = cit->second.has_normal;
                    has_skin = cit->second.has_skin;
                    mesh_uv2_ymin = cit->second.uv2_y_min;
                    mesh_uv2_ymax = cit->second.uv2_y_max;
                }
            }
#else
            auto cit = m_mesh_cache.find(mesh_key);
            if (cit != m_mesh_cache.end() && cit->second.sig_hash == mesh_sig) {
                cit->second.last_used_frame = m_frame_count;
                cached_vao = cit->second.vao;
                has_uv = cit->second.has_uv;
                has_normal = cit->second.has_normal;
                has_skin = cit->second.has_skin;
                mesh_uv2_ymin = cit->second.uv2_y_min;
                mesh_uv2_ymax = cit->second.uv2_y_max;
            }
#endif
        }
    }

#if defined(__SWITCH__)
    bool deferred_raw_unpack = false;
    uint32_t deferred_vert_count = 0;
    uint8_t deferred_raw_plan_count = 0;
    AsyncDrawData::RawAttrPlan deferred_raw_plans[12];
#endif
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
        has_uv = vp.has_uv;
        has_normal = vp.has_normal;
        has_skin = vp.has_skin;
        const bool has_uv2 = vp.has_uv2;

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
        // Offload dynamic vertex unpacking from Core 0 onto Core 2 Async GL worker on Switch
#if defined(__SWITCH__)
        if (use_async && !should_dump && !has_uv2 && !vp.has_uv2_xform_param && vp.resolved_attrs.size() <= 12) {
            AsyncFramePacket& pkt = g_async_gl.pkts[g_async_gl.rec_idx];
            uint32_t stream_pool_off[16] = {};
            uint16_t stream_max_end[16] = {};
            uint16_t stream_stride[16] = {};
            bool stream_used[16] = {};
            for (const auto& ra : vp.resolved_attrs) {
                if (ra.stream_index >= 16) continue;
                uint32_t stream_va = m_current_vstreams[ra.stream_index];
                if (stream_va >= 0x10000 && stream_va < 0xF0000000u) {
                    uint64_t end_off = static_cast<uint64_t>(stream_va) + static_cast<uint64_t>(max_idx) * ra.stride + ra.offset + 16;
                    if (end_off < 0xF8000000ULL) {
                        stream_used[ra.stream_index] = true;
                        stream_stride[ra.stream_index] = ra.stride;
                        uint16_t ae = static_cast<uint16_t>(ra.offset + 16);
                        if (ae > stream_max_end[ra.stream_index]) stream_max_end[ra.stream_index] = ae;
                        if (ra.stride > stream_max_end[ra.stream_index]) stream_max_end[ra.stream_index] = ra.stride;
                    }
                }
            }
            for (int s = 0; s < 16; ++s) {
                if (!stream_used[s]) continue;
                uint32_t stream_va = m_current_vstreams[s];
                uint16_t st = stream_stride[s];
                size_t slice_bytes = (st == 0)
                                         ? static_cast<size_t>(stream_max_end[s])
                                         : (static_cast<size_t>(vert_count - 1) * st + stream_max_end[s]);
                size_t cur_sz = pkt.raw_verts_pool.size();
                size_t aligned_off = (cur_sz + 3u) & ~size_t(3u);
                pkt.raw_verts_pool.resize(aligned_off + slice_bytes);
                std::memcpy(pkt.raw_verts_pool.data() + aligned_off,
                            mem_base + stream_va + static_cast<size_t>(min_idx) * st,
                            slice_bytes);
                stream_pool_off[s] = static_cast<uint32_t>(aligned_off);
            }
            deferred_raw_plan_count = 0;
            for (const auto& ra : vp.resolved_attrs) {
                if (ra.stream_index >= 16 || !stream_used[ra.stream_index]) continue;
                if (deferred_raw_plan_count >= 12) break;
                uint32_t stream_va = m_current_vstreams[ra.stream_index];
                uint64_t end_off = static_cast<uint64_t>(stream_va) + static_cast<uint64_t>(max_idx) * ra.stride + ra.offset + 16;
                if (end_off >= 0xF8000000ULL) continue;
                deferred_raw_plans[deferred_raw_plan_count++] = AsyncDrawData::RawAttrPlan{
                    stream_pool_off[ra.stream_index] + ra.offset,
                    ra.stride, ra.format, ra.comp_count, ra.kind
                };
                if (ra.kind == 1 && !has_normal && !is_screen_space) {
                    const uint32_t check_n = std::min<uint32_t>(vert_count, 8u);
                    const uint8_t* pbase = mem_base + stream_va + static_cast<size_t>(min_idx) * ra.stride + ra.offset;
                    for (uint32_t ci = 0; ci < check_n; ++ci) {
                        float p[4] = {0, 0, 0, 1};
                        const uint8_t* psrc = pbase + static_cast<size_t>(ci) * ra.stride;
                        if (ra.format == 9) {
                            const uint8_t n = (ra.comp_count < 4) ? ra.comp_count : 4;
                            std::memcpy(p, psrc, static_cast<size_t>(n) * 4u);
                        } else {
                            read_attr_vec4(psrc, ra.format, ra.comp_count, p);
                        }
                        if (std::fabs(p[0]) > 2.0f || std::fabs(p[1]) > 2.0f) {
                            is_screen_space = true;
                            break;
                        }
                    }
                }
            }
            deferred_raw_unpack = true;
            deferred_vert_count = vert_count;
        } else
#endif
        {
        verts.resize(vert_count);
        // Build active attribute pointer plans directly from pre-resolved vp.resolved_attrs (zero reflection per draw!)
        struct AttrPlan {
            const uint8_t* base;
            uint16_t stride;
            uint8_t format;
            uint8_t comp_count;
            uint8_t kind; // 1=POS, 2=UV0, 3=COL, 4=NORM, 5=BWGT, 6=BIDX, 7=UV2
        };
        AttrPlan plans[16];
        int plan_count = 0;
        for (const auto& ra : vp.resolved_attrs) {
            if (plan_count >= 16) break;
            uint32_t stream_va = m_current_vstreams[ra.stream_index];
            if (stream_va >= 0x10000 && stream_va < 0xF0000000u) {
                uint64_t end_off = static_cast<uint64_t>(stream_va) + static_cast<uint64_t>(max_idx) * ra.stride + ra.offset + 16;
                if (end_off < 0xF8000000ULL) {
                    plans[plan_count++] = AttrPlan{
                        mem_base + stream_va + ra.offset,
                        ra.stride, ra.format, ra.comp_count, ra.kind
                    };
                }
            }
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
                const uint8_t* src = ap.base + static_cast<size_t>(vi) * ap.stride;
                if (ap.format == 9) { // F32 fast path (most common for POS/UV/NORM)
                    const uint8_t n = (ap.comp_count < 4) ? ap.comp_count : 4;
                    switch (ap.kind) {
                        case 1:
                            std::memcpy(ov.pos, src, static_cast<size_t>(n) * 4u);
                            if (!has_normal && (std::fabs(ov.pos[0]) > 2.0f || std::fabs(ov.pos[1]) > 2.0f)) {
                                is_screen_space = true;
                            }
                            break;
                        case 2: std::memcpy(ov.uv, src, static_cast<size_t>(n < 2 ? n : 2) * 4u); break;
                        case 3: std::memcpy(ov.col, src, static_cast<size_t>(n) * 4u); break;
                        case 4: std::memcpy(ov.norm, src, static_cast<size_t>(n < 3 ? n : 3) * 4u); break;
                        case 5: std::memcpy(ov.bweight, src, static_cast<size_t>(n) * 4u); break;
                        case 6: std::memcpy(ov.bindices, src, static_cast<size_t>(n) * 4u); break;
                        case 7: std::memcpy(ov.uv2, src, static_cast<size_t>(n < 2 ? n : 2) * 4u); break;
                    }
                } else {
                    float val[4];
                    read_attr_vec4(src, ap.format, ap.comp_count, val);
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
            }
            if (!has_uv2) {
                ov.uv2[0] = ov.uv[0];
                ov.uv2[1] = ov.uv[1];
            }
            if (li == 0) {
                mesh_uv2_ymin = ov.uv2[1];
                mesh_uv2_ymax = ov.uv2[1];
            } else {
                if (ov.uv2[1] < mesh_uv2_ymin) mesh_uv2_ymin = ov.uv2[1];
                if (ov.uv2[1] > mesh_uv2_ymax) mesh_uv2_ymax = ov.uv2[1];
            }
            if (should_dump && li < 4) {
                std::cout << "  vert[" << li << "] pos=(" << ov.pos[0] << "," << ov.pos[1] << "," << ov.pos[2] << "," << ov.pos[3]
                          << ") uv=(" << ov.uv[0] << "," << ov.uv[1]
                          << ") col=(" << ov.col[0] << "," << ov.col[1] << "," << ov.col[2] << "," << ov.col[3] << ")\n";
            }
        }
        }
    } else {
        return;
    }
    } // end if (cached_vao == 0)
#if defined(__SWITCH__)
    draw_timer.enter_unif();
#endif

    bool is_fbo_blit = false;
#if defined(__SWITCH__)
    const uint32_t cur_fbo_va = use_async ? g_async_gl.guest_active_fbo_va : m_active_fbo_va;
    if (has_uv && index_count <= 6 && !has_normal && !has_skin && m_current_ftextures[0] != 0 && cur_fbo_va != 0) {
        bool match_fbo = false;
        {
            std::lock_guard<std::mutex> tlk(g_async_gl.tex_mtx);
            auto tex_it = m_textures.find(m_current_ftextures[0]);
            if (tex_it != m_textures.end() && tex_it->second.data_va == cur_fbo_va) {
                match_fbo = use_async ? (g_async_gl.guest_known_fbos.count(cur_fbo_va) != 0)
                                      : (m_fbos.count(cur_fbo_va) != 0);
            }
        }
        if (match_fbo) {
            if (use_async) {
                g_async_gl.guest_active_fbo_va = 0;
                is_fbo_blit = true;
            } else {
                int dw = 960, dh = 544;
                get_drawable_size_unlocked(dw, dh);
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
                m_gl_cache.invalidate();
                is_fbo_blit = true;
            }
        }
    }
#else
    if (has_uv && m_current_ftextures[0] != 0 && m_active_fbo_va != 0) {
        auto tex_it = m_textures.find(m_current_ftextures[0]);
        if (tex_it != m_textures.end() && tex_it->second.data_va == m_active_fbo_va && m_fbos.count(m_active_fbo_va)) {
            int dw = 960, dh = 544;
            get_drawable_size_unlocked(dw, dh);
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
            m_gl_cache.invalidate();
            is_fbo_blit = true;
        }
    }
#endif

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
    bool has_uv2_xform = false;
    float uv_offset2[2] = {0.0f, 0.0f};
    float uv_scale2[2] = {1.0f, 1.0f};
    bool has_alpha_param = false;
    float alpha_ref = 0.0f;
    float vs_mparam0[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    float vs_mparam1[4] = {1.0f, 1.0f, 1.0f, 0.0f};
    float shadow_col[4] = {0.65f, 0.70f, 0.80f, 0.5f};
    float fog_col[4] = {0.75f, 0.88f, 1.0f, 0.0f};
    static float bones_data[64 * 16];
    uint32_t uploaded_bones = 0;
    const float* bones_src_ptr = nullptr;
    uint32_t bones_src_count = 0;
    uint32_t bones_src_stride = 0;
    bool bones_dirty = false;

    if (!is_fbo_blit && vp_it != m_vprogs.end()) {
        for (const auto& p : vp_it->second.active_uniforms) {
            uint32_t total_floats = static_cast<uint32_t>(p.comp_count) * std::max<uint32_t>(1u, p.array_size);

            if (has_skin && p.role == GxpParamRole::BoneMatrix && total_floats >= 12) {
                uint32_t stride_f = (p.comp_count == 4 && (p.array_size % 3 == 0) && (p.array_size % 4 != 0)) ? 12u : 16u;
                uint32_t num_bones = std::min<uint32_t>(64u, total_floats / stride_f);
                const float* bptr = get_ubuf_floats(m_vubufs, p.container_idx, p.res_index, num_bones * stride_f);
                if (bptr && num_bones > 0) {
                    const size_t raw_bytes = static_cast<size_t>(num_bones) * stride_f * sizeof(float);
                    if (m_prev_bones_valid && m_prev_bones_count == num_bones && m_prev_bones_stride == stride_f &&
                        std::memcmp(m_prev_bones_raw, bptr, raw_bytes) == 0) {
                        // Exact bit-for-bit match with GPU uBones[0..63]: skip transpose & glUniformMatrix4fv
                        use_skin = 1;
                        bones_dirty = false;
                    } else {
                        const uint32_t clear_to = m_bones_gl_inited ? std::max(num_bones, m_prev_bones_uploaded_n) : 64u;
                        bool any_valid = false;
                        for (uint32_t b = 0; b < num_bones; ++b) {
                            const float* bm = bptr + b * stride_f;
                            bool ok = true;
                            float bsum = 0.0f;
                            for (uint32_t k = 0; k < stride_f; ++k) {
                                float v = bm[k];
                                if (!std::isfinite(v) || std::fabs(v) > 1e5f) { ok = false; break; }
                                bsum += std::fabs(v);
                            }
                            float* dst = &bones_data[b * 16];
                            if (ok && bsum > 0.1f) {
                                if (stride_f == 16) {
                                    std::memcpy(dst, bm, 16 * sizeof(float));
                                } else {
                                    dst[0]=bm[0]; dst[4]=bm[1]; dst[8]=bm[2];   dst[12]=bm[3];
                                    dst[1]=bm[4]; dst[5]=bm[5]; dst[9]=bm[6];   dst[13]=bm[7];
                                    dst[2]=bm[8]; dst[6]=bm[9]; dst[10]=bm[10]; dst[14]=bm[11];
                                    dst[3]=0.0f;  dst[7]=0.0f;  dst[11]=0.0f;   dst[15]=1.0f;
                                }
                                any_valid = true;
                            } else {
                                std::memset(dst, 0, 16 * sizeof(float));
                                dst[0] = dst[5] = dst[10] = dst[15] = 1.0f;
                            }
                        }
                        if (any_valid) {
                            for (uint32_t b = num_bones; b < clear_to; ++b) {
                                float* dst = &bones_data[b * 16];
                                std::memset(dst, 0, 16 * sizeof(float));
                                dst[0] = dst[5] = dst[10] = dst[15] = 1.0f;
                            }
                            use_skin = 1;
                            uploaded_bones = clear_to;
                            bones_src_ptr = bptr;
                            bones_src_count = num_bones;
                            bones_src_stride = stride_f;
                            bones_dirty = true;
                        }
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
                        case GxpParamRole::UvOffset2:
                            if (std::fabs(cf[0]) < 100.0f && std::fabs(cf[1]) < 100.0f) {
                                uv_offset2[0] = cf[0];
                                uv_offset2[1] = cf[1];
                                has_uv2_xform = true;
                            }
                            break;
                        case GxpParamRole::UvScale2:
                            if (std::fabs(cf[0]) > 1e-4f && std::fabs(cf[0]) < 100.0f &&
                                std::fabs(cf[1]) > 1e-4f && std::fabs(cf[1]) < 100.0f) {
                                uv_scale2[0] = cf[0];
                                uv_scale2[1] = cf[1];
                                has_uv2_xform = true;
                            }
                            break;
                        case GxpParamRole::AlphaParam:
                            has_alpha_param = true;
                            if (cf[0] >= 0.0f && cf[0] <= 1.0f) alpha_ref = cf[0];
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

    // Determine primary, mask, break, height & shadow sampler units and material/fog/shadow colors from pre-classified fragment reflection
    uint32_t tex_unit = 0;
    int shadow_tex_unit = -1;
    int mask_tex_unit = -1;
    int break_tex_unit = -1;
    int height_tex_unit = -1;
    bool has_fp_break_param = false;
    float break_wave = 0.0f;
    float break_edge_col[3] = {1.0f, 0.502f, 0.353f};
    bool has_fog_col = false;
    if (fp_it != m_fprogs.end()) {
        bool found_sampler = false;
        for (const auto& p : fp_it->second.active_params) {
            if (p.role == GxpParamRole::ShadowSampler) {
                shadow_tex_unit = static_cast<int>(p.res_index);
            } else if (p.role == GxpParamRole::MaskSampler) {
                mask_tex_unit = static_cast<int>(p.res_index);
            } else if (p.role == GxpParamRole::BreakSampler) {
                break_tex_unit = static_cast<int>(p.res_index);
            } else if (p.role == GxpParamRole::HeightSampler) {
                height_tex_unit = static_cast<int>(p.res_index);
            } else if (p.role == GxpParamRole::PrimarySampler && !found_sampler) {
                tex_unit = p.res_index;
                found_sampler = true;
            } else if (p.role == GxpParamRole::VsParamArray && p.array_size >= 6) {
                const float* mp = get_ubuf_floats(m_fubufs, p.container_idx, p.res_index, 26);
                if (mp && std::isfinite(mp[8]) && std::isfinite(mp[21]) && std::isfinite(mp[22]) && std::isfinite(mp[23])) {
                    break_wave = mp[8];
                    if (mp[21] >= 0.0f && mp[21] <= 4.0f && mp[22] >= 0.0f && mp[22] <= 4.0f && mp[23] >= 0.0f && mp[23] <= 4.0f) {
                        break_edge_col[0] = mp[21];
                        break_edge_col[1] = mp[22];
                        break_edge_col[2] = mp[23];
                    }
                    has_fp_break_param = true;
                }
            } else if (p.category == 1 && p.comp_count == 4 && p.array_size == 1 && p.role != GxpParamRole::None) {
                const float* cf = get_ubuf_floats(m_fubufs, p.container_idx, p.res_index, 4);
                if (cf && std::isfinite(cf[0]) && std::isfinite(cf[1]) && std::isfinite(cf[2]) && std::isfinite(cf[3])) {
                    if (p.role == GxpParamRole::ColorScale) {
                        if (cf[0] >= 0.0f && cf[0] <= 4.0f && cf[1] >= 0.0f && cf[1] <= 4.0f &&
                            cf[2] >= 0.0f && cf[2] <= 4.0f && cf[3] >= 0.0f && cf[3] <= 4.0f) {
                            mat_col[0] *= cf[0]; mat_col[1] *= cf[1]; mat_col[2] *= cf[2]; mat_col[3] *= cf[3];
                        }
                    } else if (p.role == GxpParamRole::AlphaParam) {
                        has_alpha_param = true;
                        if (cf[0] >= 0.0f && cf[0] <= 1.0f) alpha_ref = cf[0];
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

    // Track CSBB/CSWB clothing break dissolve state per geometry so matching outline passes don't draw ghosts
    bool use_break_dissolve = (!is_fbo_blit && break_tex_unit >= 0 && height_tex_unit >= 0 && has_fp_break_param);
    uint64_t geom_key = (static_cast<uint64_t>(m_current_vstreams[0]) << 20)
                      ^ (static_cast<uint64_t>(index_data_va) * 0xBF58476D1CE4E5B9ULL)
                      ^ (static_cast<uint64_t>(index_count) << 32);
#if defined(__SWITCH__)
    const uint32_t break_fbo_va = use_async ? g_async_gl.guest_active_fbo_va : m_active_fbo_va;
    const uint64_t break_frame = use_async ? g_async_gl.guest_frame_count : m_frame_count;
#else
    const uint32_t break_fbo_va = m_active_fbo_va;
    const uint64_t break_frame = m_frame_count;
#endif
    bool is_shadow_fbo = (break_fbo_va == 0x5fff0000u || break_fbo_va == 0x7fff0000u);
    if (use_break_dissolve && !is_shadow_fbo) {
        m_frame_break_map[geom_key] = FrameBreakInfo{break_frame, break_wave, mesh_uv2_ymin, mesh_uv2_ymax};
    } else if (is_outline_pass && !is_fbo_blit && !is_shadow_fbo) {
        auto bit = m_frame_break_map.find(geom_key);
        if (bit != m_frame_break_map.end() && bit->second.frame == break_frame) {
            // Suppress outline while this clothing piece is invisible or mid-dissolve
            if (bit->second.wave - 0.60f < bit->second.uv2_y_max) {
                return;
            }
        }
    }

    bool is_ortho_ui = (!is_fbo_blit && use_wvp &&
                        std::fabs(wvp_mat[3]) < 1e-5f && std::fabs(wvp_mat[7]) < 1e-5f &&
                        std::fabs(wvp_mat[11]) < 1e-5f && std::fabs(wvp_mat[15] - 1.0f) < 1e-4f);
    // Apply Flash/2D UI animation m_Param[0] (xy=UV scroll offset, w=alpha) and m_Param[1] (rgb=color mul)
    // Compose UV scale/offset into GPU uniform uUvXform (enables m_mesh_cache on animated-UV 3D meshes!)
    float uv_xform[4] = {1.0f, 1.0f, 0.0f, 0.0f};
    if (is_ortho_ui && has_vs_mparam) {
        mat_col[0] *= std::clamp(vs_mparam1[0], 0.0f, 4.0f);
        mat_col[1] *= std::clamp(vs_mparam1[1], 0.0f, 4.0f);
        mat_col[2] *= std::clamp(vs_mparam1[2], 0.0f, 4.0f);
        mat_col[3] *= std::clamp(vs_mparam0[3], 0.0f, 4.0f);
        if (mat_col[3] <= 0.0001f) {
            return;
        }
        if (has_uv && (std::fabs(vs_mparam0[0]) > 1e-5f || std::fabs(vs_mparam0[1]) > 1e-5f)) {
            uv_xform[2] += vs_mparam0[0];
            uv_xform[3] += vs_mparam0[1];
        }
    }
    if (!is_fbo_blit && has_uv && has_uv_xform) {
        uv_xform[0] *= uv_scale[0];
        uv_xform[1] *= uv_scale[1];
        uv_xform[2] = uv_xform[2] * uv_scale[0] + uv_offset[0];
        uv_xform[3] = uv_xform[3] * uv_scale[1] + uv_offset[1];
    }
    if (!is_fbo_blit && has_uv && has_uv2_xform && cached_vao == 0) {
        for (auto& ov : verts) {
            ov.uv2[0] = ov.uv2[0] * uv_scale2[0] + uv_offset2[0];
            ov.uv2[1] = ov.uv2[1] * uv_scale2[1] + uv_offset2[1];
        }
    }
    // Skip completely transparent draws (faded-out UI signs/banners/overlays)
    if (!is_fbo_blit && mat_col[3] <= 0.0001f) {
        return;
    }
    bool is_3d_draw = (!is_fbo_blit && !is_screen_space && (has_normal || has_skin || (use_wvp && has_world)));
    bool use_stage_shader = (is_3d_draw && !is_ortho_ui && !use_skin && !has_alpha_param && (has_shadow_mat || has_fog_param || has_fog_col));
    bool use_cel_shader = (is_3d_draw && !use_stage_shader && !has_alpha_param && (use_skin || has_normal));

    GLuint active_prog = m_default_shader_program;
    if (use_stage_shader && m_stage_shader_program) active_prog = m_stage_shader_program;
    else if (use_cel_shader && m_cel_shader_program) active_prog = m_cel_shader_program;
#if defined(__SWITCH__)
    if (use_async) {
        if (is_fbo_blit && cached_vao == 0 && !deferred_raw_unpack) {
            float max_v = 0.0f;
            for (const auto& ov : verts) {
                if (ov.uv[1] > max_v) max_v = ov.uv[1];
            }
            if (max_v > 0.01f && max_v <= 0.55f) {
                for (auto& ov : verts) ov.uv[1] *= 2.0f;
            }
        }
        AsyncFramePacket& pkt = g_async_gl.pkts[g_async_gl.rec_idx];
        AsyncDrawData d;
        d.active_prog = active_prog;
        switch (prim_type) {
            case 0x04000000u: d.gl_prim = GL_LINES; break;
            case 0x08000000u: d.gl_prim = GL_POINTS; break;
            case 0x0C000000u: d.gl_prim = GL_TRIANGLE_STRIP; break;
            case 0x10000000u: d.gl_prim = GL_TRIANGLE_FAN; break;
            default:          d.gl_prim = GL_TRIANGLES; break;
        }
        d.index_count = index_count;
        d.is_fbo_blit = is_fbo_blit;
        d.is_screen_space = is_screen_space;
        d.is_ortho_ui = is_ortho_ui;
        d.is_3d_draw = is_3d_draw;
        d.is_outline_pass = is_outline_pass;
        d.has_uv = has_uv;
        d.has_normal = has_normal;
        d.has_skin = has_skin;
        d.use_wvp = use_wvp;
        d.use_skin = use_skin;
        d.has_shadow_mat = has_shadow_mat;
        d.has_fog_param = has_fog_param;
        d.has_fog_col = has_fog_col;
        d.has_alpha_param = has_alpha_param;
        d.use_break_dissolve = use_break_dissolve;
        d.flip_y = (g_async_gl.guest_active_fbo_va != 0) ? 1 : 0;
        d.remap_depth_3d = (g_async_gl.guest_viewport.nearz < 0.25f && g_async_gl.guest_viewport.farz > 0.75f) ? 1 : 0;
        uint32_t fp_binfo = (fp_it != m_fprogs.end()) ? fp_it->second.blend_info : 0;
        uint32_t fp_cfunc = (fp_binfo >> 8) & 0xFu;
        uint32_t fp_csrc  = (fp_binfo >> 16) & 0xFu;
        d.premul_alpha = (!is_fbo_blit && fp_cfunc != 0 && (fp_csrc == 7u || fp_csrc == 6u)) ? 1 : 0;
        d.outline_width = outline_width;
        d.alpha_ref = alpha_ref;
        d.break_wave = break_wave;
        std::memcpy(d.wvp_mat, wvp_mat, 64);
        std::memcpy(d.world_mat, world_mat, 64);
        std::memcpy(d.shadow_mat, shadow_mat, 64);
        std::memcpy(d.mat_col, mat_col, 16);
        std::memcpy(d.shadow_col, shadow_col, 16);
        std::memcpy(d.fog_col, fog_col, 16);
        std::memcpy(d.fog_param, fog_param, 16);
        std::memcpy(d.uv_xform, uv_xform, 16);
        std::memcpy(d.eye_pos, eye_pos, 12);
        std::memcpy(d.color_add, color_add, 12);
        std::memcpy(d.break_edge_col, break_edge_col, 12);

        if (active_prog == m_cel_shader_program && use_skin && bones_dirty && uploaded_bones > 0) {
            d.bones_dirty = true;
            d.uploaded_bones = uploaded_bones;
            d.bones_offset = static_cast<uint32_t>(pkt.bones_pool.size());
            pkt.bones_pool.insert(pkt.bones_pool.end(), bones_data, bones_data + static_cast<size_t>(uploaded_bones) * 16u);
            std::memcpy(m_prev_bones_raw, bones_src_ptr, static_cast<size_t>(bones_src_count) * bones_src_stride * sizeof(float));
            m_prev_bones_count = bones_src_count;
            m_prev_bones_stride = bones_src_stride;
            m_prev_bones_uploaded_n = bones_src_count;
            m_prev_bones_valid = true;
            m_bones_gl_inited = true;
        }

        d.primary_tex_va = (tex_unit < 16 && m_current_ftextures[tex_unit] != 0)
                               ? m_current_ftextures[tex_unit] : m_current_ftextures[0];
        d.mask_tex_va = (!is_fbo_blit && mask_tex_unit >= 0 && mask_tex_unit < 16)
                            ? m_current_ftextures[mask_tex_unit] : 0;
        d.shadow_tex_va = (shadow_tex_unit >= 0 && shadow_tex_unit < 16)
                              ? m_current_ftextures[shadow_tex_unit] : 0;
        d.break_tex_va = (use_break_dissolve && break_tex_unit < 16)
                             ? m_current_ftextures[break_tex_unit] : 0;
        d.height_tex_va = (use_break_dissolve && height_tex_unit < 16)
                              ? m_current_ftextures[height_tex_unit] : 0;

        d.cached_vao = cached_vao;
        if (cached_vao == 0) {
            if (deferred_raw_unpack) {
                d.raw_unpack = true;
                d.raw_has_uv2 = false;
                d.vert_count = deferred_vert_count;
                d.raw_plan_count = deferred_raw_plan_count;
                for (uint8_t pi = 0; pi < deferred_raw_plan_count; ++pi) {
                    d.raw_plans[pi] = deferred_raw_plans[pi];
                }
            } else {
                d.vert_offset = static_cast<uint32_t>(pkt.verts_pool.size());
                d.vert_count = static_cast<uint32_t>(verts.size());
                pkt.verts_pool.resize(d.vert_offset + d.vert_count);
                static_assert(sizeof(AsyncOutVert) == sizeof(OutVert), "OutVert layout mismatch");
                std::memcpy(pkt.verts_pool.data() + d.vert_offset, verts.data(), verts.size() * sizeof(OutVert));
            }

            d.idx_offset = static_cast<uint32_t>(pkt.indices_pool.size());
            pkt.indices_pool.insert(pkt.indices_pool.end(), indices.begin(), indices.end());

            d.cache_new_mesh = (mesh_cache_eligible && is_3d_draw && !is_fbo_blit && !is_screen_space && !has_uv2_xform);
            d.mesh_key = mesh_key;
            d.mesh_sig = mesh_sig;
            d.uv2_ymin = mesh_uv2_ymin;
            d.uv2_ymax = mesh_uv2_ymax;
        }

        d.depth_func = m_depth_func;
        d.depth_write = m_depth_write;
        d.cull_mode = m_cull_mode;
        d.stencil_func = m_stencil_func;
        d.stencil_sfail = m_stencil_sfail;
        d.stencil_dfail = m_stencil_dfail;
        d.stencil_dpass = m_stencil_dpass;
        d.stencil_cmask = m_stencil_cmask;
        d.stencil_wmask = m_stencil_wmask;
        d.stencil_ref = m_stencil_ref;
        d.fragment_enable = m_fragment_enable;
        d.fp_blend_info = fp_binfo;
        d.fp_native_color = (fp_it != m_fprogs.end()) ? fp_it->second.uses_native_color : false;
        d.region_clip = m_region_clip;
        d.mem_base = mem_base;

        uint32_t draw_idx = static_cast<uint32_t>(pkt.draws.size());
        pkt.draws.push_back(d);
        AsyncCmd cmd;
        cmd.type = AsyncCmdType::Draw;
        cmd.u0 = draw_idx;
        pkt.cmds.push_back(cmd);
        return;
    }
    draw_timer.enter_drw();
#endif
    if (m_gl_cache.prog != active_prog) {
        glUseProgram(active_prog);
        m_gl_cache.prog = active_prog;
    }

    auto bind_tex_cached = [&](int unit, GLuint tex_id) {
        if (m_gl_cache.bound_tex[unit] != tex_id) {
            if (m_gl_cache.active_tex != unit) {
                glActiveTexture(GL_TEXTURE0 + unit);
                m_gl_cache.active_tex = unit;
            }
            glBindTexture(GL_TEXTURE_2D, tex_id);
            m_gl_cache.bound_tex[unit] = tex_id;
        }
    };

    const GLint flip_y = (m_active_fbo_va != 0) ? 1 : 0;
    // Honor SceGxm viewport depth range: zOff=0.5, zSc=0.5 means OpenGL [-1,1] NDC Z (no remap);
    // only remap [0,1] -> [-1,1] if the game explicitly configures D3D-style zOff=0.0, zSc=1.0.
    const GLint remap_depth_3d = (m_viewport.nearz < 0.25f && m_viewport.farz > 0.75f) ? 1 : 0;
    // Detect Screen/Modulate blend modes (e.g. b=0x8457110f: ONE_MINUS_DST_COLOR, ONE_MINUS_SRC_ALPHA)
    // where Vita shaders output alpha-premultiplied RGB so transparent quad edges contribute zero color.
    uint32_t fp_binfo = (fp_it != m_fprogs.end()) ? fp_it->second.blend_info : 0;
    uint32_t fp_cfunc = (fp_binfo >> 8) & 0xFu;
    uint32_t fp_csrc  = (fp_binfo >> 16) & 0xFu;
    GLint premul_alpha = (!is_fbo_blit && fp_cfunc != 0 && (fp_csrc == 7u || fp_csrc == 6u)) ? 1 : 0;
    GLuint mask_gl = (!is_fbo_blit && mask_tex_unit >= 0 && mask_tex_unit < 16 && m_current_ftextures[mask_tex_unit] != 0)
                         ? ensure_texture_uploaded(m_current_ftextures[mask_tex_unit], mem_base)
                         : 0;
    GLint loc_has_tex = -1;
    GLint* cached_has_tex_ptr = nullptr;
    if (active_prog == m_default_shader_program) {
        auto& uc = m_def_ucache;
        if (use_wvp && (!uc.has_wvp || std::memcmp(uc.uWVP, wvp_mat, 64) != 0)) {
            glUniformMatrix4fv(m_def_loc.uWVP, 1, GL_FALSE, wvp_mat);
            std::memcpy(uc.uWVP, wvp_mat, 64);
            uc.has_wvp = true;
        }
        GLint v_ss = is_screen_space ? 1 : 0;
        if (!uc.valid || uc.uScreenSpace != v_ss) { glUniform1i(m_def_loc.uScreenSpace, v_ss); uc.uScreenSpace = v_ss; }
        if (!uc.valid || uc.uUseWVP != use_wvp) { glUniform1i(m_def_loc.uUseWVP, use_wvp); uc.uUseWVP = use_wvp; }
        GLint v_rd = (!is_screen_space && use_wvp && !is_ortho_ui) ? remap_depth_3d : 0;
        if (!uc.valid || uc.uRemapDepth != v_rd) { glUniform1i(m_def_loc.uRemapDepth, v_rd); uc.uRemapDepth = v_rd; }
        if (!uc.valid || uc.uFlipY != flip_y) { glUniform1i(m_def_loc.uFlipY, flip_y); uc.uFlipY = flip_y; }
        if (!uc.valid || std::memcmp(uc.uMatColor, mat_col, 16) != 0) {
            glUniform4fv(m_def_loc.uMatColor, 1, mat_col);
            std::memcpy(uc.uMatColor, mat_col, 16);
        }
        if (!uc.valid || std::memcmp(uc.uUvXform, uv_xform, 16) != 0) {
            glUniform4fv(m_def_loc.uUvXform, 1, uv_xform);
            std::memcpy(uc.uUvXform, uv_xform, 16);
        }
        if (!uc.valid || uc.uPremulAlpha != premul_alpha) { glUniform1i(m_def_loc.uPremulAlpha, premul_alpha); uc.uPremulAlpha = premul_alpha; }
        float v_ar = (!is_fbo_blit && has_alpha_param) ? alpha_ref : 0.0f;
        if (!uc.valid || uc.uAlphaRef != v_ar) { glUniform1f(m_def_loc.uAlphaRef, v_ar); uc.uAlphaRef = v_ar; }
        GLint v_hm = (mask_gl != 0) ? 1 : 0;
        if (mask_gl != 0) bind_tex_cached(2, mask_gl);
        if (!uc.valid || uc.uHasMaskTexture != v_hm) { glUniform1i(m_def_loc.uHasMaskTexture, v_hm); uc.uHasMaskTexture = v_hm; }
        loc_has_tex = m_def_loc.uHasTexture;
        cached_has_tex_ptr = &uc.uHasTexture;
    } else if (active_prog == m_stage_shader_program) {
        auto& uc = m_stage_ucache;
        if (use_wvp && (!uc.has_wvp || std::memcmp(uc.uWVP, wvp_mat, 64) != 0)) {
            glUniformMatrix4fv(m_stage_loc.uWVP, 1, GL_FALSE, wvp_mat);
            std::memcpy(uc.uWVP, wvp_mat, 64);
            uc.has_wvp = true;
        }
        if (!uc.valid || std::memcmp(uc.uModel, world_mat, 64) != 0) {
            glUniformMatrix4fv(m_stage_loc.uModel, 1, GL_FALSE, world_mat);
            std::memcpy(uc.uModel, world_mat, 64);
        }
        if (!uc.valid || std::memcmp(uc.uShadowMat, shadow_mat, 64) != 0) {
            glUniformMatrix4fv(m_stage_loc.uShadowMat, 1, GL_FALSE, shadow_mat);
            std::memcpy(uc.uShadowMat, shadow_mat, 64);
        }
        GLuint shadow_gl = (shadow_tex_unit >= 0 && shadow_tex_unit < 16 && m_current_ftextures[shadow_tex_unit] != 0)
                               ? ensure_texture_uploaded(m_current_ftextures[shadow_tex_unit], mem_base)
                               : 0;
        GLint v_ush = (has_shadow_mat && shadow_gl != 0) ? 1 : 0;
        if (v_ush) bind_tex_cached(1, shadow_gl);
        if (!uc.valid || uc.uUseShadow != v_ush) { glUniform1i(m_stage_loc.uUseShadow, v_ush); uc.uUseShadow = v_ush; }
        if (!uc.valid || std::memcmp(uc.uShadowColor, shadow_col, 16) != 0) {
            glUniform4fv(m_stage_loc.uShadowColor, 1, shadow_col);
            std::memcpy(uc.uShadowColor, shadow_col, 16);
        }
        GLint v_uf = (has_fog_param && has_fog_col) ? 1 : 0;
        if (!uc.valid || uc.uUseFog != v_uf) { glUniform1i(m_stage_loc.uUseFog, v_uf); uc.uUseFog = v_uf; }
        if (!uc.valid || std::memcmp(uc.uFogColor, fog_col, 16) != 0) {
            glUniform4fv(m_stage_loc.uFogColor, 1, fog_col);
            std::memcpy(uc.uFogColor, fog_col, 16);
        }
        if (!uc.valid || std::memcmp(uc.uFogParam, fog_param, 16) != 0) {
            glUniform4fv(m_stage_loc.uFogParam, 1, fog_param);
            std::memcpy(uc.uFogParam, fog_param, 16);
        }
        if (!uc.valid || std::memcmp(uc.uEyePos, eye_pos, 12) != 0) {
            glUniform3fv(m_stage_loc.uEyePos, 1, eye_pos);
            std::memcpy(uc.uEyePos, eye_pos, 12);
        }
        GLint v_at = m_depth_write ? 1 : 0;
        if (!uc.valid || uc.uAlphaTest != v_at) { glUniform1i(m_stage_loc.uAlphaTest, v_at); uc.uAlphaTest = v_at; }
        if (!uc.valid || uc.uRemapDepth != remap_depth_3d) { glUniform1i(m_stage_loc.uRemapDepth, remap_depth_3d); uc.uRemapDepth = remap_depth_3d; }
        if (!uc.valid || uc.uFlipY != flip_y) { glUniform1i(m_stage_loc.uFlipY, flip_y); uc.uFlipY = flip_y; }
        if (!uc.valid || std::memcmp(uc.uMatColor, mat_col, 16) != 0) {
            glUniform4fv(m_stage_loc.uMatColor, 1, mat_col);
            std::memcpy(uc.uMatColor, mat_col, 16);
        }
        if (!uc.valid || std::memcmp(uc.uUvXform, uv_xform, 16) != 0) {
            glUniform4fv(m_stage_loc.uUvXform, 1, uv_xform);
            std::memcpy(uc.uUvXform, uv_xform, 16);
        }
        loc_has_tex = m_stage_loc.uHasTexture;
        cached_has_tex_ptr = &uc.uHasTexture;
    } else if (active_prog == m_cel_shader_program) {
        auto& uc = m_cel_ucache;
        if (use_wvp && (!uc.has_wvp || std::memcmp(uc.uWVP, wvp_mat, 64) != 0)) {
            glUniformMatrix4fv(m_cel_loc.uWVP, 1, GL_FALSE, wvp_mat);
            std::memcpy(uc.uWVP, wvp_mat, 64);
            uc.has_wvp = true;
        }
        if (!uc.valid || std::memcmp(uc.uModel, world_mat, 64) != 0) {
            glUniformMatrix4fv(m_cel_loc.uModel, 1, GL_FALSE, world_mat);
            std::memcpy(uc.uModel, world_mat, 64);
        }
        if (!uc.valid || uc.uUseSkin != use_skin) { glUniform1i(m_cel_loc.uUseSkin, use_skin); uc.uUseSkin = use_skin; }
        GLint v_rd = (!is_ortho_ui) ? remap_depth_3d : 0;
        if (!uc.valid || uc.uRemapDepth != v_rd) { glUniform1i(m_cel_loc.uRemapDepth, v_rd); uc.uRemapDepth = v_rd; }
        float v_ow = is_outline_pass ? outline_width : 0.0f;
        if (!uc.valid || uc.uOutlineWidth != v_ow) { glUniform1f(m_cel_loc.uOutlineWidth, v_ow); uc.uOutlineWidth = v_ow; }
        if (use_skin && bones_dirty && uploaded_bones > 0) {
            glUniformMatrix4fv(m_cel_loc.uBones, static_cast<GLsizei>(uploaded_bones), GL_FALSE, bones_data);
            std::memcpy(m_prev_bones_raw, bones_src_ptr, static_cast<size_t>(bones_src_count) * bones_src_stride * sizeof(float));
            m_prev_bones_count = bones_src_count;
            m_prev_bones_stride = bones_src_stride;
            m_prev_bones_uploaded_n = bones_src_count;
            m_prev_bones_valid = true;
            m_bones_gl_inited = true;
        }
        // Never apply 3D directional/cel lighting to orthographic 2D/UI/Flash animations
        GLint v_ul = (!is_ortho_ui && has_normal) ? 1 : 0;
        if (!uc.valid || uc.uUseLighting != v_ul) { glUniform1i(m_cel_loc.uUseLighting, v_ul); uc.uUseLighting = v_ul; }
        // Skinned anime characters store outline/shadow bias in vertex color (often 0,0,0,1), not diffuse tint
        GLint v_ivc = (!is_ortho_ui && use_skin) ? 1 : 0;
        if (!uc.valid || uc.uIgnoreVertColor != v_ivc) { glUniform1i(m_cel_loc.uIgnoreVertColor, v_ivc); uc.uIgnoreVertColor = v_ivc; }
        GLint v_io = (!is_ortho_ui && is_outline_pass) ? 1 : 0;
        if (!uc.valid || uc.uIsOutline != v_io) { glUniform1i(m_cel_loc.uIsOutline, v_io); uc.uIsOutline = v_io; }
        if (!uc.valid || std::memcmp(uc.uColorAdd, color_add, 12) != 0) {
            glUniform3fv(m_cel_loc.uColorAdd, 1, color_add);
            std::memcpy(uc.uColorAdd, color_add, 12);
        }
        if (!uc.valid || std::memcmp(uc.uEyePos, eye_pos, 12) != 0) {
            glUniform3fv(m_cel_loc.uEyePos, 1, eye_pos);
            std::memcpy(uc.uEyePos, eye_pos, 12);
        }
        GLint v_at = (!is_ortho_ui && m_depth_write) ? 1 : 0;
        if (!uc.valid || uc.uAlphaTest != v_at) { glUniform1i(m_cel_loc.uAlphaTest, v_at); uc.uAlphaTest = v_at; }
        if (!uc.valid || uc.uFlipY != flip_y) { glUniform1i(m_cel_loc.uFlipY, flip_y); uc.uFlipY = flip_y; }
        if (!uc.valid || std::memcmp(uc.uMatColor, mat_col, 16) != 0) {
            glUniform4fv(m_cel_loc.uMatColor, 1, mat_col);
            std::memcpy(uc.uMatColor, mat_col, 16);
        }
        if (!uc.valid || std::memcmp(uc.uUvXform, uv_xform, 16) != 0) {
            glUniform4fv(m_cel_loc.uUvXform, 1, uv_xform);
            std::memcpy(uc.uUvXform, uv_xform, 16);
        }
        if (!uc.valid || uc.uPremulAlpha != premul_alpha) { glUniform1i(m_cel_loc.uPremulAlpha, premul_alpha); uc.uPremulAlpha = premul_alpha; }
        GLint v_hm = (mask_gl != 0) ? 1 : 0;
        if (mask_gl != 0) bind_tex_cached(2, mask_gl);
        if (!uc.valid || uc.uHasMaskTexture != v_hm) { glUniform1i(m_cel_loc.uHasMaskTexture, v_hm); uc.uHasMaskTexture = v_hm; }
        GLuint break_gl = (use_break_dissolve && break_tex_unit < 16 && m_current_ftextures[break_tex_unit] != 0)
                              ? ensure_texture_uploaded(m_current_ftextures[break_tex_unit], mem_base)
                              : 0;
        GLuint height_gl = (use_break_dissolve && height_tex_unit < 16 && m_current_ftextures[height_tex_unit] != 0)
                               ? ensure_texture_uploaded(m_current_ftextures[height_tex_unit], mem_base)
                               : 0;
        GLint v_ub = (use_break_dissolve && break_gl != 0 && height_gl != 0) ? 1 : 0;
        if (v_ub) {
            bind_tex_cached(3, break_gl);
            bind_tex_cached(4, height_gl);
            if (!uc.valid || uc.uBreakWave != break_wave) { glUniform1f(m_cel_loc.uBreakWave, break_wave); uc.uBreakWave = break_wave; }
            if (!uc.valid || std::memcmp(uc.uBreakEdgeColor, break_edge_col, 12) != 0) {
                glUniform3fv(m_cel_loc.uBreakEdgeColor, 1, break_edge_col);
                std::memcpy(uc.uBreakEdgeColor, break_edge_col, 12);
            }
        }
        if (!uc.valid || uc.uUseBreak != v_ub) { glUniform1i(m_cel_loc.uUseBreak, v_ub); uc.uUseBreak = v_ub; }
        loc_has_tex = m_cel_loc.uHasTexture;
        cached_has_tex_ptr = &uc.uHasTexture;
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
    GLint v_ht = (gl_tex != 0) ? 1 : 0;
    if (gl_tex != 0) bind_tex_cached(0, gl_tex);
    if (cached_has_tex_ptr) {
        bool uc_valid = (active_prog == m_default_shader_program) ? m_def_ucache.valid
                      : (active_prog == m_stage_shader_program)   ? m_stage_ucache.valid
                                                                  : m_cel_ucache.valid;
        if (!uc_valid || *cached_has_tex_ptr != v_ht) {
            glUniform1i(loc_has_tex, v_ht);
            *cached_has_tex_ptr = v_ht;
        }
        if (active_prog == m_default_shader_program) m_def_ucache.valid = true;
        else if (active_prog == m_stage_shader_program) m_stage_ucache.valid = true;
        else if (active_prog == m_cel_shader_program) m_cel_ucache.valid = true;
    } else {
        glUniform1i(loc_has_tex, v_ht);
    }

    GLint base_vertex = 0;
    size_t draw_ebo_off = 0;
    if (cached_vao != 0) {
        if (m_gl_cache.vao != cached_vao) {
            glBindVertexArray(cached_vao);
            m_gl_cache.vao = cached_vao;
        }
    } else if (mesh_cache_eligible && is_3d_draw && !is_fbo_blit && !is_screen_space && !has_uv2_xform) {
        // Evict stale entries if cache grows above 2048 meshes (throttled to once every 60 frames)
        static uint64_t s_last_mesh_evict_frame = 0;
        if (m_mesh_cache.size() >= 2048 && m_frame_count >= s_last_mesh_evict_frame + 60) {
            s_last_mesh_evict_frame = m_frame_count;
            for (auto it = m_mesh_cache.begin(); it != m_mesh_cache.end(); ) {
                if (m_frame_count > it->second.last_used_frame + 300) {
                    if (it->second.vao) {
                        if (m_gl_cache.vao == it->second.vao) m_gl_cache.vao = 0;
                        glDeleteVertexArrays(1, &it->second.vao);
                    }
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
            if (old_it->second.vao) {
                if (m_gl_cache.vao == old_it->second.vao) m_gl_cache.vao = 0;
                glDeleteVertexArrays(1, &old_it->second.vao);
            }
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
        entry.uv2_y_min = mesh_uv2_ymin;
        entry.uv2_y_max = mesh_uv2_ymax;
        glGenVertexArrays(1, &entry.vao);
        glGenBuffers(1, &entry.vbo);
        glGenBuffers(1, &entry.ebo);
        glBindVertexArray(entry.vao);
        m_gl_cache.vao = entry.vao;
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
        if (m_gl_cache.vao != m_default_vao) {
            glBindVertexArray(m_default_vao);
            m_gl_cache.vao = m_default_vao;
        }
        if (!s_vao_init) {
            glBindBuffer(GL_ARRAY_BUFFER, m_default_vbo);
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
        const size_t vbo_bytes = verts.size() * sizeof(OutVert);
        const size_t vbo_stride = sizeof(OutVert);
        const size_t ebo_bytes = indices.size() * sizeof(uint32_t);
        if (m_persist_ok && vbo_bytes <= m_persist_vbo_half && ebo_bytes <= m_persist_ebo_half) {
            // Zero-driver-call persistent-mapped ring upload (only 1 fence wait every ~20-30 frames!)
            if (m_persist_vbo_off + vbo_bytes > m_persist_vbo_half) {
                if (m_persist_vbo_fence[m_persist_vbo_cur_half]) {
                    glDeleteSync(m_persist_vbo_fence[m_persist_vbo_cur_half]);
                }
                m_persist_vbo_fence[m_persist_vbo_cur_half] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
                m_persist_vbo_cur_half ^= 1;
                if (m_persist_vbo_fence[m_persist_vbo_cur_half]) {
                    glClientWaitSync(m_persist_vbo_fence[m_persist_vbo_cur_half], GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ULL);
                    glDeleteSync(m_persist_vbo_fence[m_persist_vbo_cur_half]);
                    m_persist_vbo_fence[m_persist_vbo_cur_half] = nullptr;
                }
                m_persist_vbo_off = 0;
            }
            size_t abs_vbo_off = static_cast<size_t>(m_persist_vbo_cur_half) * m_persist_vbo_half + m_persist_vbo_off;
            base_vertex = static_cast<GLint>(abs_vbo_off / vbo_stride);
            std::memcpy(m_persist_vbo_ptr + abs_vbo_off, verts.data(), vbo_bytes);
            m_persist_vbo_off += vbo_bytes;

            if (m_persist_ebo_off + ebo_bytes > m_persist_ebo_half) {
                if (m_persist_ebo_fence[m_persist_ebo_cur_half]) {
                    glDeleteSync(m_persist_ebo_fence[m_persist_ebo_cur_half]);
                }
                m_persist_ebo_fence[m_persist_ebo_cur_half] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
                m_persist_ebo_cur_half ^= 1;
                if (m_persist_ebo_fence[m_persist_ebo_cur_half]) {
                    glClientWaitSync(m_persist_ebo_fence[m_persist_ebo_cur_half], GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ULL);
                    glDeleteSync(m_persist_ebo_fence[m_persist_ebo_cur_half]);
                    m_persist_ebo_fence[m_persist_ebo_cur_half] = nullptr;
                }
                m_persist_ebo_off = 0;
            }
            size_t abs_ebo_off = static_cast<size_t>(m_persist_ebo_cur_half) * m_persist_ebo_half + m_persist_ebo_off;
            draw_ebo_off = abs_ebo_off;
            std::memcpy(m_persist_ebo_ptr + abs_ebo_off, indices.data(), ebo_bytes);
            m_persist_ebo_off += ebo_bytes;
        } else {
            glBindBuffer(GL_ARRAY_BUFFER, m_default_vbo);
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
        glDisable(GL_POLYGON_OFFSET_FILL);
        glDisable(GL_BLEND);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        m_gl_cache.valid = false;
    } else {
        auto& gc = m_gl_cache;
        const bool cv = gc.valid;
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
        bool want_stencil = (m_stencil_func != 0x0E000000u || m_stencil_wmask != 0);
        if (!cv || gc.stencil_test != want_stencil) {
            if (want_stencil) glEnable(GL_STENCIL_TEST);
            else glDisable(GL_STENCIL_TEST);
            gc.stencil_test = want_stencil;
        }
        if (want_stencil) {
            GLenum sf = to_gl_stencil_func(m_stencil_func);
            GLenum sfail = to_gl_stencil_op(m_stencil_sfail);
            GLenum dfail = to_gl_stencil_op(m_stencil_dfail);
            GLenum dpass = to_gl_stencil_op(m_stencil_dpass);
            if (!cv || gc.stencil_func != sf || gc.stencil_ref != static_cast<GLint>(m_stencil_ref) || gc.stencil_cmask != static_cast<GLuint>(m_stencil_cmask)) {
                glStencilFunc(sf, m_stencil_ref, m_stencil_cmask);
                gc.stencil_func = sf; gc.stencil_ref = m_stencil_ref; gc.stencil_cmask = m_stencil_cmask;
            }
            if (!cv || gc.stencil_sfail != sfail || gc.stencil_dfail != dfail || gc.stencil_dpass != dpass) {
                glStencilOp(sfail, dfail, dpass);
                gc.stencil_sfail = sfail; gc.stencil_dfail = dfail; gc.stencil_dpass = dpass;
            }
            if (!cv || gc.stencil_wmask != static_cast<GLuint>(m_stencil_wmask)) {
                glStencilMask(m_stencil_wmask);
                gc.stencil_wmask = m_stencil_wmask;
            }
        }

        bool want_depth_test = !is_screen_space;
        bool want_depth_mask = !is_screen_space && m_depth_write;
        bool want_cull = false;
        GLenum want_cull_mode = GL_BACK;
        bool want_poly_off = false;
        if (!is_screen_space) {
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
            if (!cv || gc.depth_func != dfunc) {
                glDepthFunc(dfunc);
                gc.depth_func = dfunc;
            }
            if (is_outline_pass && !is_ortho_ui) {
                want_cull = true;
                want_cull_mode = (m_active_fbo_va != 0) ? GL_BACK : GL_FRONT;
                want_poly_off = true;
            } else if (is_3d_draw && m_cull_mode == 1) {
                want_cull = true;
                want_cull_mode = (m_active_fbo_va != 0) ? GL_FRONT : GL_BACK;
            } else if (is_3d_draw && m_cull_mode == 2) {
                want_cull = true;
                want_cull_mode = (m_active_fbo_va != 0) ? GL_BACK : GL_FRONT;
            }
        }
        if (!cv || gc.depth_test != want_depth_test) {
            if (want_depth_test) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
            gc.depth_test = want_depth_test;
        }
        if (!cv || gc.depth_mask != want_depth_mask) {
            glDepthMask(want_depth_mask ? GL_TRUE : GL_FALSE);
            gc.depth_mask = want_depth_mask;
        }
        if (!cv || gc.cull_face != want_cull) {
            if (want_cull) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
            gc.cull_face = want_cull;
        }
        if (want_cull && (!cv || gc.cull_mode != want_cull_mode)) {
            glCullFace(want_cull_mode);
            gc.cull_mode = want_cull_mode;
        }
        if (!cv || gc.poly_offset != want_poly_off) {
            if (want_poly_off) {
                glEnable(GL_POLYGON_OFFSET_FILL);
                glPolygonOffset(3.0f, 6.0f);
            } else {
                glDisable(GL_POLYGON_OFFSET_FILL);
            }
            gc.poly_offset = want_poly_off;
        }

        // Apply SceGxmBlendInfo from active fragment program
        uint32_t binfo = (fp_it != m_fprogs.end()) ? fp_it->second.blend_info : 0;
        bool fp_native_color = (fp_it != m_fprogs.end()) ? fp_it->second.uses_native_color : false;
        uint8_t want_cmask = 0x0Fu; // bits: 0=R, 1=G, 2=B, 3=A
        bool want_blend = false;
        GLenum want_eq_rgb = GL_FUNC_ADD, want_eq_a = GL_FUNC_ADD;
        GLenum want_srgb = GL_ONE, want_drgb = GL_ZERO, want_sa = GL_ONE, want_da = GL_ZERO;
        if (binfo != 0) {
            uint8_t cmask = static_cast<uint8_t>(binfo & 0xFFu);
            uint32_t cfunc = (binfo >> 8) & 0xFu;
            uint32_t afunc = (binfo >> 12) & 0xFu;
            uint32_t csrc = (binfo >> 16) & 0xFu;
            uint32_t cdst = (binfo >> 20) & 0xFu;
            uint32_t asrc = (binfo >> 24) & 0xFu;
            uint32_t adst = (binfo >> 28) & 0xFu;
            if (cmask != 0) {
                want_cmask = ((cmask & 0x02u) ? 1u : 0u) | ((cmask & 0x04u) ? 2u : 0u) |
                             ((cmask & 0x08u) ? 4u : 0u) | ((cmask & 0x01u) ? 8u : 0u);
            }
            if (cfunc != 0 || afunc != 0) {
                want_blend = true;
                want_eq_rgb = to_gl_blend_func(cfunc);
                want_eq_a   = to_gl_blend_func(afunc);
                want_srgb   = cfunc ? to_gl_blend_factor(csrc) : GL_ONE;
                want_drgb   = cfunc ? to_gl_blend_factor(cdst) : GL_ZERO;
                want_sa     = afunc ? to_gl_blend_factor(asrc) : GL_ONE;
                want_da     = afunc ? to_gl_blend_factor(adst) : GL_ZERO;
            } else if (fp_native_color) {
                want_blend = true;
                want_srgb = GL_SRC_ALPHA; want_drgb = GL_ONE_MINUS_SRC_ALPHA;
                want_sa   = GL_SRC_ALPHA; want_da   = GL_ONE_MINUS_SRC_ALPHA;
            }
        } else if (!is_3d_draw) {
            want_blend = true;
            want_srgb = GL_SRC_ALPHA; want_drgb = GL_ONE_MINUS_SRC_ALPHA;
            want_sa   = GL_SRC_ALPHA; want_da   = GL_ONE_MINUS_SRC_ALPHA;
        }
        if (!m_fragment_enable) want_cmask = 0;

        if (!cv || gc.color_mask != want_cmask) {
            glColorMask((want_cmask & 1u) != 0, (want_cmask & 2u) != 0, (want_cmask & 4u) != 0, (want_cmask & 8u) != 0);
            gc.color_mask = want_cmask;
        }
        if (!cv || gc.blend != want_blend) {
            if (want_blend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
            gc.blend = want_blend;
        }
        if (want_blend) {
            if (!cv || gc.blend_eq_rgb != want_eq_rgb || gc.blend_eq_a != want_eq_a) {
                glBlendEquationSeparate(want_eq_rgb, want_eq_a);
                gc.blend_eq_rgb = want_eq_rgb; gc.blend_eq_a = want_eq_a;
            }
            if (!cv || gc.blend_srgb != want_srgb || gc.blend_drgb != want_drgb || gc.blend_sa != want_sa || gc.blend_da != want_da) {
                glBlendFuncSeparate(want_srgb, want_drgb, want_sa, want_da);
                gc.blend_srgb = want_srgb; gc.blend_drgb = want_drgb; gc.blend_sa = want_sa; gc.blend_da = want_da;
            }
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
        bool want_scissor = false;
        GLint gl_sx = 0, gl_sy = 0;
        GLsizei gl_sw = 0, gl_sh = 0;
        if (m_region_clip.x_max > m_region_clip.x_min && m_region_clip.y_max > m_region_clip.y_min &&
            (m_region_clip.x_min > 0 || m_region_clip.y_min > 0 ||
             m_region_clip.x_max < target_w || m_region_clip.y_max < target_h)) {
            uint32_t sx = std::min(m_region_clip.x_min, target_w);
            uint32_t sy_top = std::min(m_region_clip.y_min, target_h);
            uint32_t sw = std::min(m_region_clip.x_max, target_w) - sx;
            uint32_t sh = std::min(m_region_clip.y_max, target_h) - sy_top;
            if (sw > 0 && sh > 0) {
                want_scissor = true;
                gl_sx = static_cast<GLint>(sx * sc_x + 0.5f);
                gl_sy = (m_active_fbo_va != 0)
                            ? static_cast<GLint>(sy_top * sc_y + 0.5f)
                            : static_cast<GLint>((target_h - (sy_top + sh)) * sc_y + 0.5f);
                gl_sw = static_cast<GLsizei>(sw * sc_x + 0.5f);
                gl_sh = static_cast<GLsizei>(sh * sc_y + 0.5f);
            }
        }
        if (!cv || gc.scissor != want_scissor) {
            if (want_scissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
            gc.scissor = want_scissor;
        }
        if (want_scissor && (!cv || gc.scissor_x != gl_sx || gc.scissor_y != gl_sy || gc.scissor_w != gl_sw || gc.scissor_h != gl_sh)) {
            glScissor(gl_sx, gl_sy, gl_sw, gl_sh);
            gc.scissor_x = gl_sx; gc.scissor_y = gl_sy; gc.scissor_w = gl_sw; gc.scissor_h = gl_sh;
        }
        gc.valid = true;
    }

    glDrawElementsBaseVertex(gl_prim, static_cast<GLsizei>(index_count), GL_UNSIGNED_INT,
                             reinterpret_cast<const void*>(draw_ebo_off), base_vertex);

    if (m_active_fbo_va == 0 && is_fbo_blit) {
        m_drew_to_default_fb = true;
    }
}

void GPURenderer::begin_scene(uint32_t color_data_va, uint32_t width, uint32_t height, bool is_depth_only) {
#if defined(__SWITCH__)
    if (g_async_gl.running.load(std::memory_order_acquire) && !g_async_gl.is_worker()) {
        if (color_data_va >= 0x10000 && width > 0 && height > 0) {
            g_async_gl.guest_active_fbo_va = color_data_va;
            g_async_gl.guest_known_fbos.insert(color_data_va);
        } else {
            g_async_gl.guest_active_fbo_va = 0;
        }
        m_fragment_enable = true;
        m_stencil_func = 0x0E000000u;
        m_stencil_wmask = 0;
        std::memset(m_current_ftextures, 0, sizeof(m_current_ftextures));
        AsyncCmd cmd;
        cmd.type = AsyncCmdType::BeginScene;
        cmd.u0 = color_data_va; cmd.u1 = width; cmd.u2 = height; cmd.b0 = is_depth_only;
        g_async_gl.pkts[g_async_gl.rec_idx].cmds.push_back(cmd);
        return;
    }
    auto t_misc0 = std::chrono::steady_clock::now();
    struct MiscTimer {
        std::chrono::steady_clock::time_point t0;
        ~MiscTimer() {
            g_perf_misc_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        }
    } misc_timer{t_misc0};
#endif
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_initialized) return;
    make_gl_current_unlocked();
    m_gl_cache.invalidate();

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
#if defined(__SWITCH__)
    if (!g_async_gl.is_worker()) {
        m_fragment_enable = true;
        m_stencil_func = 0x0E000000u;
        m_stencil_wmask = 0;
        std::memset(m_current_ftextures, 0, sizeof(m_current_ftextures));
    }
#else
    m_fragment_enable = true;
    m_stencil_func = 0x0E000000u;
    m_stencil_wmask = 0;
#endif
    if (!g_cleared_fbos_this_frame.count(m_active_fbo_va)) {
        glDepthMask(GL_TRUE);
        glStencilMask(0xFF);
        glClearDepth(1.0);
        glClearStencil(0);
        glClearColor(0.05f, 0.06f, 0.10f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        g_cleared_fbos_this_frame.insert(m_active_fbo_va);
    }
#if !defined(__SWITCH__)
    std::memset(m_current_ftextures, 0, sizeof(m_current_ftextures));
#endif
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
    make_gl_current_unlocked();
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
#if defined(__SWITCH__)
    if (g_async_gl.running.load(std::memory_order_acquire) && !g_async_gl.is_worker()) {
        g_async_gl.guest_active_fbo_va = 0;
        AsyncCmd cmd;
        cmd.type = AsyncCmdType::EndScene;
        g_async_gl.pkts[g_async_gl.rec_idx].cmds.push_back(cmd);
        return;
    }
    auto t_misc0 = std::chrono::steady_clock::now();
    struct MiscTimer {
        std::chrono::steady_clock::time_point t0;
        ~MiscTimer() {
            g_perf_misc_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        }
    } misc_timer{t_misc0};
#endif
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_initialized) return;
    make_gl_current_unlocked();
    resolve_active_msaa_unlocked();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    m_active_fbo_va = 0;
    m_gl_cache.invalidate();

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

    if (m_draws_this_frame >= 10 && !m_title_reached.load(std::memory_order_relaxed)) {
        m_title_reached.store(true, std::memory_order_release);
    }
    m_draws_this_frame = 0;
    m_drew_real_tex_this_frame = false;
}

void GPURenderer::swap_buffers() {
#if defined(__SWITCH__)
    if (g_async_gl.running.load(std::memory_order_acquire) && !g_async_gl.is_worker()) {
        if (g_async_gl.guest_draws_frame >= 10 && !m_title_reached.load(std::memory_order_relaxed)) {
            m_title_reached.store(true, std::memory_order_release);
        }
        g_async_gl.perf_vtx_ns.fetch_add(armTicksToNs(g_async_gl.guest_vtx_ticks), std::memory_order_relaxed);
        g_async_gl.perf_unif_ns.fetch_add(armTicksToNs(g_async_gl.guest_unif_ticks), std::memory_order_relaxed);
        g_async_gl.perf_draws_accum.fetch_add(g_async_gl.guest_draws_frame, std::memory_order_relaxed);
        g_async_gl.guest_vtx_ticks = 0;
        g_async_gl.guest_unif_ticks = 0;
        g_async_gl.guest_draws_frame = 0;
        AsyncCmd cmd;
        cmd.type = AsyncCmdType::SwapBuffers;
        g_async_gl.pkts[g_async_gl.rec_idx].cmds.push_back(cmd);
        if (!m_frame_break_map.empty()) m_frame_break_map.clear();
        g_async_gl.guest_frame_count++;
        if (g_photo_mode.active.load(std::memory_order_acquire)) {
            {
                std::unique_lock<std::mutex> lk(g_async_gl.mtx);
                g_async_gl.photo_ready = false;
                g_async_gl.cv_done.wait(lk, []() {
                    return (g_async_gl.submit_idx < 0 && !g_async_gl.photo_busy) || g_async_gl.stop;
                });
                if (g_async_gl.stop) return;
                g_async_gl.photo_pkt = g_async_gl.pkts[g_async_gl.rec_idx];
                g_async_gl.photo_ready = true;
            }
            g_async_gl.cv_worker.notify_one();
            while (g_photo_mode.active.load(std::memory_order_acquire) && !g_async_gl.stop) {
                pump_events();
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
            }
            {
                std::unique_lock<std::mutex> lk(g_async_gl.mtx);
                g_async_gl.cv_done.wait(lk, []() {
                    return !g_async_gl.photo_ready || g_async_gl.stop;
                });
                if (g_async_gl.stop) return;
            }
        }
        {
            std::unique_lock<std::mutex> lk(g_async_gl.mtx);
            g_async_gl.cv_done.wait(lk, []() {
                return g_async_gl.submit_idx < 0 || g_async_gl.stop;
            });
            if (g_async_gl.stop) return;
            g_async_gl.submit_idx = g_async_gl.rec_idx;
            g_async_gl.rec_idx ^= 1;
            g_async_gl.pkts[g_async_gl.rec_idx].clear();
        }
        g_async_gl.cv_worker.notify_one();
        return;
    }
#endif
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
#if defined(__SWITCH__)
        if (!m_initialized || m_egl_display == EGL_NO_DISPLAY || m_egl_surface == EGL_NO_SURFACE) return;
#else
        if (!m_initialized || !m_window) return;
#endif
        make_gl_current_unlocked();
        if (m_swap_interval_dirty.exchange(false, std::memory_order_acq_rel)) {
#if defined(__SWITCH__)
            eglSwapInterval(m_egl_display, (fps_cap == 60 && use_vsync) ? 1 : 0);
#else
            if (fps_cap == 60 && use_vsync) {
                if (SDL_GL_SetSwapInterval(-1) != 0) SDL_GL_SetSwapInterval(1);
            } else {
                SDL_GL_SetSwapInterval(0);
            }
#endif
        }

#if defined(__SWITCH__)
        auto t_pre_swap0 = std::chrono::steady_clock::now();
#endif
        int dw = 960, dh = 544;
        get_drawable_size_unlocked(dw, dh);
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
#if defined(__SWITCH__)
            if (g_photo_mode.active.load(std::memory_order_acquire)) {
                bool do_cap = false;
                OverlayMenu::PhotoHudState hud_st;
                {
                    std::lock_guard<std::mutex> plk(g_photo_mode.mtx);
                    do_cap = g_photo_mode.capture_req;
                    g_photo_mode.capture_req = false;
                    hud_st.fov_scale = g_photo_mode.fov_scale;
                    hud_st.roll_deg = g_photo_mode.roll * (180.0f / 3.14159265f);
                    hud_st.filter_mode = g_photo_mode.filter_mode;
                    hud_st.blur_level = g_photo_mode.blur_level;
                    hud_st.focus_level = g_photo_mode.focus_level;
                    hud_st.hide_hud = g_photo_mode.hide_hud;
                    hud_st.show_help = g_photo_mode.show_help;
                    hud_st.selected_row = g_photo_mode.menu_sel;
                    hud_st.flash_alpha = g_photo_mode.flash_alpha;
                    if (g_photo_mode.toast_frames > 0) hud_st.toast_msg = g_photo_mode.toast_msg;
                }
                if (hud_st.filter_mode != 0 || hud_st.blur_level != 0) {
                    GLuint depth_fbo = 0;
                    int depth_w = dw, depth_h = dh;
                    bool depth_flip = false;
                    if (!m_drew_to_default_fb && m_last_rendered_fbo_va != 0 && m_fbos.count(m_last_rendered_fbo_va)) {
                        const auto& fbo_st = m_fbos[m_last_rendered_fbo_va];
                        depth_fbo = fbo_st.fbo;
                        depth_w = static_cast<int>(fbo_st.gl_width ? fbo_st.gl_width : fbo_st.width);
                        depth_h = static_cast<int>(fbo_st.gl_height ? fbo_st.gl_height : fbo_st.height);
                        depth_flip = true;
                    }
                    g_photo_post.apply(m_aa_quad_vao, dw, dh, depth_fbo, depth_w, depth_h, depth_flip,
                                       hud_st.filter_mode, hud_st.blur_level, hud_st.focus_level);
                }
                if (do_cap) {
                    glFinish();
                    glBindFramebuffer(GL_FRAMEBUFFER, 0);
                    std::vector<uint8_t> px(static_cast<size_t>(dw) * static_cast<size_t>(dh) * 4u);
                    std::vector<uint8_t> flipped(static_cast<size_t>(dw) * static_cast<size_t>(dh) * 4u);
                    glPixelStorei(GL_PACK_ALIGNMENT, 1);
                    glReadPixels(0, 0, dw, dh, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
                    for (int y = 0; y < dh; ++y) {
                        std::memcpy(flipped.data() + static_cast<size_t>(y) * dw * 4u,
                                    px.data() + static_cast<size_t>(dh - 1 - y) * dw * 4u,
                                    static_cast<size_t>(dw) * 4u);
                    }
                    std::string photo_path;
                    {
                        std::lock_guard<std::mutex> plk(g_photo_mode.mtx);
                        std::error_code ec;
                        char buf[64];
                        for (uint32_t tries = 0; tries < 9999u; ++tries) {
                            std::snprintf(buf, sizeof(buf), "photos/photo_%04u.bmp", g_photo_mode.photo_seq);
                            if (!std::filesystem::exists(buf, ec)) break;
                            ++g_photo_mode.photo_seq;
                        }
                        photo_path = buf;
                        ++g_photo_mode.photo_seq;
                    }
                    save_rgba_bmp(photo_path, flipped.data(), static_cast<uint32_t>(dw), static_cast<uint32_t>(dh));
                    {
                        std::lock_guard<std::mutex> plk(g_photo_mode.mtx);
                        g_photo_mode.flash_alpha = 0.80f;
                        g_photo_mode.toast_frames = 120;
                        g_photo_mode.toast_msg = "Photo enregistree : " + photo_path;
                        hud_st.flash_alpha = g_photo_mode.flash_alpha;
                        hud_st.toast_msg = g_photo_mode.toast_msg;
                    }
                }
                {
                    std::lock_guard<std::mutex> olk(m_overlay_mtx);
                    m_overlay.render_photo_hud(dw, dh, hud_st);
                }
                {
                    std::lock_guard<std::mutex> plk(g_photo_mode.mtx);
                    if (g_photo_mode.flash_alpha > 0.0f) {
                        g_photo_mode.flash_alpha = std::max(0.0f, g_photo_mode.flash_alpha - 0.08f);
                    }
                    if (g_photo_mode.toast_frames > 0) {
                        --g_photo_mode.toast_frames;
                    }
                }
            } else
#endif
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
        }
        m_drew_to_default_fb = false;
        m_gl_cache.invalidate();
        g_cleared_fbos_this_frame.clear();
#if defined(__SWITCH__)
        if (!g_async_gl.is_worker()) {
            if (!m_frame_break_map.empty()) m_frame_break_map.clear();
        }
#else
        if (!m_frame_break_map.empty()) m_frame_break_map.clear();
#endif
#if defined(__SWITCH__)
        auto t_swap0 = std::chrono::steady_clock::now();
        g_perf_misc_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t_swap0 - t_pre_swap0).count());
        eglSwapBuffers(m_egl_display, m_egl_surface);
        auto t_swap1 = std::chrono::steady_clock::now();
        m_perf_swap_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t_swap1 - t_swap0).count());
#else
        SDL_GL_SwapWindow(m_window);
#endif

        // Count real presented frames (not per-FBO end_scene passes) for accurate FPS reporting
        m_frame_count++;
        auto now = std::chrono::steady_clock::now();
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_last_stat_time).count();
        if (elapsed_ms >= 1000) {
            uint64_t df = m_frame_count - m_last_stat_frame;
            m_current_fps = static_cast<uint32_t>((df * 1000 + elapsed_ms / 2) / elapsed_ms);
            m_last_stat_frame = m_frame_count;
#if defined(__SWITCH__)
            if (df > 0) {
                float total_ms = static_cast<float>(elapsed_ms) / static_cast<float>(df);
                float misc_ms = (static_cast<float>(g_perf_misc_ns) * 1e-6f) / static_cast<float>(df);
                float swap_ms = (static_cast<float>(m_perf_swap_ns) * 1e-6f) / static_cast<float>(df);
                float drw_ms = (static_cast<float>(m_perf_drw_ns) * 1e-6f) / static_cast<float>(df);
                float vtx_ms = 0.0f, unif_ms = 0.0f, gl_ms = 0.0f, cpu_ms = 0.0f;
                uint32_t avg_draws = 0;
                if (g_async_gl.is_worker()) {
                    vtx_ms = (static_cast<float>(g_async_gl.perf_vtx_ns.exchange(0, std::memory_order_relaxed)) * 1e-6f) / static_cast<float>(df);
                    unif_ms = (static_cast<float>(g_async_gl.perf_unif_ns.exchange(0, std::memory_order_relaxed)) * 1e-6f) / static_cast<float>(df);
                    avg_draws = static_cast<uint32_t>(g_async_gl.perf_draws_accum.exchange(0, std::memory_order_relaxed) / df);
                    gl_ms = drw_ms + misc_ms; // Core 2 parallel GL time
                    cpu_ms = std::max(0.0f, total_ms - vtx_ms - unif_ms); // Guest Core 0 CPU time
                } else {
                    gl_ms = (static_cast<float>(m_perf_gl_ns) * 1e-6f) / static_cast<float>(df);
                    vtx_ms = (static_cast<float>(m_perf_vtx_ns) * 1e-6f) / static_cast<float>(df);
                    unif_ms = (static_cast<float>(m_perf_unif_ns) * 1e-6f) / static_cast<float>(df);
                    avg_draws = static_cast<uint32_t>(m_perf_draws_accum / df);
                    cpu_ms = std::max(0.0f, total_ms - gl_ms - misc_ms - swap_ms);
                }
                std::lock_guard<std::mutex> olk(m_overlay_mtx);
                m_overlay.set_perf_breakdown(cpu_ms, gl_ms, swap_ms, avg_draws, vtx_ms, unif_ms, drw_ms, misc_ms);
            }
            m_perf_gl_ns = 0;
            g_perf_misc_ns = 0;
            g_perf_tex_ns = 0;
            g_perf_tex_uploads = 0;
            g_perf_unpack_ns = 0;
            g_perf_sync_ns = 0;
            g_perf_dyn_verts = 0;
            g_perf_cached_draws = 0;
            g_perf_blit_ns = 0;
            g_perf_newm_ns = 0;
            g_perf_gldraw_ns = 0;
            m_perf_swap_ns = 0;
            m_perf_vtx_ns = 0;
            m_perf_unif_ns = 0;
            m_perf_drw_ns = 0;
            m_perf_draws_accum = 0;
#endif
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
