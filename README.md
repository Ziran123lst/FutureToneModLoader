# FTModLoader (`futuretonemodloader`)

面向 *Hatsune Miku: Project DIVA Future Tone*（PS4 `CUSA05030` / Windows x64 静态重编译运行库 `bb-probe.exe`）的独立 Mod 加载器与运行库 Hook 套件，旨在将 PC 版 *MegaMix+* **DivaModLoader（0.0.11 / 0.0.12+）** 的核心能力完整移植到 Future Tone，并与主启动器保持完全独立解耦。

---

## 一、项目架构

本项目由两部分协同工作：

1. **外置 Mod 管理器（`FTModLoader/`）**
   - `FTModLoader.exe`（C++17 CLI 核心）：负责解析 DivaModLoader 兼容配置、按优先级合并文本/二进制/FARC 数据库、生成 32 位自定义 PVID 清单与多语言 `str_array` 扩展表，并通过环境变量驱动 `bb-probe.exe`。
   - `FTModLoaderGUI.exe`（原生 Win32 Unicode GUI）：零第三方框架依赖的中文桌面管理器，支持一键导入 Mod 文件夹、勾选启用/禁用、调整加载优先级、切换运行库 Hook 开关与一键启动游戏。
2. **运行库 Hook 补丁（`runtime-hooks/src/`）**
   - 集成于 `futuretone-recomp`（`bb-probe.exe`）内部，覆盖 **54 处经过原版 `eboot.elf` 实测校验的二进制补丁位点** 与零复制 Runtime VFS 文件系统拦截层。

---

## 二、完整制作与移植过程

### 第一阶段：DivaModLoader 兼容层与数据库合并（v1.0 → v2.0）
- **配置与优先级体系**：实现零依赖轻量 TOML 解析器，兼容 `config.toml`、`mods/<Mod>/config.toml`、`enabled`、`priority`（从高到低覆盖）与 `include` 子目录规则。
- **MM+ → FT PS4 路径自动映射**：将 MegaMix+ 常见目录（`rom/`、`rom_steam/`、`rom_steam_en/rom/`、`rom_steam_tw/rom/`、`rom_steam_cn/rom/`）自动映射至 FT 的 `rom_ps4_fix/rom/`、`rom_ps4_fix_en/rom/`、`rom_ps4_fix_tw/rom/` 结构。
- **多格式数据库合并器**：
  - 文本数据库：按键名优先级合并 `mod_pv_db.txt`、`mod_pv_field.txt`、`mod_pv_expression.txt`、`mod_field_data.txt`、`mod_light_param.txt` 等所有 `mod_*.txt`。
  - 二进制数据库（`BinaryDbMerger.hpp`）：支持增量合并 `mod_spr_db.bin`、`mod_aet_db.bin`、`mod_obj_db.bin`、`mod_tex_db.bin`、`mod_mot_db.bin`。
- **零复制 Runtime VFS**：在 `runtime_file.c` 中加入 `BB_MOD_PATHS` 虚拟文件系统拦截，使合并结果与散装 Mod 资源在读盘时按优先级动态覆盖，不再需要复制或硬链接整个原版游戏目录。

### 第二阶段：逆向分析原版 FT（CUSA05030）与 54 处运行库 Hook（v2.1 → v2.3 / Hooks v4 → v6）
针对原版 PS4 `eboot.elf` 逐项定位数据结构与上限校验，在 `runtime_songlimit.c` 中实现与 DivaModLoader 0.0.11 / 0.0.12+ 对齐的 5 大核心扩展（全部 54 处位点均通过离线 ELF 补丁验证）：

1. **32 位无限 PVID 扩容 + 去除 `pv_db` 日期校验**
   - 突破原版 `0..999` 曲目编号限制，扩展至 `0 .. 2,147,483,646`（定位 `0x51a620`/`0x51a629`/`0x51a668` 预留逻辑、`0x51a8c0`/`0x51aa15`/`0x51aa25` 遍历循环与 `0x5305bf` 上限比较），启动时读取 `rom/ftml_extra_pvids.txt` 动态注册所有自定义 PVID。
   - 在 `0x520c30` 写入 6 字节 NOP 绕过 `pv_db` `.date` 校验（对应 DivaModLoader 0.0.12 特性），避免远期日期曲目被游戏静默隐藏。
2. **300 首 SaveData 溢出存档扩展**
   - 拦截 `PvRecord::Init`（`0xe2010`）、`FindOrAllocPvRecord`（`0xe2570`）、自定义/音效查询函数（`0xe42c0`/`0xe4380`/`0xe4420`）以及 4 处奖杯统计循环（`0xe7507`/`0xe76b7`/`0xe78b7`/`0xe7a56`），在不破坏原版存档结构的前提下提供 **+4096 首** 额外曲目成绩持久化。
3. **Sprite Set 上限扩展（4096 → 32768）**
   - Hook `SprDb::parse`（`0x691d10`）并批量修正 `0x688000..0x698000` 区间内 11 处 `0xf0000000` 掩码与 14 处 `0x10000000` 位偏移，解决大型曲包/界面 Mod 触发 Sprite Set 溢出崩溃的问题（并通过 5,000 组往返实测）。
4. **服装/饰品 ID 无限扩展与多语言 `str_array` 注入**
   - 解除 6 处 `0x40b`（`-12..1023`）范围截断（`0xe0dfc`、`0xe0e86`、`0xe2952`、`0xe2af1`、`0xe2bb1`、`0xe3659`）；
   - 拦截 4 处 SaveData 读写入口（`0xe3cb0`/`0xe40f0` 服装与 `0xe3cd0`/`0xe4110` 饰品），超出原版槽位的数据持久化至 `<savedata_root>/ftml_ext_modules.bin`，并修复 2 处免费道具初始化越界（`0xe1cdb`/`0xe1dcb`）；
   - Hook `str_array_get`（`0x1a1440`）并调用游戏语言目录函数（`0x204d80`，返回 `lang2/jp|en|cn|tw`），支持 `mod_str_array.toml` 多语言分组写入（对齐 FT 实测基址偏移：`btn_se +84`、`slide_se +109`、`slidertouch_se +127`、`chainslide_se +134`、`module +136`、`cstm_item +612`）。
5. **`.farc` 服装/饰品表解包合并与重打包（`FarcMerger.hpp`）**
   - 内置 `FArc`（无压缩）与 `FArC`（zlib 压缩）解析与打包器，自动合并 `mod_gm_module_tbl.farc` / `mod_gm_customize_item_tbl.farc`（及散装 `.bin`）至目标表文件。

### 第三阶段：原生 Win32 GUI 与云端静态编译（v2.4）
- 基于纯 Win32 Unicode API（`COMCTL32` + Visual Styles 清单）编写 `FTModLoaderGUI.cpp`，提供中文界面、ListView 复选框启停、优先级上下移动、一键添加 Mod 文件夹（缺失 `config.toml` 时自动生成默认配置）以及实时日志输出窗口。
- 使用 MinGW-w64 静态链接（`-static -static-libgcc -static-libstdc++ -lz`）交叉编译出零第三方 DLL 依赖的 `FTModLoader.exe` 与 `FTModLoaderGUI.exe`。

### 第四阶段：全面审计与关键缺陷修复（v2.4.1 / Hooks v6.1）
在最终全链路复检中定位并修复了 4 个实际问题：
1. **自定义 PVID 索引漏扫**：`WriteExtraPvidsManifest()` 改为扫描全部合并目标（`rom_ps4_fix/rom/pv_db.txt`、`rom/pv_db.txt`、`rom_ps4_fix_en/rom/pv_db.txt`、`rom_ps4_fix_tw/rom/pv_db.txt`）及原始 `mod_pv_db.txt`，确保自定义 PVID 完整写入 `rom/ftml_extra_pvids.txt`。
2. **VFS 双向路径别名补全**：在 `runtime_file.c` 中补齐 `/rom/` ↔ `/rom_ps4_fix[_en|_tw]/rom/` 双向映射，避免合并后数据库与原版请求路径错位。
3. **Windows 子进程启动修正**：将 `std::system()` 替换为原生 `CreateProcessW` + `SetEnvironmentVariableW`，彻底消除 `cmd.exe /c` 吞引号导致含空格路径启动失败的问题。
4. **中文路径与 Unicode 兼容**：统一 `FTModLoader.cpp` 在 Windows 下通过 `CommandLineToArgvW` 与 UTF-8 ↔ UTF-16 转换处理路径及 Mod 文件夹名，避免中文 Windows（CP936/GBK）下路径乱码。

---

## 三、仓库目录结构

```text
.
├── .github/workflows/build.yml   # GitHub Actions 自动编译 Windows x64 可执行文件
├── FTModLoader/
│   ├── FTModLoader.cpp           # Mod 加载器 CLI 核心源码
│   ├── FTModLoaderGUI.cpp        # 原生 Win32 Unicode GUI 源码
│   ├── BinaryDbMerger.hpp        # spr_db / aet_db / obj_db / tex_db / mot_db 合并器
│   ├── FarcMerger.hpp            # FArc / FArC 解包、合并与重打包器
│   ├── FTModLoaderGUI.exe.manifest
│   ├── gui_manifest.rc
│   ├── build.bat                 # Windows (MSYS2 / MinGW / Clang) 一键编译脚本
│   ├── config.toml               # 默认全局配置模板
│   └── mods/ExampleMod/          # 示例 Mod 目录
└── runtime-hooks/
    └── src/                      # 集成到 futuretone-recomp (bb-probe.exe) 的 C 源码
        ├── probe.c
        ├── runtime.h
        ├── runtime_file.c        # Runtime VFS (BB_MOD_PATHS) 与路径别名
        ├── runtime_savedata.c
        └── runtime_songlimit.c   # 54 处 FT CUSA05030 运行库 Hook 实现
```

---

## 四、使用与编译

### 直接使用（Windows x64）
1. 从 Release / Actions Artifact 获取编译好的 `FTModLoader.exe` 与 `FTModLoaderGUI.exe`（并确保 `bb-probe.exe` 已合入 `runtime-hooks/src/` 补丁）。
2. 双击运行 `FTModLoaderGUI.exe`，选择 **FT 游戏根目录** 与 **`bb-probe.exe`** 路径。
3. 点击 **+ 添加 Mod...** 选择解压后的 Mod 文件夹（或直接放入 `mods/` 目录后点击 **刷新列表**）。
4. 勾选所需 Mod 并调整优先级，点击 **▶ 保存并启动游戏** 即可。

### 本地自行编译（MSYS2 MinGW64 / CLANG64）
```bat
cd FTModLoader
build.bat
```

### 云端自动编译（GitHub Actions）
将本仓库推送至 GitHub `main` 分支后，`.github/workflows/build.yml` 会自动在 `windows-latest` 环境中静态编译并上传 `FTModLoader-Win64` 构建产物。
