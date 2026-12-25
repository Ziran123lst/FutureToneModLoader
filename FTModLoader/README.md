# FTModLoader v2.4 (含原生 Win32 GUI — Project DIVA Future Tone CUSA05030)

独立运行的 DivaModLoader 风格 Mod 管理器（含图形界面 `FTModLoaderGUI.exe` 与命令行核心 `FTModLoader.exe`），配套 `futuretone-recomp-dml-hooks-v6` 使用。

## 1. 编译
在 MSYS2 CLANG64 或 MINGW64 终端中运行 `build.bat`（一键编译 `FTModLoader.exe` 和 `FTModLoaderGUI.exe`）。

## 2. 如何添加与启用 Mod
1. 双击打开 **`FTModLoaderGUI.exe`**。
2. 首次使用时，在顶部选择：
   - **FT 游戏根目录**：包含 `rom_ps4_fix/`、`eboot.bin` 的原版游戏目录；
   - **bb-probe.exe**：你重新编译好的带 v6 Hook 的 `bb-probe.exe`。
3. **添加 Mod**（两种方式任选其一）：
   - **方式 A（推荐）**：把下载的 MM+ / FT Mod 压缩包解压后，在界面右侧点击 **`+ 添加 Mod...`** 选择解压出来的文件夹（即使没有 `config.toml`，只要里面有 `rom/` 目录，GUI 会自动补全默认 `config.toml`）；
   - **方式 B**：点击 **`打开 mods 目录`**，把解压好的 Mod 文件夹直接放进 `mods/` 下（目录结构如 `mods/你的曲包/config.toml` + `mods/你的曲包/rom/mod_pv_db.txt`），然后点击 **`刷新列表`**。
4. 在列表中勾选要启用的 Mod，并用 **`↑ 提高优先级`** / **`↓ 降低优先级`** 调整顺序（越靠上优先级越高）。
5. 点击右下角 **`▶ 保存并启动游戏`** 即可自动合并所有数据库、配置 Runtime VFS 与 4 大引擎 Hook 并启动游戏。
