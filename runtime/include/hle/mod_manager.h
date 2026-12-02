#pragma once
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

struct ModEntry {
    std::string name;        // Folder name under mods/
    std::string content_root;// Resolved overlay root (e.g. mods/<name>/rePatch/PCSE00787 or mods/<name>)
    bool enabled = false;
    uint32_t file_count = 0;
};

class ModManager {
public:
    static ModManager& instance();

    // Scan mods/ directory, detect rePatch/<TitleID> or flat mod roots, and load mods/mods_config.json
    void scan_and_load(const std::string& mods_dir = "mods");

    // Save enabled/disabled states to mods/mods_config.json
    void save_config() const;

    // Resolve a relative app0:/ path against enabled mods (case-insensitive fallback).
    // Returns empty string if no enabled mod overrides this path.
    std::string resolve_override(const std::string& rel_path) const;

    std::vector<ModEntry> list_mods() const;
    bool toggle_mod(const std::string& name);
    bool set_mod_enabled(const std::string& name, bool enabled);

private:
    ModManager() = default;
    static std::string to_lower_ascii(const std::string& s);
    static std::string detect_content_root(const std::string& mod_dir);
    void rebuild_index_locked();

    mutable std::mutex m_mtx;
    std::string m_mods_dir = "mods";
    std::vector<ModEntry> m_mods;
    // Lowercase relative path -> absolute/relative host path of highest-priority enabled mod
    std::unordered_map<std::string, std::string> m_override_index;
    mutable std::unordered_map<std::string, bool> m_logged_overrides;
};
