@echo off
chcp 65001 >nul
rem 需要传统 msvcrt 版 MinGW-w64 (gcc) 在 PATH 中（如 mingw-builds win32-seh）
rem 不要用链接 UCRT 的工具链（如 zig windows-gnu），否则 Server2012 R2 会缺少 api-ms-win-crt-*.dll
gcc -mwindows -Os -s -municode -Wall -Wextra -D_WIN32_WINNT=0x0601 -o DesktopIP.exe DesktopIP.c -lshell32 -liphlpapi -lws2_32 -ladvapi32 -luser32 -lgdi32 -lkernel32
if errorlevel 1 (
    echo 编译失败：请安装 MinGW-w64 并确保 gcc 在 PATH 中
    exit /b 1
)
echo 编译成功：DesktopIP.exe
