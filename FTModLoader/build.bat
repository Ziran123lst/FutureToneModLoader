@echo off
setlocal
echo [1/2] Building FTModLoader.exe (CLI core)...
clang++ -std=c++17 -O2 -Wall -Wextra -DHAVE_ZLIB -static -static-libgcc -static-libstdc++ FTModLoader.cpp -lz -lshell32 -o FTModLoader.exe
if %errorlevel% neq 0 (
    echo [WARN] clang++ with zlib failed, trying g++ with zlib...
    g++ -std=c++17 -O2 -Wall -Wextra -DHAVE_ZLIB -static -static-libgcc -static-libstdc++ FTModLoader.cpp -lz -lshell32 -o FTModLoader.exe
)
if %errorlevel% neq 0 (
    echo [WARN] zlib not found, building zero-dependency fallback...
    g++ -std=c++17 -O2 -Wall -Wextra -static -static-libgcc -static-libstdc++ FTModLoader.cpp -lshell32 -o FTModLoader.exe
)
if %errorlevel% neq 0 (
    echo [ERR] Failed to build FTModLoader.exe!
    pause
    exit /b 1
)

echo [2/2] Building FTModLoaderGUI.exe (Win32 GUI)...
clang++ -std=c++17 -O2 -Wall -Wextra -DUNICODE -D_UNICODE -municode -mwindows -static -static-libgcc -static-libstdc++ FTModLoaderGUI.cpp -lcomctl32 -lcomdlg32 -lshell32 -lole32 -luuid -o FTModLoaderGUI.exe
if %errorlevel% neq 0 (
    echo [WARN] clang++ failed, trying g++...
    g++ -std=c++17 -O2 -Wall -Wextra -DUNICODE -D_UNICODE -municode -mwindows -static -static-libgcc -static-libstdc++ FTModLoaderGUI.cpp -lcomctl32 -lcomdlg32 -lshell32 -lole32 -luuid -o FTModLoaderGUI.exe
)
if %errorlevel% neq 0 (
    echo [ERR] Failed to build FTModLoaderGUI.exe!
    pause
    exit /b 1
)
echo [OK] Built FTModLoader.exe and FTModLoaderGUI.exe successfully!
pause
