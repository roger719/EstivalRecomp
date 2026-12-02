#include "hle/mod_manager.h"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

namespace fs = std::filesystem;

ModManager& ModManager::instance() {
    static ModManager inst;
    return inst;
}

std::string ModManager::to_lower_ascii(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (c == '\\') c = '/';
        else c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    while (!out.empty() && out.front() == '/') out.erase(out.begin());
    return out;
}

std::string ModManager::detect_content_root(const std::string& mod_dir) {
    std::error_code ec;
    fs::path base(mod_dir);

    auto has_game_subdirs = [&](const fs::path& p) -> bool {
        for (const char* sub : {"tpk", "sound", "Movie", "system", "Fnames", "data"}) {
            if (fs::is_directory(p / sub, ec)) return true;
        }
        return false;
    };

    // 1. Prioritize Vita rePatch layout: mods/<Mod>/rePatch/<TitleID>/ (decrypted mod files!)
    for (const char* rp_name : {"rePatch", "repatch", "RePatch"}) {
        fs::path rp = base / rp_name;
        if (fs::is_directory(rp, ec)) {
            if (has_game_subdirs(rp)) return rp.string();
            for (const auto& e : fs::directory_iterator(rp, ec)) {
                if (e.is_directory(ec)) {
                    if (has_game_subdirs(e.path())) return e.path().string();
                }
            }
            // Fallback to first subdirectory inside rePatch/
            for (const auto& e : fs::directory_iterator(rp, ec)) {
                if (e.is_directory(ec)) return e.path().string();
            }
            return rp.string();
        }
    }

    // 2. Direct game folders inside mods/<Mod>/
    if (has_game_subdirs(base)) return base.string();

    // 3. Single nested wrapper folder (e.g. user extracted archive root folder into mods/)
    for (const auto& e : fs::directory_iterator(base, ec)) {
        if (e.is_directory(ec)) {
            std::string sub = detect_content_root(e.path().string());
            if (sub != e.path().string() || has_game_subdirs(e.path())) {
                return sub;
            }
        }
    }

    return base.string();
}

void ModManager::scan_and_load(const std::string& mods_dir) {
    std::lock_guard<std::mutex> lk(m_mtx);
    m_mods_dir = mods_dir;
    std::error_code ec;
    fs::create_directories(m_mods_dir, ec);

    // Load previously saved enabled flags from mods/mods_config.json
    std::unordered_map<std::string, bool> saved_enabled;
    {
        std::ifstream f(fs::path(m_mods_dir) / "mods_config.json");
        if (f) {
            std::string line;
            while (std::getline(f, line)) {
                auto q1 = line.find('"');
                if (q1 == std::string::npos) continue;
                auto q2 = line.find('"', q1 + 1);
                if (q2 == std::string::npos) continue;
                std::string key = line.substr(q1 + 1, q2 - q1 - 1);
                auto colon = line.find(':', q2);
                if (colon == std::string::npos) continue;
                std::string val = line.substr(colon + 1);
                if (val.find("true") != std::string::npos) saved_enabled[key] = true;
                else if (val.find("false") != std::string::npos) saved_enabled[key] = false;
            }
        }
    }

    m_mods.clear();
    for (const auto& entry : fs::directory_iterator(m_mods_dir, ec)) {
        if (!entry.is_directory(ec)) continue;
        std::string name = entry.path().filename().string();
        if (name.empty() || name[0] == '.') continue;

        ModEntry me;
        me.name = name;
        me.content_root = detect_content_root(entry.path().string());
        me.enabled = saved_enabled.count(name) ? saved_enabled[name] : false;

        uint32_t cnt = 0;
        for (const auto& fe : fs::recursive_directory_iterator(me.content_root, ec)) {
            if (fe.is_regular_file(ec)) cnt++;
        }
        me.file_count = cnt;
        m_mods.push_back(std::move(me));
    }

    std::sort(m_mods.begin(), m_mods.end(), [](const ModEntry& a, const ModEntry& b) {
        return a.name < b.name;
    });

    rebuild_index_locked();

    std::cout << "[ModManager] " << m_mods.size() << " mod(s) detecte(s) dans " << m_mods_dir << "/ ("
              << m_override_index.size() << " fichier(s) actif(s)).\n";
}

void ModManager::rebuild_index_locked() {
    m_override_index.clear();
    m_logged_overrides.clear();
    std::error_code ec;
    for (const auto& mod : m_mods) {
        if (!mod.enabled) continue;
        fs::path root(mod.content_root);
        for (const auto& fe : fs::recursive_directory_iterator(root, ec)) {
            if (!fe.is_regular_file(ec)) continue;
            fs::path rel = fs::relative(fe.path(), root, ec);
            if (ec) continue;
            std::string rel_str = to_lower_ascii(rel.generic_string());
            // Never override eboot.bin / sce_sys system binaries from a mod pack
            if (rel_str == "eboot.bin" || rel_str.rfind("sce_module/", 0) == 0 || rel_str.rfind("sce_pfs/", 0) == 0) {
                continue;
            }
            m_override_index[rel_str] = fe.path().string();
        }
    }
}

void ModManager::save_config() const {
    std::lock_guard<std::mutex> lk(m_mtx);
    std::error_code ec;
    fs::create_directories(m_mods_dir, ec);
    std::ofstream f(fs::path(m_mods_dir) / "mods_config.json");
    if (!f) return;
    f << "{\n";
    for (size_t i = 0; i < m_mods.size(); ++i) {
        f << "  \"" << m_mods[i].name << "\": " << (m_mods[i].enabled ? "true" : "false")
          << (i + 1 < m_mods.size() ? "," : "") << "\n";
    }
    f << "}\n";
}

std::string ModManager::resolve_override(const std::string& rel_path) const {
    std::lock_guard<std::mutex> lk(m_mtx);
    if (m_override_index.empty()) return "";
    std::string key = to_lower_ascii(rel_path);
    auto it = m_override_index.find(key);
    if (it == m_override_index.end()) return "";
    if (!m_logged_overrides[key]) {
        m_logged_overrides[key] = true;
        std::cout << "[ModManager] Override \"" << rel_path << "\" -> \"" << it->second << "\"\n";
    }
    return it->second;
}

std::vector<ModEntry> ModManager::list_mods() const {
    std::lock_guard<std::mutex> lk(m_mtx);
    return m_mods;
}

bool ModManager::toggle_mod(const std::string& name) {
    bool new_state = false;
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        for (auto& m : m_mods) {
            if (m.name == name) {
                m.enabled = !m.enabled;
                new_state = m.enabled;
                break;
            }
        }
        rebuild_index_locked();
    }
    save_config();
    return new_state;
}

bool ModManager::set_mod_enabled(const std::string& name, bool enabled) {
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        for (auto& m : m_mods) {
            if (m.name == name) {
                m.enabled = enabled;
                found = true;
                break;
            }
        }
        rebuild_index_locked();
    }
    if (found) save_config();
    return found;
}
