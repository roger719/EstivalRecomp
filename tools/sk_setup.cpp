#define GL_GLEXT_PROTOTYPES
#include <SDL2/SDL.h>
#include <SDL2/SDL_opengl.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

// Compact 8x8 ASCII bitmap font (32..126)
static const uint8_t kFont8x8[95][8] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // ' '
    {0x18,0x3C,0x3C,0x18,0x18,0x00,0x18,0x00}, // '!'
    {0x36,0x36,0x00,0x00,0x00,0x00,0x00,0x00}, // '"'
    {0x36,0x36,0x7F,0x36,0x7F,0x36,0x36,0x00}, // '#'
    {0x0C,0x3E,0x03,0x1E,0x30,0x1F,0x0C,0x00}, // '$'
    {0x00,0x63,0x33,0x18,0x0C,0x66,0x63,0x00}, // '%'
    {0x1C,0x36,0x1C,0x6E,0x3B,0x33,0x6E,0x00}, // '&'
    {0x06,0x06,0x03,0x00,0x00,0x00,0x00,0x00}, // '\''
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
    {0x03,0x06,0x0C,0x18,0x30,0x60,0x40,0x00}, // '\\'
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

struct QuadVert { float x, y, u, v, r, g, b, a; };

struct UiRenderer {
    GLuint prog = 0, vao = 0, vbo = 0, font_tex = 0;
    GLint loc_screen = -1, loc_use_tex = -1, loc_tex = -1;
    std::vector<QuadVert> solid, text;

    void init() {
        const char* vs = R"(
            #version 330 core
            layout(location=0) in vec2 aPos;
            layout(location=1) in vec2 aUV;
            layout(location=2) in vec4 aCol;
            out vec2 vUV; out vec4 vCol;
            uniform vec2 uScreen;
            void main() {
                vec2 ndc = (aPos / uScreen) * 2.0 - 1.0;
                ndc.y = -ndc.y;
                gl_Position = vec4(ndc, 0.0, 1.0);
                vUV = aUV; vCol = aCol;
            }
        )";
        const char* fs = R"(
            #version 330 core
            in vec2 vUV; in vec4 vCol;
            out vec4 FragColor;
            uniform int uUseTex; uniform sampler2D uTex;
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
        auto comp = [](GLenum t, const char* s) {
            GLuint sh = glCreateShader(t);
            glShaderSource(sh, 1, &s, nullptr);
            glCompileShader(sh);
            return sh;
        };
        GLuint v = comp(GL_VERTEX_SHADER, vs), f = comp(GL_FRAGMENT_SHADER, fs);
        prog = glCreateProgram();
        glAttachShader(prog, v); glAttachShader(prog, f); glLinkProgram(prog);
        glDeleteShader(v); glDeleteShader(f);
        loc_screen  = glGetUniformLocation(prog, "uScreen");
        loc_use_tex = glGetUniformLocation(prog, "uUseTex");
        loc_tex     = glGetUniformLocation(prog, "uTex");

        glGenVertexArrays(1, &vao); glGenBuffers(1, &vbo);
        glBindVertexArray(vao); glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(QuadVert), (void*)offsetof(QuadVert, x));
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(QuadVert), (void*)offsetof(QuadVert, u));
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(QuadVert), (void*)offsetof(QuadVert, r));
        glEnableVertexAttribArray(2);

        std::vector<uint8_t> atlas(128 * 64 * 4, 0);
        for (int g = 0; g < 95; ++g) {
            int gx = (g % 16) * 8, gy = (g / 16) * 8;
            for (int r = 0; r < 8; ++r)
                for (int c = 0; c < 8; ++c)
                    if (kFont8x8[g][r] & (1u << c)) {
                        size_t idx = ((gy + r) * 128 + (gx + c)) * 4;
                        atlas[idx] = atlas[idx+1] = atlas[idx+2] = atlas[idx+3] = 255;
                    }
        }
        glGenTextures(1, &font_tex);
        glBindTexture(GL_TEXTURE_2D, font_tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 128, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, atlas.data());
    }

    void rect(float x, float y, float w, float h, float r, float g, float b, float a) {
        QuadVert v0{x, y, 0, 0, r, g, b, a}, v1{x+w, y, 0, 0, r, g, b, a},
                 v2{x+w, y+h, 0, 0, r, g, b, a}, v3{x, y+h, 0, 0, r, g, b, a};
        solid.insert(solid.end(), {v0, v1, v2, v0, v2, v3});
    }

    void draw_text(float x, float y, float sc, const std::string& s, float r, float g, float b, float a = 1.0f) {
        float cx = x, gw = 8.0f * sc, gh = 8.0f * sc;
        for (unsigned char ch : s) {
            if (ch < 32 || ch > 126) ch = '?';
            int gi = ch - 32;
            float u0 = (gi % 16) * 8.0f / 128.0f, v0 = (gi / 16) * 8.0f / 64.0f;
            float u1 = u0 + 8.0f / 128.0f, v1 = v0 + 8.0f / 64.0f;
            QuadVert q0{cx, y, u0, v0, r, g, b, a}, q1{cx+gw, y, u1, v0, r, g, b, a},
                     q2{cx+gw, y+gh, u1, v1, r, g, b, a}, q3{cx, y+gh, u0, v1, r, g, b, a};
            text.insert(text.end(), {q0, q1, q2, q0, q2, q3});
            cx += gw;
        }
    }

    void flush(int w, int h) {
        glViewport(0, 0, w, h);
        glClearColor(0.05f, 0.07f, 0.12f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glUseProgram(prog);
        glUniform2f(loc_screen, static_cast<float>(w), static_cast<float>(h));
        glBindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        if (!solid.empty()) {
            glUniform1i(loc_use_tex, 0);
            glBufferData(GL_ARRAY_BUFFER, solid.size() * sizeof(QuadVert), solid.data(), GL_STREAM_DRAW);
            glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(solid.size()));
        }
        if (!text.empty()) {
            glUniform1i(loc_use_tex, 1);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, font_tex);
            glUniform1i(loc_tex, 0);
            glBufferData(GL_ARRAY_BUFFER, text.size() * sizeof(QuadVert), text.data(), GL_STREAM_DRAW);
            glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(text.size()));
        }
        solid.clear();
        text.clear();
    }
};

struct AppState {
    std::mutex mtx;
    std::string game_dir;
    std::string eboot_file;
    bool dir_valid = false;
    std::string validation_msg = "Glissez-deposez votre dossier du jeu PS Vita dechiffre ici, ou cliquez sur [1].";
    std::atomic<bool> busy{false};
    std::atomic<bool> done_ok{false};
    std::atomic<float> progress{0.0f};
    std::string step_label = "En attente des fichiers du jeu...";
    std::deque<std::string> logs;

    void add_log(const std::string& line) {
        std::string clean;
        for (char c : line) {
            if (c >= 32 && c <= 126) clean.push_back(c);
        }
        if (clean.empty()) return;
        std::lock_guard<std::mutex> lk(mtx);
        logs.push_back(clean);
        while (logs.size() > 14) logs.pop_front();
        std::cout << clean << "\n";
    }
};

static std::string shell_escape(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return out;
}

static bool validate_game_dir(const std::string& raw_path, AppState& st) {
    std::error_code ec;
    fs::path p(raw_path);
    if (fs::is_regular_file(p, ec)) {
        p = p.parent_path();
    }
    if (!fs::is_directory(p, ec)) {
        std::lock_guard<std::mutex> lk(st.mtx);
        st.dir_valid = false;
        st.validation_msg = "Chemin invalide : dossier introuvable.";
        return false;
    }

    // Look for eboot.bin or eboot.elf (case-insensitive)
    fs::path eboot;
    for (const char* cand : {"eboot.bin", "EBOOT.BIN", "eboot.elf", "eboot.bin.elf"}) {
        if (fs::is_regular_file(p / cand, ec)) {
            eboot = p / cand;
            break;
        }
    }
    bool has_assets = fs::is_directory(p / "sound", ec) || fs::is_directory(p / "Movie", ec) ||
                      fs::is_directory(p / "Sound", ec) || fs::is_directory(p / "data", ec);

    std::lock_guard<std::mutex> lk(st.mtx);
    st.game_dir = fs::weakly_canonical(p, ec).string();
    if (eboot.empty()) {
        st.dir_valid = false;
        st.eboot_file.clear();
        st.validation_msg = "eboot.bin / eboot.elf introuvable dans ce dossier.";
        return false;
    }
    st.eboot_file = fs::weakly_canonical(eboot, ec).string();
    st.dir_valid = true;
    st.validation_msg = has_assets
        ? ("Valide ! eboot trouve (" + eboot.filename().string() + ") + dossiers d'assets detectes.")
        : ("eboot trouve (" + eboot.filename().string() + "). Verifiez que sound/ et Movie/ sont presents.");
    return true;
}

static int run_piped_cmd(const std::string& cmd, AppState& st, float prog_base, float prog_span, bool parse_cmake_pct) {
    FILE* pipe = popen((cmd + " 2>&1").c_str(), "r");
    if (!pipe) return -1;
    char buf[512];
    while (fgets(buf, sizeof(buf), pipe)) {
        std::string line(buf);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
        if (!line.empty()) {
            st.add_log(line);
            if (parse_cmake_pct && line.size() >= 6 && line[0] == '[') {
                size_t pct_pos = line.find('%');
                if (pct_pos != std::string::npos && pct_pos <= 5) {
                    int pct = std::atoi(line.substr(1, pct_pos - 1).c_str());
                    if (pct >= 0 && pct <= 100) {
                        st.progress.store(prog_base + prog_span * (pct / 100.0f));
                    }
                }
            }
        }
    }
    int status = pclose(pipe);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static bool run_recomp_pipeline(AppState& st) {
    st.busy.store(true);
    st.done_ok.store(false);
    st.progress.store(0.02f);

    std::string gdir, eboot;
    {
        std::lock_guard<std::mutex> lk(st.mtx);
        gdir = st.game_dir;
        eboot = st.eboot_file;
    }

    auto set_step = [&](const std::string& s, float p) {
        {
            std::lock_guard<std::mutex> lk(st.mtx);
            st.step_label = s;
        }
        st.progress.store(p);
        st.add_log("=== " + s + " ===");
    };

    // Step 0: Link game_data/decrypted -> user game_dir (without copying GBs)
    std::error_code ec;
    fs::create_directories("game_data/elfs", ec);
    fs::path link_path = fs::path("game_data") / "decrypted";
    fs::path target_canon = fs::weakly_canonical(gdir, ec);
    fs::path link_canon = fs::weakly_canonical(link_path, ec);
    if (target_canon != link_canon) {
        if (fs::is_symlink(link_path, ec)) {
            fs::remove(link_path, ec);
        }
        if (!fs::exists(link_path, ec)) {
            fs::create_directory_symlink(target_canon, link_path, ec);
            if (ec) {
                st.add_log("[-] Impossible de creer le lien game_data/decrypted : " + ec.message());
                st.busy.store(false);
                return false;
            }
            st.add_log("[+] Lien cree : game_data/decrypted -> " + target_canon.string());
        }
    }

    // Step 1: vita_inspect
    set_step("Etape 1/4 : Analyse et relocation de eboot.bin (vita_inspect)...", 0.08f);
    int rc = run_piped_cmd("./build/vita_inspect " + shell_escape(eboot), st, 0.08f, 0.10f, false);
    if (rc != 0) {
        set_step("Echec Etape 1 (vita_inspect). Verifiez que votre dump est dechiffre.", 0.08f);
        st.busy.store(false);
        return false;
    }

    // Step 2: lifter_generator
    set_step("Etape 2/4 : Recompilation statique ARM/Thumb-2 -> C++20 (lifter_generator)...", 0.20f);
    rc = run_piped_cmd("./build/lifter_generator game_data/elfs/eboot_relocated.elf game_data/elfs/eboot_metadata.json",
                       st, 0.20f, 0.20f, false);
    if (rc != 0) {
        set_step("Echec Etape 2 (lifter_generator).", 0.20f);
        st.busy.store(false);
        return false;
    }

    // Step 3: CMake configure (so sk_recomp target is registered now that generated/ exists)
    set_step("Etape 3/4 : Configuration CMake...", 0.42f);
    rc = run_piped_cmd("cmake -B build", st, 0.42f, 0.08f, false);
    if (rc != 0) {
        set_step("Echec Etape 3 (cmake -B build).", 0.42f);
        st.busy.store(false);
        return false;
    }

    // Step 4: Build sk_recomp with safe 4 GB memory limit & -j 1
    set_step("Etape 4/4 : Compilation de sk_recomp (patientez 2-5 min)...", 0.50f);
    rc = run_piped_cmd("bash -c 'ulimit -S -v 4194304 && cmake --build build --target sk_recomp -j 1'",
                       st, 0.50f, 0.50f, true);
    if (rc != 0) {
        set_step("Echec Etape 4 (compilation sk_recomp).", 0.50f);
        st.busy.store(false);
        return false;
    }

    set_step("Recompilation terminee ! Vous pouvez lancer le jeu !", 1.0f);
    st.done_ok.store(true);
    st.busy.store(false);
    return true;
}

static std::string open_folder_dialog() {
    auto try_cmd = [](const char* cmd) -> std::string {
        FILE* p = popen(cmd, "r");
        if (!p) return "";
        char buf[1024] = {};
        std::string res;
        if (fgets(buf, sizeof(buf), p)) res = buf;
        int st = pclose(p);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) return "";
        while (!res.empty() && (res.back() == '\n' || res.back() == '\r')) res.pop_back();
        return res;
    };
    std::string r = try_cmd("zenity --file-selection --directory --title='Selectionnez le dossier dechiffre de Senran Kagura EV' 2>/dev/null");
    if (!r.empty()) return r;
    r = try_cmd("kdialog --getexistingdirectory . --title 'Selectionnez le dossier dechiffre de Senran Kagura EV' 2>/dev/null");
    return r;
}

int main(int argc, char** argv) {
    std::string cli_dir;
    bool cli_mode = false;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--help" || std::string(argv[i]) == "-h") {
            std::cout << "Usage: sk_setup [--game-dir <dossier_dump_vita>] [--cli]\n";
            return 0;
        } else if (std::string(argv[i]) == "--game-dir" && i + 1 < argc) {
            cli_dir = argv[++i];
        } else if (std::string(argv[i]) == "--cli") {
            cli_mode = true;
        }
    }

    AppState st;
    if (!cli_dir.empty()) {
        validate_game_dir(cli_dir, st);
    } else if (fs::exists("game_data/decrypted/eboot.bin")) {
        validate_game_dir("game_data/decrypted", st);
    }

    if (fs::exists("build/sk_recomp") && fs::exists("game_data/decrypted")) {
        st.done_ok.store(true);
        st.progress.store(1.0f);
        st.step_label = "sk_recomp est deja compile et pret !";
    }

    if (cli_mode) {
        if (!st.dir_valid) {
            std::cerr << "Usage: ./build/sk_setup --game-dir <dossier_dump_vita> --cli\n";
            return 1;
        }
        return run_recomp_pipeline(st) ? 0 : 1;
    }

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) != 0) {
        std::cerr << "SDL_Init failed: " << SDL_GetError() << "\n";
        return 1;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_Window* win = SDL_CreateWindow(
        "Senran Kagura: Estival Versus - Recompilateur Statique (Alpha 0.1)",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 960, 600,
        SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_SHOWN);
    SDL_GLContext ctx = SDL_GL_CreateContext(win);
    SDL_GL_SetSwapInterval(1);
    SDL_EventState(SDL_DROPFILE, SDL_ENABLE);

    UiRenderer ui;
    ui.init();

    std::thread worker;
    bool running = true;
    int selected_btn = 0;

    while (running) {
        int dw = 960, dh = 600;
        SDL_GL_GetDrawableSize(win, &dw, &dh);
        float sc = std::clamp(static_cast<float>(dh) / 600.0f, 0.85f, 2.0f);
        float fsz = std::max(1.5f, std::floor(sc * 1.6f));

        float btn_y = 210.0f * sc;
        float btn_h = 42.0f * sc;
        float btn_gap = 14.0f * sc;
        float btn_w = (dw - 64.0f * sc - btn_gap * 2.0f) / 3.0f;
        float btn_x[3] = {32.0f * sc, 32.0f * sc + btn_w + btn_gap, 32.0f * sc + (btn_w + btn_gap) * 2.0f};

        auto trigger_btn = [&](int idx) {
            if (idx == 0 && !st.busy.load()) {
                std::string picked = open_folder_dialog();
                if (!picked.empty()) {
                    validate_game_dir(picked, st);
                } else {
                    st.add_log("[Info] Aucun dossier choisi (ou glissez-deposez votre dossier sur la fenetre).");
                }
            } else if (idx == 1 && !st.busy.load() && st.dir_valid) {
                if (worker.joinable()) worker.join();
                worker = std::thread([&]() { run_recomp_pipeline(st); });
            } else if (idx == 2 && !st.busy.load() && st.done_ok.load()) {
                st.add_log("[+] Lancement de ./build/sk_recomp ...");
                int r = std::system("./build/sk_recomp &");
                (void)r;
                running = false;
            }
        };

        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                if (!st.busy.load()) running = false;
            } else if (ev.type == SDL_DROPFILE) {
                if (!st.busy.load() && ev.drop.file) {
                    validate_game_dir(ev.drop.file, st);
                    st.add_log(std::string("[Drop] ") + ev.drop.file);
                }
                SDL_free(ev.drop.file);
            } else if (ev.type == SDL_MOUSEBUTTONDOWN && ev.button.button == SDL_BUTTON_LEFT) {
                float mx = static_cast<float>(ev.button.x);
                float my = static_cast<float>(ev.button.y);
                for (int i = 0; i < 3; ++i) {
                    if (mx >= btn_x[i] && mx <= btn_x[i] + btn_w && my >= btn_y && my <= btn_y + btn_h) {
                        selected_btn = i;
                        trigger_btn(i);
                    }
                }
            } else if (ev.type == SDL_KEYDOWN && !ev.key.repeat) {
                if (ev.key.keysym.scancode == SDL_SCANCODE_LEFT) selected_btn = (selected_btn + 2) % 3;
                else if (ev.key.keysym.scancode == SDL_SCANCODE_RIGHT || ev.key.keysym.scancode == SDL_SCANCODE_TAB) selected_btn = (selected_btn + 1) % 3;
                else if (ev.key.keysym.scancode == SDL_SCANCODE_RETURN || ev.key.keysym.scancode == SDL_SCANCODE_SPACE) trigger_btn(selected_btn);
                else if (ev.key.keysym.scancode == SDL_SCANCODE_1) trigger_btn(0);
                else if (ev.key.keysym.scancode == SDL_SCANCODE_2) trigger_btn(1);
                else if (ev.key.keysym.scancode == SDL_SCANCODE_3) trigger_btn(2);
                else if (ev.key.keysym.scancode == SDL_SCANCODE_ESCAPE && !st.busy.load()) running = false;
            }
        }

        // Header bar
        ui.rect(0, 0, static_cast<float>(dw), 58.0f * sc, 0.08f, 0.14f, 0.28f, 1.0f);
        ui.rect(0, 58.0f * sc, static_cast<float>(dw), 3.0f, 0.20f, 0.65f, 1.0f, 1.0f);
        ui.draw_text(28.0f * sc, 18.0f * sc, fsz * 1.15f, "SENRAN KAGURA: ESTIVAL VERSUS  -  RECOMPILATEUR ALPHA 0.1", 1.0f, 0.88f, 0.25f);

        // Legal banner
        ui.rect(32.0f * sc, 74.0f * sc, dw - 64.0f * sc, 36.0f * sc, 0.10f, 0.13f, 0.20f, 0.95f);
        ui.draw_text(44.0f * sc, 85.0f * sc, fsz * 0.85f,
                     "Aucun fichier proprietaire Marvelous/Tamsoft inclus. Fournissez votre propre dump dechiffre PS Vita.",
                     0.78f, 0.86f, 0.96f);

        // Selected folder card
        std::string gdir, vmsg, slabel;
        bool dvalid = false;
        std::deque<std::string> log_copy;
        {
            std::lock_guard<std::mutex> lk(st.mtx);
            gdir = st.game_dir;
            vmsg = st.validation_msg;
            dvalid = st.dir_valid;
            slabel = st.step_label;
            log_copy = st.logs;
        }
        ui.rect(32.0f * sc, 122.0f * sc, dw - 64.0f * sc, 72.0f * sc, 0.08f, 0.10f, 0.16f, 0.95f);
        ui.draw_text(44.0f * sc, 132.0f * sc, fsz * 0.9f,
                     "Dossier du jeu : " + (gdir.empty() ? "(aucun dossier selectionne)" : gdir),
                     0.95f, 0.95f, 1.0f);
        ui.draw_text(44.0f * sc, 160.0f * sc, fsz * 0.85f, vmsg,
                     dvalid ? 0.35f : 1.0f, dvalid ? 1.0f : 0.72f, dvalid ? 0.50f : 0.30f);

        // Action buttons
        const char* btn_labels[3] = {"[1] Choisir dossier...", "[2] Recompiler le jeu", "[3] Lancer le jeu !"};
        bool btn_en[3] = {!st.busy.load(), !st.busy.load() && dvalid, !st.busy.load() && st.done_ok.load()};
        for (int i = 0; i < 3; ++i) {
            bool sel = (i == selected_btn);
            float br = btn_en[i] ? (i == 2 ? 0.12f : 0.16f) : 0.14f;
            float bg = btn_en[i] ? (i == 2 ? 0.55f : 0.38f) : 0.15f;
            float bb = btn_en[i] ? (i == 2 ? 0.28f : 0.72f) : 0.18f;
            if (sel) { ui.rect(btn_x[i] - 2, btn_y - 2, btn_w + 4, btn_h + 4, 1.0f, 0.88f, 0.25f, 1.0f); }
            ui.rect(btn_x[i], btn_y, btn_w, btn_h, br, bg, bb, 1.0f);
            ui.draw_text(btn_x[i] + 14.0f * sc, btn_y + 13.0f * sc, fsz * 0.9f, btn_labels[i],
                         btn_en[i] ? 1.0f : 0.50f, btn_en[i] ? 1.0f : 0.50f, btn_en[i] ? 1.0f : 0.55f);
        }

        // Progress bar
        float py = 270.0f * sc;
        float pw = dw - 64.0f * sc;
        float ph = 24.0f * sc;
        float pr = std::clamp(st.progress.load(), 0.0f, 1.0f);
        ui.draw_text(32.0f * sc, py - 20.0f * sc, fsz * 0.85f, slabel, 0.90f, 0.94f, 1.0f);
        ui.rect(32.0f * sc, py, pw, ph, 0.10f, 0.12f, 0.18f, 1.0f);
        ui.rect(32.0f * sc, py, pw * pr, ph, pr >= 0.999f ? 0.20f : 0.22f, pr >= 0.999f ? 0.80f : 0.60f, pr >= 0.999f ? 0.40f : 1.0f, 1.0f);
        char pct_buf[16];
        std::snprintf(pct_buf, sizeof(pct_buf), "%d%%", static_cast<int>(pr * 100.0f + 0.5f));
        ui.draw_text(32.0f * sc + pw * 0.5f - 18.0f * sc, py + 5.0f * sc, fsz * 0.85f, pct_buf, 1.0f, 1.0f, 1.0f);

        // Log console
        float ly = 310.0f * sc;
        float lh = dh - ly - 24.0f * sc;
        ui.rect(32.0f * sc, ly, pw, lh, 0.03f, 0.04f, 0.07f, 0.98f);
        float row_y = ly + 10.0f * sc;
        float log_sc = std::max(1.0f, fsz * 0.72f);
        for (const auto& line : log_copy) {
            if (row_y + 14.0f * sc > ly + lh) break;
            std::string trimmed = (line.size() > 105) ? (line.substr(0, 102) + "...") : line;
            ui.draw_text(42.0f * sc, row_y, log_sc, trimmed, 0.72f, 0.86f, 0.76f);
            row_y += 16.0f * sc;
        }

        ui.flush(dw, dh);
        SDL_GL_SwapWindow(win);
    }

    if (worker.joinable()) worker.join();
    SDL_GL_DeleteContext(ctx);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
