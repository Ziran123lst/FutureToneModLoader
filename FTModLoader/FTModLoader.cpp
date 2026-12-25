// FTModLoader - Standalone DivaModLoader-style Mod Loader for Project DIVA Future Tone (CUSA05030)
// Zero-dependency C++17 (compiles on Windows MSYS2 CLANG64/MinGW/MSVC and Linux for testing)
//
// Features:
//   1. Reads DivaModLoader-compatible config.toml & mods/<ModName>/config.toml (enabled, priority, include)
//   2. Maps MM+ mod paths (rom/, rom_steam_en/rom/, rom_steam_tw/rom/) to FT PS4 layout
//      (rom_ps4_fix/rom/, rom_ps4_fix_en/rom/, rom_ps4_fix_tw/rom/)
//   3. Builds a non-destructive overlay directory using hardlinks (fallback to copy)
//   4. Merges all mod_*.txt text databases (mod_pv_db.txt, mod_pv_field.txt, mod_pv_expression.txt,
//      mod_field_data.txt, mod_light_param.txt, etc.) by key in priority order
//   5. Generates a verified BBPATCH2 binary patch (ftml_pvid_unlock.bbpatch2) unlocking FT CUSA05030
//      PVID range from 0..999 to 0..9999 (compatible with bb-probe.exe --patches)
//   6. Optionally launches bb-probe.exe directly with --app0 <overlay> --patches <bbpatch2>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>
#include "BinaryDbMerger.hpp"
#include "FarcMerger.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace fs = std::filesystem;

#ifdef _WIN32
static std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return L"";
    std::wstring out((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n);
    return out;
}

static std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "";
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), out.data(), n, nullptr, nullptr);
    return out;
}
#endif

static fs::path U8Path(const std::string& s) {
#ifdef _WIN32
    return fs::path(Utf8ToWide(s));
#else
    return fs::path(s);
#endif
}

static std::string PathToUtf8(const fs::path& p) {
#ifdef _WIN32
    return WideToUtf8(p.wstring());
#else
    return p.string();
#endif
}

// ---------------------------------------------------------------------------
// Minimal TOML parser (supports bool, string, string arrays, # comments)
// ---------------------------------------------------------------------------
static std::string Trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

static std::string StripTomlComment(const std::string& line) {
    bool in_str = false;
    char quote = 0;
    for (size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (in_str) {
            if (c == '\\' && i + 1 < line.size()) {
                ++i;
            } else if (c == quote) {
                in_str = false;
            }
        } else {
            if (c == '"' || c == '\'') {
                in_str = true;
                quote = c;
            } else if (c == '#') {
                return line.substr(0, i);
            }
        }
    }
    return line;
}

static std::string Unquote(const std::string& raw) {
    std::string s = Trim(raw);
    if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') ||
                          (s.front() == '\'' && s.back() == '\''))) {
        char q = s.front();
        std::string out;
        out.reserve(s.size() - 2);
        for (size_t i = 1; i + 1 < s.size(); ++i) {
            if (q == '"' && s[i] == '\\' && i + 2 < s.size()) {
                char n = s[++i];
                if (n == 'n') out.push_back('\n');
                else if (n == 'r') out.push_back('\r');
                else if (n == 't') out.push_back('\t');
                else out.push_back(n);
            } else {
                out.push_back(s[i]);
            }
        }
        return out;
    }
    return s;
}

static std::vector<std::string> ParseStringArray(const std::string& raw) {
    std::vector<std::string> items;
    std::string s = Trim(raw);
    if (s.size() < 2 || s.front() != '[' || s.back() != ']') return items;
    s = s.substr(1, s.size() - 2);

    bool in_str = false;
    char quote = 0;
    std::string cur;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (in_str) {
            cur.push_back(c);
            if (c == '\\' && i + 1 < s.size()) {
                cur.push_back(s[++i]);
            } else if (c == quote) {
                in_str = false;
            }
        } else {
            if (c == '"' || c == '\'') {
                in_str = true;
                quote = c;
                cur.push_back(c);
            } else if (c == ',') {
                std::string t = Unquote(cur);
                if (!t.empty()) items.push_back(t);
                cur.clear();
            } else {
                cur.push_back(c);
            }
        }
    }
    std::string t = Unquote(cur);
    if (!t.empty()) items.push_back(t);
    return items;
}

struct TomlDoc {
    std::unordered_map<std::string, std::string> raw;

    bool Load(const fs::path& path) {
        std::ifstream f(path, std::ios::binary);
        if (!f) return false;
        std::string line, acc_key, acc_val;
        int bracket_depth = 0;
        while (std::getline(f, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            // Strip UTF-8 BOM on first line
            if (raw.empty() && acc_key.empty() && line.size() >= 3 &&
                static_cast<unsigned char>(line[0]) == 0xEF &&
                static_cast<unsigned char>(line[1]) == 0xBB &&
                static_cast<unsigned char>(line[2]) == 0xBF) {
                line.erase(0, 3);
            }
            std::string clean = Trim(StripTomlComment(line));
            if (clean.empty()) continue;

            if (bracket_depth > 0) {
                acc_val += " " + clean;
                for (char c : clean) {
                    if (c == '[') ++bracket_depth;
                    else if (c == ']') --bracket_depth;
                }
                if (bracket_depth <= 0) {
                    raw[acc_key] = Trim(acc_val);
                    acc_key.clear();
                    acc_val.clear();
                    bracket_depth = 0;
                }
                continue;
            }

            if (clean.front() == '[') continue; // section header (ignored for flat DML configs)
            auto eq = clean.find('=');
            if (eq == std::string::npos) continue;
            std::string k = Trim(clean.substr(0, eq));
            std::string v = Trim(clean.substr(eq + 1));

            int d = 0;
            bool in_str = false;
            char q = 0;
            for (size_t i = 0; i < v.size(); ++i) {
                char c = v[i];
                if (in_str) {
                    if (c == '\\' && i + 1 < v.size()) ++i;
                    else if (c == q) in_str = false;
                } else {
                    if (c == '"' || c == '\'') { in_str = true; q = c; }
                    else if (c == '[') ++d;
                    else if (c == ']') --d;
                }
            }
            if (d > 0) {
                acc_key = k;
                acc_val = v;
                bracket_depth = d;
            } else {
                raw[k] = v;
            }
        }
        return true;
    }

    bool Has(const std::string& k) const { return raw.find(k) != raw.end(); }

    bool GetBool(const std::string& k, bool def_val) const {
        auto it = raw.find(k);
        if (it == raw.end()) return def_val;
        std::string v = Trim(it->second);
        std::transform(v.begin(), v.end(), v.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (v == "true" || v == "1") return true;
        if (v == "false" || v == "0") return false;
        return def_val;
    }

    std::string GetString(const std::string& k, const std::string& def_val = "") const {
        auto it = raw.find(k);
        if (it == raw.end()) return def_val;
        return Unquote(it->second);
    }

    std::vector<std::string> GetStringArray(const std::string& k) const {
        auto it = raw.find(k);
        if (it == raw.end()) return {};
        return ParseStringArray(it->second);
    }
};

// ---------------------------------------------------------------------------
// Global / Per-Mod config structures
// ---------------------------------------------------------------------------
struct GlobalConfig {
    bool enabled = true;
    std::string game_dir = ".";
    std::string mods_dir = "mods";
    std::string overlay_dir = "_ftml_overlay";
    std::vector<std::string> priority;
    bool has_priority = false;
    bool pvid_limit_patch = true;
    bool song_limit_patch = true;
    bool sprite_limit_patch = true;
    bool module_limit_patch = true;
    bool use_vfs = true;
    bool legacy_bbpatch2 = false;
    std::string patch_output = "ftml_pvid_unlock.bbpatch2";
    std::string probe_exe;
    std::string eboot_path;
    std::string extra_args;
};

struct ModEntry {
    std::string folder_name;
    fs::path root;
    std::string display_name;
    std::string version;
    std::string author;
    bool enabled = true;
    std::vector<std::string> include_dirs;
    std::vector<std::string> dlls;
};

static std::string ToLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

static std::string NormalizeSlashes(std::string s) {
    std::replace(s.begin(), s.end(), '\\', '/');
    while (s.size() >= 2 && s[0] == '.' && s[1] == '/') s.erase(0, 2);
    while (!s.empty() && s.front() == '/') s.erase(0, 1);
    return s;
}

// ---------------------------------------------------------------------------
// Map MM+ / DML relative paths -> FT PS4 (CUSA05030) relative paths
// ---------------------------------------------------------------------------
static std::string MapModRelPathToFT(const std::string& rel_in) {
    std::string rel = NormalizeSlashes(rel_in);
    std::string low = ToLowerAscii(rel);

    auto starts = [&](const char* prefix) {
        size_t n = std::strlen(prefix);
        return low.size() >= n && low.compare(0, n, prefix) == 0;
    };

    // Already in FT PS4 layout
    if (starts("rom_ps4_fix/") || starts("rom_ps4_fix_en/") ||
        starts("rom_ps4_fix_tw/") || starts("rom_ps4_dlc/") ||
        starts("rom_ps4_patch/") || starts("rom_ps4/")) {
        return rel;
    }
    // MM+ language-specific directories -> FT equivalents
    if (starts("rom_steam_en/")) {
        return "rom_ps4_fix_en/" + rel.substr(std::strlen("rom_steam_en/"));
    }
    if (starts("rom_steam_tw/")) {
        return "rom_ps4_fix_tw/" + rel.substr(std::strlen("rom_steam_tw/"));
    }
    if (starts("rom_steam_cn/")) {
        return "rom_ps4_fix_tw/" + rel.substr(std::strlen("rom_steam_cn/"));
    }
    if (starts("rom_steam/")) {
        return "rom_ps4_fix/" + rel.substr(std::strlen("rom_steam/"));
    }
    // Standard DML mod layout: mods/<Mod>/rom/... -> rom_ps4_fix/rom/...
    if (starts("rom/")) {
        return "rom_ps4_fix/" + rel;
    }
    return rel;
}

// Check whether filename is a DML "mod_*.txt" text database
static bool IsModTextDb(const std::string& filename_lower, std::string& base_name_out) {
    if (filename_lower.size() > 8 &&
        filename_lower.compare(0, 4, "mod_") == 0 &&
        filename_lower.compare(filename_lower.size() - 4, 4, ".txt") == 0) {
        base_name_out = filename_lower.substr(4);
        return true;
    }
    return false;
}

static bool IsModBinaryDb(const std::string& filename_lower) {
    if (filename_lower.size() > 8 &&
        filename_lower.compare(0, 4, "mod_") == 0 &&
        (filename_lower.compare(filename_lower.size() - 4, 4, ".bin") == 0 ||
         filename_lower.compare(filename_lower.size() - 5, 5, ".farc") == 0 ||
         filename_lower.compare(filename_lower.size() - 5, 5, ".toml") == 0)) {
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Text database merger (key=value ordered merge, preserves base & appends mods)
// ---------------------------------------------------------------------------
struct TextDb {
    std::vector<std::string> lines;
    std::unordered_map<std::string, size_t> key_to_idx;

    void LoadAndMerge(const fs::path& file_path, bool is_base) {
        std::ifstream f(file_path, std::ios::binary);
        if (!f) return;
        std::string line;
        bool first = true;
        while (std::getline(f, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (first && line.size() >= 3 &&
                static_cast<unsigned char>(line[0]) == 0xEF &&
                static_cast<unsigned char>(line[1]) == 0xBB &&
                static_cast<unsigned char>(line[2]) == 0xBF) {
                line.erase(0, 3);
            }
            first = false;

            std::string trimmed = Trim(line);
            if (trimmed.empty() || trimmed[0] == '#') {
                if (is_base) lines.push_back(line);
                continue;
            }
            auto eq = line.find('=');
            if (eq == std::string::npos) {
                if (is_base) lines.push_back(line);
                continue;
            }
            std::string key = Trim(line.substr(0, eq));
            auto it = key_to_idx.find(key);
            if (it != key_to_idx.end()) {
                lines[it->second] = line;
            } else {
                key_to_idx[key] = lines.size();
                lines.push_back(line);
            }
        }
    }

    bool Save(const fs::path& out_path) const {
        std::error_code ec;
        fs::create_directories(out_path.parent_path(), ec);
        std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        for (const auto& l : lines) {
            out.write(l.data(), static_cast<std::streamsize>(l.size()));
            out.put('\n');
        }
        return static_cast<bool>(out);
    }
};

// ---------------------------------------------------------------------------

static void SetEnvVar(const char* name, const char* val) {
#ifdef _WIN32
    SetEnvironmentVariableW(Utf8ToWide(name).c_str(), Utf8ToWide(val).c_str());
#else
    setenv(name, val, 1);
#endif
}

static size_t WriteExtraPvidsManifest(const std::vector<fs::path>& pv_db_paths, const fs::path& out_path, uint32_t& max_pvid) {
    max_pvid = 0;
    std::set<uint32_t> pvids;
    for (const auto& pv_db_path : pv_db_paths) {
        std::ifstream in(pv_db_path, std::ios::binary);
        if (!in) continue;
        std::string line;
        while (std::getline(in, line)) {
            size_t pos = 0;
            if (line.size() >= 3 && (unsigned char)line[0] == 0xEF &&
                (unsigned char)line[1] == 0xBB && (unsigned char)line[2] == 0xBF) {
                pos = 3;
            }
            if (line.size() <= pos + 4 || line.compare(pos, 3, "pv_") != 0) continue;
            pos += 3;
            if (!std::isdigit((unsigned char)line[pos])) continue;
            size_t end = pos;
            while (end < line.size() && std::isdigit((unsigned char)line[end])) ++end;
            if (end >= line.size() || line[end] != '.') continue;
            unsigned long long val = std::strtoull(line.c_str() + pos, nullptr, 10);
            if (val >= 1000ULL && val <= 2147483646ULL) {
                uint32_t id = (uint32_t)val;
                pvids.insert(id);
                if (id > max_pvid) max_pvid = id;
            }
        }
    }
    std::error_code ec;
    fs::create_directories(out_path.parent_path(), ec);
    std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
    if (!out) return 0;
    out << "# Auto-generated by FTModLoader v2.4.1 (32-bit PVIDs >= 1000)\n";
    for (uint32_t id : pvids) {
        out << id << "\n";
    }
    return pvids.size();
}

// BBPATCH2 writer for FT (CUSA05030) PVID limit unlock (0..999 -> 0..9999)
// Verified directly against FT CUSA05030 eboot.bin (unpacked ELF):
//   0x51a620: 48 81 f9 e7 03 00 00 -> 48 81 f9 0f 27 00 00 (cmp rcx, 9999)
//   0x51a629: bf 40 1f 00 00       -> bf 80 38 01 00       (mov edi, 10000*8)
//   0x51a668: 49 8d 86 40 1f 00 00 -> 49 8d 86 80 38 01 00 (lea rax, [r14+10000*8])
//   0x51aa18: 48 81 fb e8 03 00 00 -> 48 81 fb 10 27 00 00 (cmp rbx, 10000)
//   0x5305bf: 3d e8 03 00 00       -> 3d 10 27 00 00       (cmp eax, 10000)
// ---------------------------------------------------------------------------
static void WriteU64LE(std::ofstream& out, uint64_t v) {
    uint8_t b[8];
    for (int i = 0; i < 8; ++i) b[i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFF);
    out.write(reinterpret_cast<const char*>(b), 8);
}

static bool GenerateFTPvidPatch(const fs::path& out_path) {
    struct PatchWrite {
        uint64_t offset;
        std::vector<uint8_t> bytes;
    };
    const std::vector<PatchWrite> writes = {
        {0x51a620ULL, {0x48, 0x81, 0xf9, 0x0f, 0x27, 0x00, 0x00}},
        {0x51a629ULL, {0xbf, 0x80, 0x38, 0x01, 0x00}},
        {0x51a668ULL, {0x49, 0x8d, 0x86, 0x80, 0x38, 0x01, 0x00}},
        {0x51aa18ULL, {0x48, 0x81, 0xfb, 0x10, 0x27, 0x00, 0x00}},
        {0x5305bfULL, {0x3d, 0x10, 0x27, 0x00, 0x00}},
    };

    std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write("BBPATCH2", 8);
    WriteU64LE(out, 0ULL); // base = 0 (offsets are image-relative)
    WriteU64LE(out, static_cast<uint64_t>(writes.size()));
    for (const auto& w : writes) {
        WriteU64LE(out, w.offset);
        WriteU64LE(out, static_cast<uint64_t>(w.bytes.size()));
        out.write(reinterpret_cast<const char*>(w.bytes.data()),
                  static_cast<std::streamsize>(w.bytes.size()));
    }
    return static_cast<bool>(out);
}

// ---------------------------------------------------------------------------
// Hardlink or copy helper
// ---------------------------------------------------------------------------
static bool LinkOrCopyFile(const fs::path& src, const fs::path& dst) {
    std::error_code ec;
    fs::create_directories(dst.parent_path(), ec);
    if (fs::exists(dst, ec)) {
        fs::remove(dst, ec);
    }
    fs::create_hard_link(src, dst, ec);
    if (!ec) return true;
    ec.clear();
    return fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
}

// ---------------------------------------------------------------------------
// Main loader logic
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// DivaModLoader mod_str_array.toml parser & merger -> rom/ftml_extra_str_array.txt
// FT CUSA05030 str_array.bin group offsets verified directly in eboot.elf:
//   btn_se:        +84  (0x54,  caller 0x3d45b7)
//   slide_se:      +109 (0x6d,  caller 0x3d6778)
//   slidertouch_se:+127 (0x7f,  caller 0x3fbdd7)
//   chainslide_se: +134 (0x86,  caller 0x3f9b8b)
//   module:        +136 (0x88,  caller 0x3dc610)
//   cstm_item:     +612 (0x264, caller 0x3d915f)
// ---------------------------------------------------------------------------
static int32_t GroupBaseOffsetFT(const std::string& grp) {
    if (grp == "module") return 136;
    if (grp == "cstm_item" || grp == "customize") return 612;
    if (grp == "btn_se") return 84;
    if (grp == "slide_se") return 109;
    if (grp == "slidertouch_se") return 127;
    if (grp == "chainslide_se") return 134;
    return -1;
}

static bool IsLangPrefix(const std::string& s) {
    return s == "jp" || s == "en" || s == "cn" || s == "tw" || s == "kr" ||
           s == "fr" || s == "it" || s == "de" || s == "es";
}

static bool ParseStrArrayKey(const std::string& section, const std::string& key,
                             std::string& out_lang, int32_t& out_id) {
    std::string full = section.empty() ? key : (section + "." + key);
    std::vector<std::string> parts;
    std::stringstream ss(full);
    std::string tok;
    while (std::getline(ss, tok, '.')) {
        std::string t = ToLowerAscii(Trim(tok));
        if (!t.empty()) parts.push_back(t);
    }
    if (parts.empty()) return false;

    out_lang.clear();
    size_t idx = 0;
    if (parts.size() >= 2 && IsLangPrefix(parts[0])) {
        out_lang = parts[0];
        idx = 1;
    }

    int32_t base = 0;
    if (idx + 1 < parts.size()) {
        int32_t gb = GroupBaseOffsetFT(parts[idx]);
        if (gb >= 0) {
            base = gb;
            idx++;
        }
    }
    if (idx >= parts.size()) return false;
    const std::string& num_s = parts[idx];
    for (char c : num_s) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return false;
    }
    try {
        long long v = std::stoll(num_s);
        if (v < 0 || v + base > 0x7fffffffLL) return false;
        out_id = static_cast<int32_t>(v + base);
        return true;
    } catch (...) {
        return false;
    }
}

static void MergeModStrArrayToml(const fs::path& path,
                                 std::map<int32_t, std::string>& default_strs,
                                 std::map<std::string, std::map<int32_t, std::string>>& lang_strs) {
    std::ifstream in(path);
    if (!in) return;
    std::string line, cur_section;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string clean = Trim(StripTomlComment(line));
        if (clean.empty()) continue;
        if (clean.front() == '[' && clean.back() == ']') {
            cur_section = Trim(clean.substr(1, clean.size() - 2));
            continue;
        }
        size_t eq = clean.find('=');
        if (eq == std::string::npos) continue;
        std::string k = Trim(clean.substr(0, eq));
        std::string v = Unquote(clean.substr(eq + 1));
        std::string lang;
        int32_t id = 0;
        if (ParseStrArrayKey(cur_section, k, lang, id)) {
            if (lang.empty()) default_strs[id] = v;
            else lang_strs[lang][id] = v;
        }
    }
}

static bool WriteExtraStrArray(const fs::path& out_path, const std::map<int32_t, std::string>& merged) {
    std::error_code ec;
    fs::create_directories(out_path.parent_path(), ec);
    if (fs::exists(out_path, ec)) fs::remove(out_path, ec);
    std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    for (const auto& kv : merged) {
        out << kv.first << '\t';
        for (char c : kv.second) {
            if (c == '\n') out << "\\n";
            else if (c == '\t') out << "\\t";
            else if (c == '\\') out << "\\\\";
            else if (c != '\r') out << c;
        }
        out << '\n';
    }
    return static_cast<bool>(out);
}

int main(int argc, char** argv) {
    bool prepare_only = false;
    fs::path config_path = "config.toml";
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    int wargc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (wargv) {
        for (int i = 1; i < wargc; ++i) {
            std::string a = WideToUtf8(wargv[i]);
            if (a == "--prepare-only") {
                prepare_only = true;
            } else if (a == "--config" && i + 1 < wargc) {
                config_path = fs::path(wargv[++i]);
            } else if (a == "--help" || a == "-h") {
                LocalFree(wargv);
                std::cout << "FTModLoader v2.4.1 (Project DIVA Future Tone CUSA05030)\n"
                          << "Usage: FTModLoader [--config config.toml] [--prepare-only]\n";
                return 0;
            }
        }
        LocalFree(wargv);
    }
    (void)argc; (void)argv;
#else
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--prepare-only") {
            prepare_only = true;
        } else if (a == "--config" && i + 1 < argc) {
            config_path = U8Path(argv[++i]);
        } else if (a == "--help" || a == "-h") {
            std::cout << "FTModLoader v2.4.1 (Project DIVA Future Tone CUSA05030)\n"
                      << "Usage: FTModLoader [--config config.toml] [--prepare-only]\n";
            return 0;
        }
    }
#endif

    std::cout << "==============================================\n";
    std::cout << "  FTModLoader v2.4.1 (FT CUSA05030 Mod Loader)\n";
    std::cout << "==============================================\n";

    GlobalConfig cfg;
    TomlDoc gdoc;
    if (gdoc.Load(config_path)) {
        cfg.enabled = gdoc.GetBool("enabled", true);
        cfg.game_dir = gdoc.GetString("game_dir", ".");
        cfg.mods_dir = gdoc.GetString("mods", "mods");
        cfg.overlay_dir = gdoc.GetString("overlay_dir", "_ftml_overlay");
        cfg.has_priority = gdoc.Has("priority");
        cfg.priority = gdoc.GetStringArray("priority");
        cfg.pvid_limit_patch = gdoc.GetBool("pvid_limit_patch", true);
        cfg.song_limit_patch = gdoc.GetBool("song_limit_patch", true);
        cfg.sprite_limit_patch = gdoc.GetBool("sprite_limit_patch", true);
        cfg.module_limit_patch = gdoc.GetBool("module_limit_patch", true);
        cfg.use_vfs = gdoc.GetBool("use_vfs", true);
        cfg.legacy_bbpatch2 = gdoc.GetBool("legacy_bbpatch2", false);
        cfg.patch_output = gdoc.GetString("patch_output", "ftml_pvid_unlock.bbpatch2");
        cfg.probe_exe = gdoc.GetString("probe_exe", "");
        cfg.eboot_path = gdoc.GetString("eboot_path", "");
        cfg.extra_args = gdoc.GetString("extra_args", "");
    } else {
        std::cout << "[WARN] config.toml not found, using defaults.\n";
    }

    if (!cfg.enabled) {
        std::cout << "[INFO] FTModLoader is disabled in config.toml.\n";
        return 0;
    }

    fs::path base_dir = config_path.has_parent_path() ? config_path.parent_path() : fs::current_path();
    auto resolve_u8 = [&](const std::string& raw) -> fs::path {
        fs::path p = U8Path(raw);
        return p.is_absolute() ? p : (base_dir / p);
    };
    fs::path game_dir = resolve_u8(cfg.game_dir);
    fs::path mods_dir = resolve_u8(cfg.mods_dir);
    fs::path overlay_dir = resolve_u8(cfg.overlay_dir);
    fs::path patch_out = resolve_u8(cfg.patch_output);

    // 1. Discover mods
    std::map<std::string, ModEntry> discovered;
    std::error_code ec;
    if (fs::exists(mods_dir, ec) && fs::is_directory(mods_dir, ec)) {
        for (const auto& entry : fs::directory_iterator(mods_dir, ec)) {
            if (!entry.is_directory()) continue;
            fs::path mcfg = entry.path() / "config.toml";
            if (!fs::exists(mcfg, ec)) continue;
            TomlDoc md;
            if (!md.Load(mcfg)) continue;
            ModEntry m;
            m.folder_name = PathToUtf8(entry.path().filename());
            m.root = entry.path();
            m.enabled = md.GetBool("enabled", true);
            m.display_name = md.GetString("name", m.folder_name);
            m.version = md.GetString("version", "");
            m.author = md.GetString("author", "");
            m.include_dirs = md.GetStringArray("include");
            if (m.include_dirs.empty()) m.include_dirs.push_back(".");
            m.dlls = md.GetStringArray("dll");
            if (m.enabled) {
                discovered[m.folder_name] = std::move(m);
            }
        }
    } else {
        std::cout << "[INFO] Mods directory not found: " << mods_dir.string() << "\n";
    }

    // Order mods: highest priority first (matching DivaModLoader)
    std::vector<ModEntry> active_mods;
    if (cfg.has_priority) {
        for (const auto& name : cfg.priority) {
            auto it = discovered.find(name);
            if (it != discovered.end()) {
                active_mods.push_back(it->second);
            }
        }
    } else {
        for (const auto& kv : discovered) {
            active_mods.push_back(kv.second);
        }
    }

    std::cout << "[INFO] Active mods (" << active_mods.size() << ", highest priority first):\n";
    for (size_t i = 0; i < active_mods.size(); ++i) {
        const auto& m = active_mods[i];
        std::cout << "  " << (i + 1) << ". " << m.display_name;
        if (!m.version.empty()) std::cout << " v" << m.version;
        if (!m.author.empty()) std::cout << " by " << m.author;
        std::cout << "\n";
        if (!m.dlls.empty()) {
            std::cout << "     [WARN] Ignored " << m.dlls.size()
                      << " MM+ Windows DLL plugin(s) (incompatible with PS4 FT ELF)\n";
        }
    }

    // 2. Prepare overlay / VFS cache directory
    if (fs::exists(overlay_dir, ec)) {
        fs::remove_all(overlay_dir, ec);
    }
    fs::create_directories(overlay_dir, ec);

    size_t base_linked = 0;
    if (!cfg.use_vfs && fs::exists(game_dir, ec) && fs::is_directory(game_dir, ec)) {
        // Mirror top-level game directories (avoid recursing into mods_dir or overlay_dir)
        fs::path canon_overlay = fs::weakly_canonical(overlay_dir, ec);
        fs::path canon_mods = fs::weakly_canonical(mods_dir, ec);
        for (const auto& top : fs::directory_iterator(game_dir, ec)) {
            fs::path canon_top = fs::weakly_canonical(top.path(), ec);
            if (canon_top == canon_overlay || canon_top == canon_mods) continue;
            std::string top_name = top.path().filename().string();
            if (top_name == "FTModLoader.exe" || top_name == "config.toml" ||
                top_name == patch_out.filename().string()) {
                continue;
            }
            if (top.is_regular_file()) {
                if (LinkOrCopyFile(top.path(), overlay_dir / top_name)) ++base_linked;
            } else if (top.is_directory()) {
                for (const auto& f : fs::recursive_directory_iterator(top.path(), ec)) {
                    if (!f.is_regular_file()) continue;
                    fs::path rel = fs::relative(f.path(), game_dir, ec);
                    if (LinkOrCopyFile(f.path(), overlay_dir / rel)) ++base_linked;
                }
            }
        }
    }
    std::cout << "[INFO] Mirrored " << base_linked << " base game files into " << overlay_dir.string() << "\n";

    // 3. Apply mods from LOWEST priority to HIGHEST priority so higher-priority mods win
    // Track text DBs (target_rel_path -> list of mod_db source paths in merge order)
    std::map<std::string, std::vector<fs::path>> text_db_merges;
    std::map<std::string, std::vector<fs::path>> bin_db_merges;
    std::vector<fs::path> str_array_tomls;
    std::map<std::string, std::vector<fs::path>> farc_tbl_merges;
    size_t files_overlaid = 0;
    size_t bin_db_warnings = 0;

    for (auto it = active_mods.rbegin(); it != active_mods.rend(); ++it) {
        const auto& mod = *it;
        for (const auto& inc : mod.include_dirs) {
            fs::path inc_root = mod.root / U8Path(inc);
            if (!fs::exists(inc_root, ec) || !fs::is_directory(inc_root, ec)) continue;
            for (const auto& f : fs::recursive_directory_iterator(inc_root, ec)) {
                if (!f.is_regular_file()) continue;
                fs::path rel_from_inc = fs::relative(f.path(), inc_root, ec);
                std::string rel_str = NormalizeSlashes(PathToUtf8(rel_from_inc));
                std::string fname_low = ToLowerAscii(PathToUtf8(f.path().filename()));
                if (rel_str == "config.toml") continue;
                if (fname_low == "mod_str_array.toml") {
                    str_array_tomls.push_back(f.path());
                    continue;
                }

                std::string mapped = MapModRelPathToFT(rel_str);
                if (fname_low == "mod_gm_module_tbl.farc" || fname_low == "mod_gm_module_id.bin") {
                    fs::path target_rel = fs::path(mapped).parent_path() / "gm_module_tbl.farc";
                    farc_tbl_merges[NormalizeSlashes(target_rel.string())].push_back(f.path());
                    continue;
                }
                if (fname_low == "mod_gm_customize_item_tbl.farc" || fname_low == "mod_gm_customize_item_id.bin") {
                    fs::path target_rel = fs::path(mapped).parent_path() / "gm_customize_item_tbl.farc";
                    farc_tbl_merges[NormalizeSlashes(target_rel.string())].push_back(f.path());
                    continue;
                }
                std::string base_txt_name;
                if (IsModTextDb(fname_low, base_txt_name)) {
                    fs::path target_rel = fs::path(mapped).parent_path() / base_txt_name;
                    text_db_merges[NormalizeSlashes(target_rel.string())].push_back(f.path());
                    continue;
                }
                if (IsModBinaryDb(fname_low)) {
                    std::string base_bin_name = fname_low.substr(4); // strip "mod_"
                    if (base_bin_name == "spr_db.bin" || base_bin_name == "aet_db.bin" ||
                        base_bin_name == "obj_db.bin" || base_bin_name == "tex_db.bin" || base_bin_name == "mot_db.bin") {
                        fs::path target_rel = fs::path(mapped).parent_path() / base_bin_name;
                        bin_db_merges[NormalizeSlashes(target_rel.string())].push_back(f.path());
                    } else {
                        ++bin_db_warnings;
                        std::cout << "[WARN] Unsupported binary mod DB (skipped): "
                                  << mod.folder_name << "/" << rel_str << "\n";
                    }
                    continue;
                }

                if (!cfg.use_vfs) {
                    fs::path dst = overlay_dir / fs::path(mapped);
                    if (LinkOrCopyFile(f.path(), dst)) {
                        ++files_overlaid;
                    }
                } else {
                    ++files_overlaid;
                }
            }
        }
    }

    // 4. Merge all collected mod_*.txt text databases
    for (const auto& kv : text_db_merges) {
        const std::string& target_rel = kv.first;
        const auto& mod_sources = kv.second;
        fs::path target_path = overlay_dir / fs::path(target_rel);
        fs::path base_path = cfg.use_vfs ? (game_dir / fs::path(target_rel)) : target_path;
        TextDb db;
        if (fs::exists(base_path, ec)) {
            db.LoadAndMerge(base_path, true);
        }
        for (const auto& src : mod_sources) {
            db.LoadAndMerge(src, false);
        }
        if (db.Save(target_path)) {
            std::cout << "[INFO] Merged " << mod_sources.size() << " mod_* file(s) -> "
                      << target_rel << " (" << db.lines.size() << " lines)\n";
        } else {
            std::cerr << "[ERR] Failed to write merged DB: " << target_path.string() << "\n";
        }
    }

    // 4b. Merge all collected binary mod_*.bin databases (spr_db, aet_db, obj_db, tex_db)
    for (const auto& kv : bin_db_merges) {
        const std::string& target_rel = kv.first;
        const auto& mod_sources = kv.second;
        fs::path target_path = overlay_dir / fs::path(target_rel);
        if (cfg.use_vfs && !fs::exists(target_path, ec)) {
            fs::path base_bin = game_dir / fs::path(target_rel);
            if (fs::exists(base_bin, ec)) {
                fs::create_directories(target_path.parent_path(), ec);
                fs::copy_file(base_bin, target_path, fs::copy_options::overwrite_existing, ec);
            }
        }
        std::string summary;
        if (ftml::MergeBinaryDb(target_rel, target_path, mod_sources, summary)) {
            std::cout << "[INFO] Merged " << mod_sources.size() << " binary mod_* DB(s) -> "
                      << target_rel << " (" << summary << ")\n";
        } else {
            std::cerr << "[ERR] Failed to merge binary DB: " << target_rel << "\n";
        }
    }

    // 4c. Merge all collected mod_str_array.toml files -> rom/ftml_extra_str_array[_<lang>].txt
    if (!str_array_tomls.empty()) {
        std::map<int32_t, std::string> default_strs;
        std::map<std::string, std::map<int32_t, std::string>> lang_strs;
        for (const auto& sp : str_array_tomls) {
            MergeModStrArrayToml(sp, default_strs, lang_strs);
        }
        fs::path str_out = overlay_dir / "rom" / "ftml_extra_str_array.txt";
        if (WriteExtraStrArray(str_out, default_strs)) {
            std::cout << "[INFO] Merged " << str_array_tomls.size()
                      << " mod_str_array.toml file(s) -> rom/ftml_extra_str_array.txt ("
                      << default_strs.size() << " default entries)\n";
        }
        for (const auto& lkv : lang_strs) {
            std::map<int32_t, std::string> combined = default_strs;
            for (const auto& ekv : lkv.second) combined[ekv.first] = ekv.second;
            fs::path lout = overlay_dir / "rom" / ("ftml_extra_str_array_" + lkv.first + ".txt");
            if (WriteExtraStrArray(lout, combined)) {
                std::cout << "[INFO] Emitted language str_array -> rom/ftml_extra_str_array_"
                          << lkv.first << ".txt (" << combined.size() << " entries)\n";
            }
        }
    }

    // 4d. Merge all collected FARC module / customize_item tables
    for (const auto& kv : farc_tbl_merges) {
        const std::string& target_rel = kv.first;
        const auto& mod_sources = kv.second;
        fs::path target_path = overlay_dir / fs::path(target_rel);
        fs::path base_path = cfg.use_vfs ? (game_dir / fs::path(target_rel)) : target_path;
        std::string fname = ToLowerAscii(fs::path(target_rel).filename().string());
        std::string inner_bin = (fname == "gm_module_tbl.farc") ? "gm_module_id.bin" : "gm_customize_item_id.bin";
        std::string prefix    = (fname == "gm_module_tbl.farc") ? "module" : "cstm_item";
        std::string summary;
        if (ftml::MergeTableFarc(base_path, target_path, mod_sources, inner_bin, prefix, summary)) {
            std::cout << "[INFO] Merged " << mod_sources.size() << " FARC table(s) -> "
                      << target_rel << " (" << summary << ")\n";
        } else {
            std::cerr << "[ERR] Failed to merge FARC table: " << target_rel << "\n";
        }
    }

    std::cout << "[INFO] Overlaid " << files_overlaid << " mod asset file(s).\n";
    if (bin_db_warnings > 0) {
        std::cout << "[NOTE] " << bin_db_warnings
                  << " binary mod_* DB file(s) require FT binary DB merger or pre-merged .bin.\n";
    }

    // 5. Emit 32-bit custom PVID manifest (1000 .. 2,147,483,646) for bb-probe.exe runtime hook
    if (cfg.pvid_limit_patch) {
        uint32_t max_pvid = 0;
        std::vector<fs::path> pv_db_candidates = {
            overlay_dir / "rom_ps4_fix" / "rom" / "pv_db.txt",
            overlay_dir / "rom" / "pv_db.txt",
            overlay_dir / "rom_ps4_fix_en" / "rom" / "pv_db.txt",
            overlay_dir / "rom_ps4_fix_tw" / "rom" / "pv_db.txt"
        };
        for (const auto& kv : text_db_merges) {
            std::string low_rel = ToLowerAscii(kv.first);
            if (low_rel.size() >= 9 && low_rel.compare(low_rel.size() - 9, 9, "pv_db.txt") == 0) {
                pv_db_candidates.push_back(overlay_dir / U8Path(kv.first));
                for (const auto& src_p : kv.second) {
                    pv_db_candidates.push_back(src_p);
                }
            }
        }
        fs::path manifest_path = overlay_dir / "rom" / "ftml_extra_pvids.txt";
        size_t extra_cnt = WriteExtraPvidsManifest(pv_db_candidates, manifest_path, max_pvid);
        std::cout << "[INFO] Indexed " << extra_cnt << " custom PVID(s) >= 1000";
        if (extra_cnt > 0) std::cout << " (max PVID=" << max_pvid << ")";
        std::cout << " -> " << PathToUtf8(manifest_path) << "\n";
    }
    if (cfg.legacy_bbpatch2) {
        if (GenerateFTPvidPatch(patch_out)) {
            std::cout << "[INFO] Generated legacy 4-digit BBPATCH2: " << PathToUtf8(patch_out) << "\n";
        } else {
            std::cerr << "[ERR] Failed to write patch file: " << PathToUtf8(patch_out) << "\n";
            return 1;
        }
    }

    // Build BB_MOD_PATHS (highest priority first: merged DB cache, then each mod include dir)
    std::string vfs_mod_paths;
    if (cfg.use_vfs) {
        vfs_mod_paths = PathToUtf8(overlay_dir);
        for (const auto& mod : active_mods) {
            for (const auto& inc : mod.include_dirs) {
                fs::path inc_root = fs::weakly_canonical(mod.root / U8Path(inc), ec);
                if (ec) inc_root = mod.root / U8Path(inc);
                if (fs::exists(inc_root, ec) && fs::is_directory(inc_root, ec)) {
                    vfs_mod_paths += ";";
                    vfs_mod_paths += PathToUtf8(inc_root);
                }
            }
        }
        std::cout << "[INFO] Runtime VFS mode active (zero overlay copy). BB_MOD_PATHS configured.\n";
    }

    // 6. Optional direct launch of bb-probe.exe with runtime hooks configured
    if (!prepare_only && !cfg.probe_exe.empty()) {
        SetEnvVar("BB_PVID_LIMIT_PATCH", cfg.pvid_limit_patch ? "1" : "0");
        SetEnvVar("BB_SONG_LIMIT_PATCH", cfg.song_limit_patch ? "1" : "0");
        SetEnvVar("BB_SPRITE_LIMIT_PATCH", cfg.sprite_limit_patch ? "1" : "0");
        SetEnvVar("BB_MODULE_LIMIT_PATCH", cfg.module_limit_patch ? "1" : "0");
        if (cfg.use_vfs) {
            SetEnvVar("BB_MOD_PATHS", vfs_mod_paths.c_str());
        }
        fs::path app0_target = cfg.use_vfs ? game_dir : overlay_dir;
        std::string eboot = cfg.eboot_path.empty()
                                ? PathToUtf8(app0_target / "eboot.bin")
                                : cfg.eboot_path;
        std::ostringstream cmd;
        cmd << "\"" << cfg.probe_exe << "\" \"" << eboot << "\" --app0 \""
            << PathToUtf8(app0_target) << "\"";
        if (cfg.legacy_bbpatch2) {
            cmd << " --patches \"" << PathToUtf8(patch_out) << "\"";
        }
        if (!cfg.extra_args.empty()) {
            cmd << " " << cfg.extra_args;
        }
        std::string full_cmd = cmd.str();
        std::cout << "[LAUNCH] " << full_cmd << "\n";
#ifdef _WIN32
        std::wstring wcmd = Utf8ToWide(full_cmd);
        std::vector<wchar_t> cmd_buf(wcmd.begin(), wcmd.end());
        cmd_buf.push_back(L'\0');
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, cmd_buf.data(), nullptr, nullptr, FALSE,
                            0, nullptr, nullptr, &si, &pi)) {
            DWORD err = GetLastError();
            std::cerr << "[ERR] CreateProcessW failed (Win32 error " << err << ")\n";
            return 1;
        }
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD exit_code = 0;
        GetExitCodeProcess(pi.hProcess, &exit_code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return static_cast<int>(exit_code);
#else
        return std::system(full_cmd.c_str());
#endif
    }

    std::cout << "\n[DONE] Ready! Launch bb-probe.exe with:\n"
              << "  --app0 \"" << overlay_dir.string() << "\"";
    if (cfg.legacy_bbpatch2) {
        std::cout << " --patches \"" << patch_out.string() << "\"";
    }
    std::cout << "\n  (bb-probe.exe v6 auto-enables 32-bit PVID + 300-song SaveData + 32768 Sprite Set + Module/StrArray hooks)\n";
    return 0;
}
