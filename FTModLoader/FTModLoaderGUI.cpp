// FTModLoaderGUI.cpp - Native Win32 GUI for FTModLoader (Project DIVA Future Tone CUSA05030)
// Zero external dependencies (Win32 API + Common Controls v6, C++17).
//
// Build (MSYS2 CLANG64 / MinGW64):
//   clang++ -std=c++17 -O2 -Wall -Wextra -DUNICODE -D_UNICODE -mwindows -static -static-libgcc -static-libstdc++ FTModLoaderGUI.cpp -lcomctl32 -lcomdlg32 -lshell32 -lole32 -luuid -o FTModLoaderGUI.exe

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shlobj.h>
#include <shellapi.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// UTF-8 <-> UTF-16 helpers
// ---------------------------------------------------------------------------
static std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

static std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

static std::string Trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace((unsigned char)s[a])) ++a;
    size_t b = s.size();
    while (b > a && std::isspace((unsigned char)s[b - 1])) --b;
    return s.substr(a, b - a);
}

static std::string StripComment(const std::string& line) {
    bool in_str = false;
    char q = 0;
    for (size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (in_str) {
            if (c == '\\' && i + 1 < line.size()) ++i;
            else if (c == q) in_str = false;
        } else {
            if (c == '"' || c == '\'') { in_str = true; q = c; }
            else if (c == '#') return line.substr(0, i);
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
        for (size_t i = 1; i + 1 < s.size(); ++i) {
            if (q == '"' && s[i] == '\\' && i + 2 < s.size()) {
                char n = s[++i];
                if (n == 'n') out.push_back('\n');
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

static std::string EscapeToml(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else out.push_back(c);
    }
    return out;
}

static std::vector<std::string> ParseStringArray(const std::string& raw) {
    std::vector<std::string> items;
    std::string s = Trim(raw);
    if (s.size() < 2 || s.front() != '[' || s.back() != ']') return items;
    s = s.substr(1, s.size() - 2);
    bool in_str = false;
    char q = 0;
    std::string cur;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (in_str) {
            cur.push_back(c);
            if (c == '\\' && i + 1 < s.size()) cur.push_back(s[++i]);
            else if (c == q) in_str = false;
        } else {
            if (c == '"' || c == '\'') { in_str = true; q = c; cur.push_back(c); }
            else if (c == ',') {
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

struct SimpleToml {
    std::map<std::string, std::string> kv;

    bool Load(const fs::path& p) {
        kv.clear();
        std::ifstream f(p);
        if (!f) return false;
        std::string line, acc_k, acc_v;
        int depth = 0;
        while (std::getline(f, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            std::string clean = Trim(StripComment(line));
            if (clean.empty()) continue;
            if (depth > 0) {
                acc_v += " " + clean;
                bool in_s = false; char q = 0;
                for (size_t i = 0; i < clean.size(); ++i) {
                    if (in_s) { if (clean[i] == '\\' && i + 1 < clean.size()) ++i; else if (clean[i] == q) in_s = false; }
                    else { if (clean[i] == '"' || clean[i] == '\'') { in_s = true; q = clean[i]; } else if (clean[i] == '[') ++depth; else if (clean[i] == ']') --depth; }
                }
                if (depth <= 0) { kv[acc_k] = acc_v; acc_k.clear(); acc_v.clear(); depth = 0; }
                continue;
            }
            size_t eq = clean.find('=');
            if (eq == std::string::npos) continue;
            std::string k = Trim(clean.substr(0, eq));
            std::string v = Trim(clean.substr(eq + 1));
            int d = 0; bool in_s = false; char q = 0;
            for (size_t i = 0; i < v.size(); ++i) {
                if (in_s) { if (v[i] == '\\' && i + 1 < v.size()) ++i; else if (v[i] == q) in_s = false; }
                else { if (v[i] == '"' || v[i] == '\'') { in_s = true; q = v[i]; } else if (v[i] == '[') ++d; else if (v[i] == ']') --d; }
            }
            if (d > 0) { acc_k = k; acc_v = v; depth = d; }
            else kv[k] = v;
        }
        return true;
    }

    bool GetBool(const std::string& k, bool def_v) const {
        auto it = kv.find(k);
        if (it == kv.end()) return def_v;
        std::string v = Trim(it->second);
        std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        if (v == "true" || v == "1") return true;
        if (v == "false" || v == "0") return false;
        return def_v;
    }

    std::string GetStr(const std::string& k, const std::string& def_v = "") const {
        auto it = kv.find(k);
        return (it == kv.end()) ? def_v : Unquote(it->second);
    }

    std::vector<std::string> GetArr(const std::string& k) const {
        auto it = kv.find(k);
        return (it == kv.end()) ? std::vector<std::string>{} : ParseStringArray(it->second);
    }
};

// ---------------------------------------------------------------------------
// Application State
// ---------------------------------------------------------------------------
struct ModItem {
    std::string folder;
    std::string name;
    std::string version;
    std::string author;
    bool enabled = true;
};

struct AppConfig {
    std::string game_dir = ".";
    std::string mods_dir = "mods";
    std::string overlay_dir = "_ftml_overlay";
    std::string probe_exe;
    std::string eboot_path;
    std::string extra_args;
    std::vector<std::string> priority;
    bool use_vfs = true;
    bool pvid_limit_patch = true;
    bool song_limit_patch = true;
    bool sprite_limit_patch = true;
    bool module_limit_patch = true;
};

static fs::path g_base_dir;
static AppConfig g_cfg;
static std::vector<ModItem> g_mods;

// Control IDs
enum {
    IDC_EDIT_GAMEDIR = 101, IDC_BTN_GAMEDIR,
    IDC_EDIT_PROBE,         IDC_BTN_PROBE,
    IDC_EDIT_EBOOT,         IDC_BTN_EBOOT,
    IDC_LIST_MODS,
    IDC_BTN_ADD_MOD,
    IDC_BTN_MOVE_UP,
    IDC_BTN_MOVE_DOWN,
    IDC_BTN_REFRESH,
    IDC_BTN_OPEN_MODS,
    IDC_BTN_DEL_MOD,
    IDC_CHK_VFS,
    IDC_CHK_PVID,
    IDC_CHK_SONG,
    IDC_CHK_SPRITE,
    IDC_CHK_MODULE,
    IDC_BTN_SAVE,
    IDC_BTN_PREPARE,
    IDC_BTN_LAUNCH,
    IDC_EDIT_LOG
};

static HWND g_hwnd = nullptr;
static HWND g_edGameDir, g_edProbe, g_edEboot, g_lvMods, g_edLog;
static HWND g_chkVfs, g_chkPvid, g_chkSong, g_chkSprite, g_chkModule;
static HFONT g_font = nullptr;

static std::string GetEditUtf8(HWND ed) {
    int len = GetWindowTextLengthW(ed);
    std::wstring w(len, L'\0');
    if (len > 0) GetWindowTextW(ed, w.data(), len + 1);
    return WideToUtf8(w);
}

static void AppendLog(const std::wstring& msg) {
    int len = GetWindowTextLengthW(g_edLog);
    SendMessageW(g_edLog, EM_SETSEL, (WPARAM)len, (LPARAM)len);
    SendMessageW(g_edLog, EM_REPLACESEL, FALSE, (LPARAM)msg.c_str());
}

static fs::path ResolvePath(const std::string& p) {
    fs::path fp = fs::u8path(p);
    return fp.is_absolute() ? fp : (g_base_dir / fp);
}

static void LoadConfigAndMods() {
    SimpleToml t;
    if (t.Load(g_base_dir / "config.toml")) {
        g_cfg.game_dir = t.GetStr("game_dir", ".");
        g_cfg.mods_dir = t.GetStr("mods", "mods");
        g_cfg.overlay_dir = t.GetStr("overlay_dir", "_ftml_overlay");
        g_cfg.probe_exe = t.GetStr("probe_exe", "");
        g_cfg.eboot_path = t.GetStr("eboot_path", "");
        g_cfg.extra_args = t.GetStr("extra_args", "");
        g_cfg.priority = t.GetArr("priority");
        g_cfg.use_vfs = t.GetBool("use_vfs", true);
        g_cfg.pvid_limit_patch = t.GetBool("pvid_limit_patch", true);
        g_cfg.song_limit_patch = t.GetBool("song_limit_patch", true);
        g_cfg.sprite_limit_patch = t.GetBool("sprite_limit_patch", true);
        g_cfg.module_limit_patch = t.GetBool("module_limit_patch", true);
    }

    std::map<std::string, ModItem> found;
    fs::path mdir = ResolvePath(g_cfg.mods_dir);
    std::error_code ec;
    fs::create_directories(mdir, ec);
    for (const auto& entry : fs::directory_iterator(mdir, ec)) {
        if (!entry.is_directory()) continue;
        fs::path mcfg = entry.path() / "config.toml";
        if (!fs::exists(mcfg, ec)) continue;
        SimpleToml mt;
        if (!mt.Load(mcfg)) continue;
        ModItem m;
        m.folder = entry.path().filename().u8string();
        m.name = mt.GetStr("name", m.folder);
        m.version = mt.GetStr("version", "");
        m.author = mt.GetStr("author", "");
        m.enabled = mt.GetBool("enabled", true);
        found[m.folder] = std::move(m);
    }

    g_mods.clear();
    std::map<std::string, bool> added;
    for (const auto& f : g_cfg.priority) {
        auto it = found.find(f);
        if (it != found.end()) {
            g_mods.push_back(it->second);
            added[f] = true;
        }
    }
    for (const auto& kv : found) {
        if (!added[kv.first]) g_mods.push_back(kv.second);
    }
}

static void SyncUiFromState() {
    SetWindowTextW(g_edGameDir, Utf8ToWide(g_cfg.game_dir).c_str());
    SetWindowTextW(g_edProbe, Utf8ToWide(g_cfg.probe_exe).c_str());
    SetWindowTextW(g_edEboot, Utf8ToWide(g_cfg.eboot_path).c_str());
    SendMessageW(g_chkVfs, BM_SETCHECK, g_cfg.use_vfs ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(g_chkPvid, BM_SETCHECK, g_cfg.pvid_limit_patch ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(g_chkSong, BM_SETCHECK, g_cfg.song_limit_patch ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(g_chkSprite, BM_SETCHECK, g_cfg.sprite_limit_patch ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(g_chkModule, BM_SETCHECK, g_cfg.module_limit_patch ? BST_CHECKED : BST_UNCHECKED, 0);

    ListView_DeleteAllItems(g_lvMods);
    for (size_t i = 0; i < g_mods.size(); ++i) {
        const auto& m = g_mods[i];
        LVITEMW lvi{};
        lvi.mask = LVIF_TEXT;
        lvi.iItem = (int)i;
        std::wstring prio = std::to_wstring(i + 1);
        lvi.pszText = const_cast<LPWSTR>(prio.c_str());
        ListView_InsertItem(g_lvMods, &lvi);

        std::wstring wname = Utf8ToWide(m.name);
        std::wstring wver  = Utf8ToWide(m.version);
        std::wstring wauth = Utf8ToWide(m.author);
        std::wstring wfold = Utf8ToWide(m.folder);
        ListView_SetItemText(g_lvMods, (int)i, 1, const_cast<LPWSTR>(wname.c_str()));
        ListView_SetItemText(g_lvMods, (int)i, 2, const_cast<LPWSTR>(wver.c_str()));
        ListView_SetItemText(g_lvMods, (int)i, 3, const_cast<LPWSTR>(wauth.c_str()));
        ListView_SetItemText(g_lvMods, (int)i, 4, const_cast<LPWSTR>(wfold.c_str()));
        ListView_SetCheckState(g_lvMods, (int)i, m.enabled ? TRUE : FALSE);
    }
}

static void UpdateModTomlEnabled(const fs::path& mod_toml, bool enabled) {
    std::ifstream in(mod_toml);
    if (!in) return;
    std::vector<std::string> lines;
    std::string line;
    bool replaced = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string clean = Trim(StripComment(line));
        size_t eq = clean.find('=');
        if (eq != std::string::npos && Trim(clean.substr(0, eq)) == "enabled") {
            lines.push_back(std::string("enabled = ") + (enabled ? "true" : "false"));
            replaced = true;
        } else {
            lines.push_back(line);
        }
    }
    in.close();
    if (!replaced) lines.insert(lines.begin(), std::string("enabled = ") + (enabled ? "true" : "false"));
    std::ofstream out(mod_toml, std::ios::trunc);
    for (const auto& l : lines) out << l << "\n";
}

static bool SaveConfigAndMods() {
    g_cfg.game_dir = Trim(GetEditUtf8(g_edGameDir));
    if (g_cfg.game_dir.empty()) g_cfg.game_dir = ".";
    g_cfg.probe_exe = Trim(GetEditUtf8(g_edProbe));
    g_cfg.eboot_path = Trim(GetEditUtf8(g_edEboot));
    g_cfg.use_vfs = (SendMessageW(g_chkVfs, BM_GETCHECK, 0, 0) == BST_CHECKED);
    g_cfg.pvid_limit_patch = (SendMessageW(g_chkPvid, BM_GETCHECK, 0, 0) == BST_CHECKED);
    g_cfg.song_limit_patch = (SendMessageW(g_chkSong, BM_GETCHECK, 0, 0) == BST_CHECKED);
    g_cfg.sprite_limit_patch = (SendMessageW(g_chkSprite, BM_GETCHECK, 0, 0) == BST_CHECKED);
    g_cfg.module_limit_patch = (SendMessageW(g_chkModule, BM_GETCHECK, 0, 0) == BST_CHECKED);

    fs::path mdir = ResolvePath(g_cfg.mods_dir);
    std::vector<std::string> prio;
    for (size_t i = 0; i < g_mods.size(); ++i) {
        g_mods[i].enabled = (ListView_GetCheckState(g_lvMods, (int)i) != 0);
        UpdateModTomlEnabled(mdir / fs::u8path(g_mods[i].folder) / "config.toml", g_mods[i].enabled);
        prio.push_back(g_mods[i].folder);
    }

    std::ofstream out(g_base_dir / "config.toml", std::ios::trunc);
    if (!out) return false;
    out << "# FTModLoader 全局配置文件（由 FTModLoaderGUI 自动保存）\n";
    out << "enabled = true\n";
    out << "game_dir = \"" << EscapeToml(g_cfg.game_dir) << "\"\n";
    out << "mods = \"" << EscapeToml(g_cfg.mods_dir) << "\"\n";
    out << "overlay_dir = \"" << EscapeToml(g_cfg.overlay_dir) << "\"\n";
    out << "priority = [";
    for (size_t i = 0; i < prio.size(); ++i) {
        if (i > 0) out << ", ";
        out << "\"" << EscapeToml(prio[i]) << "\"";
    }
    out << "]\n";
    out << "use_vfs = " << (g_cfg.use_vfs ? "true" : "false") << "\n";
    out << "pvid_limit_patch = " << (g_cfg.pvid_limit_patch ? "true" : "false") << "\n";
    out << "song_limit_patch = " << (g_cfg.song_limit_patch ? "true" : "false") << "\n";
    out << "sprite_limit_patch = " << (g_cfg.sprite_limit_patch ? "true" : "false") << "\n";
    out << "module_limit_patch = " << (g_cfg.module_limit_patch ? "true" : "false") << "\n";
    out << "legacy_bbpatch2 = false\n";
    out << "patch_output = \"ftml_pvid_unlock.bbpatch2\"\n";
    out << "probe_exe = \"" << EscapeToml(g_cfg.probe_exe) << "\"\n";
    out << "eboot_path = \"" << EscapeToml(g_cfg.eboot_path) << "\"\n";
    out << "extra_args = \"" << EscapeToml(g_cfg.extra_args) << "\"\n";
    return (bool)out;
}

static bool BrowseFolder(HWND owner, const wchar_t* title, std::wstring& out_path) {
    BROWSEINFOW bi{};
    bi.hwndOwner = owner;
    bi.lpszTitle = title;
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return false;
    wchar_t buf[MAX_PATH] = {};
    bool ok = SHGetPathFromIDListW(pidl, buf) != FALSE;
    CoTaskMemFree(pidl);
    if (ok) out_path = buf;
    return ok;
}

static bool BrowseFile(HWND owner, const wchar_t* filter, std::wstring& out_path) {
    wchar_t buf[MAX_PATH] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (!GetOpenFileNameW(&ofn)) return false;
    out_path = buf;
    return true;
}

static void RunModLoaderCli(bool prepare_only) {
    if (!SaveConfigAndMods()) {
        MessageBoxW(g_hwnd, L"保存 config.toml 失败！", L"错误", MB_ICONERROR);
        return;
    }
    fs::path cli = g_base_dir / "FTModLoader.exe";
    if (!fs::exists(cli)) {
        MessageBoxW(g_hwnd, L"未找到同目录下的 FTModLoader.exe，请先运行 build.bat 编译。", L"提示", MB_ICONWARNING);
        return;
    }
    if (!prepare_only && g_cfg.probe_exe.empty()) {
        MessageBoxW(g_hwnd, L"请先选择 bb-probe.exe 路径，或点击“仅准备 / 合并数据库”。", L"提示", MB_ICONINFORMATION);
        return;
    }

    SetWindowTextW(g_edLog, L"");
    std::wstring cmd = L"\"" + cli.wstring() + L"\" --config \"" + (g_base_dir / "config.toml").wstring() + L"\"";
    if (prepare_only) cmd += L" --prepare-only";

    AppendLog(L"[GUI] 执行: " + cmd + L"\r\n");

    if (!prepare_only) {
        // Launch asynchronously so game window runs freely without blocking GUI
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
        cmd_buf.push_back(L'\0');
        if (CreateProcessW(nullptr, cmd_buf.data(), nullptr, nullptr, FALSE,
                           0, nullptr, g_base_dir.wstring().c_str(), &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            AppendLog(L"[GUI] 已启动 FTModLoader.exe -> bb-probe.exe！\r\n");
        } else {
            AppendLog(L"[ERR] 启动 FTModLoader.exe 失败！\r\n");
        }
        return;
    }

    // Prepare-only: capture stdout/stderr into log box
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE hRead = nullptr, hWrite = nullptr;
    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) return;
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = hWrite;
    si.hStdError = hWrite;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
    cmd_buf.push_back(L'\0');

    if (CreateProcessW(nullptr, cmd_buf.data(), nullptr, nullptr, TRUE,
                       CREATE_NO_WINDOW, nullptr, g_base_dir.wstring().c_str(), &si, &pi)) {
        CloseHandle(hWrite);
        char buf[1024];
        DWORD nread = 0;
        std::string all_out;
        while (ReadFile(hRead, buf, sizeof(buf) - 1, &nread, nullptr) && nread > 0) {
            all_out.append(buf, nread);
        }
        WaitForSingleObject(pi.hProcess, INFINITE);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        CloseHandle(hRead);

        // Normalize \n -> \r\n for Win32 Edit control
        std::string crlf;
        crlf.reserve(all_out.size() + 64);
        for (size_t i = 0; i < all_out.size(); ++i) {
            if (all_out[i] == '\n' && (i == 0 || all_out[i - 1] != '\r')) crlf += "\r\n";
            else crlf.push_back(all_out[i]);
        }
        AppendLog(Utf8ToWide(crlf));
    } else {
        CloseHandle(hWrite);
        CloseHandle(hRead);
        AppendLog(L"[ERR] 无法运行 FTModLoader.exe！\r\n");
    }
}

static void AddModFromFolder() {
    std::wstring src_w;
    if (!BrowseFolder(g_hwnd, L"选择要添加的 Mod 文件夹（包含 config.toml 或 rom/ 目录）", src_w)) return;
    fs::path src(src_w);
    fs::path mdir = ResolvePath(g_cfg.mods_dir);
    fs::path dst = mdir / src.filename();

    std::error_code ec;
    if (fs::weakly_canonical(src, ec) == fs::weakly_canonical(dst, ec)) {
        AppendLog(L"[GUI] 该文件夹已在 mods 目录中。\r\n");
    } else {
        if (fs::exists(dst, ec)) {
            if (MessageBoxW(g_hwnd, L"mods 目录中已存在同名 Mod，是否覆盖？", L"确认覆盖", MB_YESNO | MB_ICONQUESTION) != IDYES) {
                return;
            }
            fs::remove_all(dst, ec);
        }
        fs::create_directories(mdir, ec);
        fs::copy(src, dst, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
        if (ec) {
            MessageBoxW(g_hwnd, L"复制 Mod 文件夹失败！", L"错误", MB_ICONERROR);
            return;
        }
    }

    // Auto-generate config.toml if missing (common for loose rom/ song packs)
    fs::path mcfg = dst / "config.toml";
    if (!fs::exists(mcfg, ec)) {
        std::ofstream f(mcfg);
        f << "enabled = true\n";
        f << "name = \"" << EscapeToml(dst.filename().u8string()) << "\"\n";
        f << "version = \"1.0\"\n";
        f << "include = [\".\"]\n";
        AppendLog(L"[GUI] 未检测到 config.toml，已自动生成默认配置。\r\n");
    }

    SaveConfigAndMods();
    LoadConfigAndMods();
    SyncUiFromState();
    AppendLog(L"[GUI] 已添加 Mod: " + dst.filename().wstring() + L"\r\n");
}

static void MoveSelectedMod(int delta) {
    int sel = ListView_GetNextItem(g_lvMods, -1, LVNI_SELECTED);
    if (sel < 0) return;
    int dst = sel + delta;
    if (dst < 0 || dst >= (int)g_mods.size()) return;
    for (size_t i = 0; i < g_mods.size(); ++i) {
        g_mods[i].enabled = (ListView_GetCheckState(g_lvMods, (int)i) != 0);
    }
    std::swap(g_mods[sel], g_mods[dst]);
    SyncUiFromState();
    ListView_SetItemState(g_lvMods, dst, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
}

static void DeleteSelectedMod() {
    int sel = ListView_GetNextItem(g_lvMods, -1, LVNI_SELECTED);
    if (sel < 0 || sel >= (int)g_mods.size()) return;
    std::wstring prompt = L"确定要从 mods 目录中删除 \"" + Utf8ToWide(g_mods[sel].name) + L"\" 吗？";
    if (MessageBoxW(g_hwnd, prompt.c_str(), L"确认删除", MB_YESNO | MB_ICONWARNING) != IDYES) return;
    std::error_code ec;
    fs::remove_all(ResolvePath(g_cfg.mods_dir) / fs::u8path(g_mods[sel].folder), ec);
    g_mods.erase(g_mods.begin() + sel);
    SyncUiFromState();
    SaveConfigAndMods();
    AppendLog(L"[GUI] 已删除选中 Mod。\r\n");
}

static HWND MakeCtrl(const wchar_t* cls, const wchar_t* text, DWORD style,
                     int x, int y, int w, int h, HWND parent, int id) {
    HWND hw = CreateWindowExW(0, cls, text, style | WS_CHILD | WS_VISIBLE,
                              x, y, w, h, parent, (HMENU)(intptr_t)id, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(hw, WM_SETFONT, (WPARAM)g_font, TRUE);
    return hw;
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        g_font = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");

        // Top path settings
        MakeCtrl(L"STATIC", L"FT 游戏根目录:", SS_RIGHT, 12, 16, 115, 22, hwnd, 0);
        g_edGameDir = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                                      134, 13, 560, 24, hwnd, (HMENU)(intptr_t)IDC_EDIT_GAMEDIR, nullptr, nullptr);
        SendMessageW(g_edGameDir, WM_SETFONT, (WPARAM)g_font, TRUE);
        MakeCtrl(L"BUTTON", L"浏览...", BS_PUSHBUTTON, 702, 12, 82, 26, hwnd, IDC_BTN_GAMEDIR);

        MakeCtrl(L"STATIC", L"bb-probe.exe:", SS_RIGHT, 12, 48, 115, 22, hwnd, 0);
        g_edProbe = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                                    134, 45, 560, 24, hwnd, (HMENU)(intptr_t)IDC_EDIT_PROBE, nullptr, nullptr);
        SendMessageW(g_edProbe, WM_SETFONT, (WPARAM)g_font, TRUE);
        MakeCtrl(L"BUTTON", L"浏览...", BS_PUSHBUTTON, 702, 44, 82, 26, hwnd, IDC_BTN_PROBE);

        MakeCtrl(L"STATIC", L"eboot.bin (可选):", SS_RIGHT, 12, 80, 115, 22, hwnd, 0);
        g_edEboot = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                                    134, 77, 560, 24, hwnd, (HMENU)(intptr_t)IDC_EDIT_EBOOT, nullptr, nullptr);
        SendMessageW(g_edEboot, WM_SETFONT, (WPARAM)g_font, TRUE);
        MakeCtrl(L"BUTTON", L"浏览...", BS_PUSHBUTTON, 702, 76, 82, 26, hwnd, IDC_BTN_EBOOT);

        // Mod ListView (with checkboxes)
        MakeCtrl(L"STATIC", L"已安装 Mod 列表（勾选启用，越靠上优先级越高）:", 0, 14, 112, 420, 20, hwnd, 0);
        g_lvMods = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
                                   WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                                   14, 134, 626, 230, hwnd, (HMENU)(intptr_t)IDC_LIST_MODS, nullptr, nullptr);
        SendMessageW(g_lvMods, WM_SETFONT, (WPARAM)g_font, TRUE);
        ListView_SetExtendedListViewStyle(g_lvMods, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);

        const wchar_t* cols[] = {L"优先级", L"Mod 名称", L"版本", L"作者", L"文件夹"};
        int widths[] = {68, 220, 72, 120, 140};
        for (int i = 0; i < 5; ++i) {
            LVCOLUMNW lvc{};
            lvc.mask = LVCF_TEXT | LVCF_WIDTH;
            lvc.pszText = const_cast<LPWSTR>(cols[i]);
            lvc.cx = widths[i];
            ListView_InsertColumn(g_lvMods, i, &lvc);
        }

        // Right-side Mod toolbar buttons
        int bx = 650;
        MakeCtrl(L"BUTTON", L"+ 添加 Mod...", BS_PUSHBUTTON, bx, 134, 134, 30, hwnd, IDC_BTN_ADD_MOD);
        MakeCtrl(L"BUTTON", L"↑ 提高优先级",  BS_PUSHBUTTON, bx, 172, 134, 28, hwnd, IDC_BTN_MOVE_UP);
        MakeCtrl(L"BUTTON", L"↓ 降低优先级",  BS_PUSHBUTTON, bx, 206, 134, 28, hwnd, IDC_BTN_MOVE_DOWN);
        MakeCtrl(L"BUTTON", L"刷新列表",      BS_PUSHBUTTON, bx, 246, 134, 28, hwnd, IDC_BTN_REFRESH);
        MakeCtrl(L"BUTTON", L"打开 mods 目录",BS_PUSHBUTTON, bx, 280, 134, 28, hwnd, IDC_BTN_OPEN_MODS);
        MakeCtrl(L"BUTTON", L"删除选中 Mod",  BS_PUSHBUTTON, bx, 334, 134, 28, hwnd, IDC_BTN_DEL_MOD);

        // Runtime Hook Checkboxes
        g_chkVfs    = MakeCtrl(L"BUTTON", L"Runtime VFS（零复制免等待）", BS_AUTOCHECKBOX, 16, 374, 230, 22, hwnd, IDC_CHK_VFS);
        g_chkPvid   = MakeCtrl(L"BUTTON", L"无限 32 位 PVID + 去日期校验", BS_AUTOCHECKBOX, 256, 374, 245, 22, hwnd, IDC_CHK_PVID);
        g_chkSong   = MakeCtrl(L"BUTTON", L"300 首 SaveData 溢出存档",     BS_AUTOCHECKBOX, 512, 374, 240, 22, hwnd, IDC_CHK_SONG);
        g_chkSprite = MakeCtrl(L"BUTTON", L"Sprite Set 扩展 (4096→32768)", BS_AUTOCHECKBOX, 16, 400, 230, 22, hwnd, IDC_CHK_SPRITE);
        g_chkModule = MakeCtrl(L"BUTTON", L"服装/饰品 ID + 多语言 str_array 扩展", BS_AUTOCHECKBOX, 256, 400, 320, 22, hwnd, IDC_CHK_MODULE);

        // Action Buttons
        MakeCtrl(L"BUTTON", L"保存配置",           BS_PUSHBUTTON, 16,  432, 120, 34, hwnd, IDC_BTN_SAVE);
        MakeCtrl(L"BUTTON", L"仅准备 / 合并数据库", BS_PUSHBUTTON, 148, 432, 180, 34, hwnd, IDC_BTN_PREPARE);
        MakeCtrl(L"BUTTON", L"▶ 保存并启动游戏",   BS_DEFPUSHBUTTON, 584, 432, 200, 34, hwnd, IDC_BTN_LAUNCH);

        // Log Box
        g_edLog = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                  WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY | WS_VSCROLL,
                                  14, 476, 770, 120, hwnd, (HMENU)(intptr_t)IDC_EDIT_LOG, nullptr, nullptr);
        SendMessageW(g_edLog, WM_SETFONT, (WPARAM)g_font, TRUE);

        LoadConfigAndMods();
        SyncUiFromState();
        AppendLog(L"欢迎使用 FTModLoader v2.4.1 GUI！点击“+ 添加 Mod...”或直接将 Mod 放入 mods 目录后刷新即可。\r\n");
        return 0;
    }

    case WM_COMMAND: {
        int id = LOWORD(wp);
        std::wstring chosen;
        switch (id) {
        case IDC_BTN_GAMEDIR:
            if (BrowseFolder(hwnd, L"选择 FT (CUSA05030) 原版游戏根目录", chosen))
                SetWindowTextW(g_edGameDir, chosen.c_str());
            break;
        case IDC_BTN_PROBE:
            if (BrowseFile(hwnd, L"可执行文件 (*.exe)\0*.exe\0所有文件 (*.*)\0*.*\0", chosen))
                SetWindowTextW(g_edProbe, chosen.c_str());
            break;
        case IDC_BTN_EBOOT:
            if (BrowseFile(hwnd, L"eboot 文件 (*.bin;*.elf)\0*.bin;*.elf\0所有文件 (*.*)\0*.*\0", chosen))
                SetWindowTextW(g_edEboot, chosen.c_str());
            break;
        case IDC_BTN_ADD_MOD:   AddModFromFolder(); break;
        case IDC_BTN_MOVE_UP:   MoveSelectedMod(-1); break;
        case IDC_BTN_MOVE_DOWN: MoveSelectedMod(1); break;
        case IDC_BTN_REFRESH:
            LoadConfigAndMods();
            SyncUiFromState();
            AppendLog(L"[GUI] 已刷新 Mod 列表。\r\n");
            break;
        case IDC_BTN_OPEN_MODS: {
            fs::path mdir = ResolvePath(g_cfg.mods_dir);
            std::error_code ec;
            fs::create_directories(mdir, ec);
            ShellExecuteW(hwnd, L"open", mdir.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            break;
        }
        case IDC_BTN_DEL_MOD:   DeleteSelectedMod(); break;
        case IDC_BTN_SAVE:
            if (SaveConfigAndMods()) AppendLog(L"[GUI] 已保存 config.toml 与各 Mod 启用状态。\r\n");
            else MessageBoxW(hwnd, L"保存 config.toml 失败！", L"错误", MB_ICONERROR);
            break;
        case IDC_BTN_PREPARE:   RunModLoaderCli(true); break;
        case IDC_BTN_LAUNCH:    RunModLoaderCli(false); break;
        }
        return 0;
    }

    case WM_DESTROY:
        if (g_font) DeleteObject(g_font);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR, int nShow) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    wchar_t exe_path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    g_base_dir = fs::path(exe_path).parent_path();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"FTModLoaderGUIWindow";
    RegisterClassExW(&wc);

    g_hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"FTModLoader v2.4.1 — Project DIVA Future Tone Mod 管理器",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, 814, 646,
        nullptr, nullptr, hInst, nullptr);

    ShowWindow(g_hwnd, nShow);
    UpdateWindow(g_hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CoUninitialize();
    return 0;
}
