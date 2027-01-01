# DesktopIP

原生 Win32 C 编写的桌面 IP 信息挂件：在桌面背景右上角显示本机 IPv4 与两行自定义文字，驻留任务栏右下角托盘，右键可管理。

- 支持 Windows 10 / Windows 11 / Windows Server 2012 R2
- 仅依赖系统 DLL（`ADVAPI32/GDI32/IPHLPAPI/KERNEL32/SHELL32/USER32/msvcrt`），无 UCRT 依赖，单文件约 38 KB
- 事件驱动（网络接口变化通知 + 5 分钟兜底），常驻内存约 3 MB，空闲 CPU 接近 0

## 使用

1. 从 Releases 下载 `DesktopIP.zip`，解压后双击 `DesktopIP.exe`
2. 编辑同目录 `DesktopIP.ini` 的 `Line1=` / `Line2=` 修改两行文字（建议 UTF-8 编码），右键托盘选「重新载入配置」即可生效
3. 右键右下角托盘图标：刷新 IP / 设置两行文字 / 重新载入配置 / 显示桌面挂件（隐藏后恢复）/ 切换桌面挂载方式 / 开机自动启动 / 退出程序

## 说明

- 挂载桌面采用 4 种策略自动切换，并通过屏幕像素自检确认挂件确实可见；若某台机器（如 Server 2012 R2）上未显示，程序会自动换策略，也可右键菜单手动「切换桌面挂载方式」
- 退出、隐藏、切换挂载方式时会触发桌面重绘，避免壁纸层残留旧窗口影像；注意用任务管理器强制结束进程（taskkill /F）来不及重绘，仍可能留残影，请使用托盘「退出程序」
- 排查问题可在命令行执行 `DesktopIP.exe --diag`，会在同目录生成 `DesktopIP-diag.txt`

## 编译

必须使用传统 **msvcrt 版 MinGW-w64**（例如 mingw-builds `win32-seh`），并确保 `gcc` 在 PATH 中：

```bat
build.bat
```

不要使用链接 UCRT 的工具链（如 `zig cc -target x86_64-windows-gnu`），否则 Server 2012 R2 会缺少 `api-ms-win-crt-*.dll`。