/*
 * DesktopIP - 桌面背景信息挂件 (Win10 / Win11 / Server2012)
 * 原生 Win32 C，无第三方运行时依赖；事件驱动，空闲 CPU ~0，内存约 2~4 MB。
 *
 * 功能：
 *   - 将信息窗口嵌入桌面背景层（WorkerW，位于桌面图标之下）
 *   - 右上角显示本机 IPv4 地址 + 两行自定义文字
 *   - 托盘图标驻留任务栏右下角，右键菜单：刷新 IP / 设置文字 / 开机自启 / 退出
 *   - 配置保存在 EXE 同目录 DesktopIP.ini
 *
 * 编译（必须使用链接 msvcrt.dll 的传统 MinGW-w64，如 mingw-builds win32-seh）：
 *   gcc -mwindows -Os -s -municode -Wall -Wextra -D_WIN32_WINNT=0x0601 \
 *       -o DesktopIP.exe DesktopIP.c \
 *       -lshell32 -liphlpapi -lws2_32 -ladvapi32 -luser32 -lgdi32 -lkernel32
 * 注意：不要用链接 UCRT 的工具链（如 zig cc -target windows-gnu），
 * 否则 Server2012 R2 启动会报丢失 api-ms-win-crt-*-l1-1-0.dll。
 */

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <wchar.h>
#include <stdlib.h>
#include <string.h>

#define APP_NAME        L"DesktopIP"
#define MUTEX_NAME      L"DesktopIPOverlay_SingleInstance_v1"
#define RUN_KEY         L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define INI_FILE        L"DesktopIP.ini"

#define WM_TRAYICON     (WM_APP + 1)
#define WM_APP_REFRESH  (WM_APP + 2)
#define WM_APP_RELOAD   (WM_APP + 3)

#define IDM_REFRESH     1001
#define IDM_SETTINGS    1002
#define IDM_AUTOSTART   1003
#define IDM_EXIT        1004
#define IDM_VISIBILITY  1005
#define IDM_RELOAD      1006

#define IDC_EDIT1       2001
#define IDC_EDIT2       2002
#define IDC_BTN_SAVE    2003
#define IDC_BTN_CANCEL  2004
#define IDC_LBL1        2005
#define IDC_LBL2        2006

#define PANEL_COLOR     RGB(18, 24, 34)       /* 深色面板 */
#define BORDER_COLOR    RGB(96, 128, 168)
#define TEXT_IP_COLOR   RGB(240, 248, 255)
#define TEXT_CUS_COLOR  RGB(196, 216, 240)
#define PAD_X           16
#define PAD_Y           10
#define LINE_H          30
#define MARGIN_RIGHT    18
#define MARGIN_TOP      16
#define MAX_LINE_CHARS  255
#define MAX_IP_CHARS    511

static HINSTANCE        g_hInst = NULL;
static HWND             g_hwndMsg = NULL;       /* 隐藏消息/托盘窗口 */
static HWND             g_hwndDesktop = NULL;   /* 嵌入桌面的绘制窗口 */
static HWND             g_hwndSettings = NULL;
static HANDLE           g_hIpNotify = NULL;
static UINT             g_taskbarCreated = 0;
static WCHAR            g_line1[MAX_LINE_CHARS + 1] = L"";
static WCHAR            g_line2[MAX_LINE_CHARS + 1] = L"";
static WCHAR            g_ipText[MAX_IP_CHARS + 1] = L"IP: 正在获取...";
static HFONT            g_font = NULL;
static BOOL             g_overlayHidden = FALSE;  /* 用户主动隐藏桌面挂件 */

/* ---------------- 工具函数 ---------------- */

static void GetIniPath(WCHAR *path, DWORD cch)
{
    DWORD n = GetModuleFileNameW(NULL, path, cch);
    if (n == 0 || n >= cch) {
        wcscpy_s(path, cch, INI_FILE);
        return;
    }
    WCHAR *sep = wcsrchr(path, L'\\');
    if (sep) {
        *(sep + 1) = L'\0';
        wcscat_s(path, cch, INI_FILE);
    } else {
        wcscpy_s(path, cch, INI_FILE);
    }
}

/* 自读写 UTF-8 ini：避免 GetPrivateProfileStringW 各系统对无 BOM UTF-8 的解析差异 */
static void TrimCRLF(WCHAR *s)
{
    size_t n = wcslen(s);
    while (n > 0 && (s[n - 1] == L'\r' || s[n - 1] == L'\n' || s[n - 1] == L' ' || s[n - 1] == L'\t'))
        s[--n] = L'\0';
}

static void LoadConfig(void)
{
    WCHAR ini[MAX_PATH];
    GetIniPath(ini, MAX_PATH);
    HANDLE h = CreateFileW(ini, GENERIC_READ, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD size = GetFileSize(h, NULL);
    if (size == 0 || size > 65536) { CloseHandle(h); return; }
    char *raw = (char *)malloc(size + 4);
    if (!raw) { CloseHandle(h); return; }
    DWORD rd = 0;
    if (!ReadFile(h, raw, size, &rd, NULL)) rd = 0;
    CloseHandle(h);
    raw[rd] = '\0'; raw[rd + 1] = '\0'; raw[rd + 2] = '\0'; raw[rd + 3] = '\0';

    int skip = 0;
    UINT code = CP_UTF8;
    if (rd >= 3 && (BYTE)raw[0] == 0xEF && (BYTE)raw[1] == 0xBB && (BYTE)raw[2] == 0xBF) {
        skip = 3;
    } else if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw, (int)rd, NULL, 0) <= 0) {
        code = CP_ACP;  /* 兼容用户用 GBK 保存的 ini */
    }

    int wlen = MultiByteToWideChar(code, 0, raw + skip, (int)(rd - skip), NULL, 0);
    if (wlen > 0) {
        WCHAR *tmp = (WCHAR *)malloc((wlen + 1) * sizeof(WCHAR));
        if (tmp) {
            MultiByteToWideChar(code, 0, raw + skip, (int)(rd - skip), tmp, wlen);
            tmp[wlen] = L'\0';
            WCHAR *line = tmp;
            while (*line) {
                WCHAR *next = wcschr(line, L'\n');
                if (next) *next = L'\0';
                TrimCRLF(line);
                WCHAR *p = line;
                while (*p == L' ' || *p == L'\t') ++p;
                if (_wcsnicmp(p, L"Line1=", 6) == 0)
                    wcsncpy_s(g_line1, MAX_LINE_CHARS + 1, p + 6, MAX_LINE_CHARS);
                else if (_wcsnicmp(p, L"Line2=", 6) == 0)
                    wcsncpy_s(g_line2, MAX_LINE_CHARS + 1, p + 6, MAX_LINE_CHARS);
                line = next ? next + 1 : line + wcslen(line);
            }
            free(tmp);
        }
    }
    free(raw);
}

static void SaveConfig(void)
{
    WCHAR ini[MAX_PATH];
    GetIniPath(ini, MAX_PATH);
    WCHAR content[2 * (MAX_LINE_CHARS + 1) + 64];
    swprintf_s(content, 2 * (MAX_LINE_CHARS + 1) + 64,
               L"[Desktop]\r\nLine1=%s\r\nLine2=%s\r\n", g_line1, g_line2);
    int n = WideCharToMultiByte(CP_UTF8, 0, content, -1, NULL, 0, NULL, NULL);
    if (n <= 0) return;
    char *utf8 = (char *)malloc(n);
    if (!utf8) return;
    WideCharToMultiByte(CP_UTF8, 0, content, -1, utf8, n, NULL, NULL);

    HANDLE h = CreateFileW(ini, GENERIC_WRITE, 0, NULL,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        const BYTE bom[3] = { 0xEF, 0xBB, 0xBF };
        DWORD wr = 0;
        WriteFile(h, bom, 3, &wr, NULL);
        WriteFile(h, utf8, (DWORD)(n - 1), &wr, NULL);
        CloseHandle(h);
    }
    free(utf8);
}

static BOOL IsAutoStartEnabled(void)
{
    HKEY hKey = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_QUERY_VALUE, &hKey) != ERROR_SUCCESS)
        return FALSE;
    DWORD type = 0, size = 0;
    LONG rc = RegQueryValueExW(hKey, APP_NAME, NULL, &type, NULL, &size);
    RegCloseKey(hKey);
    return (rc == ERROR_SUCCESS && type == REG_SZ);
}

static void SetAutoStart(BOOL enable)
{
    HKEY hKey = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_SET_VALUE, &hKey) != ERROR_SUCCESS)
        return;
    if (enable) {
        WCHAR exe[MAX_PATH];
        WCHAR cmd[MAX_PATH + 4];
        if (GetModuleFileNameW(NULL, exe, MAX_PATH) > 0) {
            swprintf_s(cmd, MAX_PATH + 4, L"\"%s\"", exe);
            RegSetValueExW(hKey, APP_NAME, 0, REG_SZ, (const BYTE *)cmd,
                           (DWORD)((wcslen(cmd) + 1) * sizeof(WCHAR)));
        }
    } else {
        RegDeleteValueW(hKey, APP_NAME);
    }
    RegCloseKey(hKey);
}

/* ---------------- IP 地址获取 ---------------- */

typedef struct {
    BYTE  b[4];
    int   score;
} IP_CANDIDATE;

static void FormatIPv4(const BYTE b[4], WCHAR *out, DWORD cch)
{
    swprintf_s(out, cch, L"%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
}

static int IsVirtualName(const WCHAR *name)
{
    static const WCHAR *keys[] = {
        L"vEthernet", L"Virtual", L"VMware", L"VirtualBox",
        L"Teredo", L"Loopback", L"Hamachi", L"Hyper-V", L"WSL"
    };
    WCHAR lower[256];
    wcsncpy_s(lower, 256, name, 255);
    lower[255] = L'\0';
    CharLowerBuffW(lower, (DWORD)wcslen(lower));
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
        WCHAR k[32];
        wcsncpy_s(k, 32, keys[i], 31);
        k[31] = L'\0';
        CharLowerBuffW(k, (DWORD)wcslen(k));
        if (wcsstr(lower, k)) return 1;
    }
    return 0;
}

static void RefreshIpText(void)
{
    ULONG size = 0;
    /* 第一次调用获取所需缓冲区大小 */
    GetAdaptersAddresses(AF_INET,
        GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
        NULL, NULL, &size);
    if (size == 0) {
        wcscpy_s(g_ipText, MAX_IP_CHARS + 1, L"IP: 未检测到网络连接");
        return;
    }

    IP_ADAPTER_ADDRESSES *buf = (IP_ADAPTER_ADDRESSES *)malloc(size);
    if (!buf) {
        wcscpy_s(g_ipText, MAX_IP_CHARS + 1, L"IP: 内存不足");
        return;
    }

    ULONG rc = GetAdaptersAddresses(AF_INET,
        GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
        NULL, buf, &size);

    IP_CANDIDATE items[24];
    int count = 0;

    if (rc == NO_ERROR) {
        for (IP_ADAPTER_ADDRESSES *a = buf; a && count < 24; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp) continue;
            int hasGateway = (a->FirstGatewayAddress != NULL) ? 1 : 0;
            int virt = IsVirtualName(a->FriendlyName ? a->FriendlyName : L"");
            for (IP_ADAPTER_UNICAST_ADDRESS *u = a->FirstUnicastAddress; u && count < 24; u = u->Next) {
                if (u->Address.lpSockaddr->sa_family != AF_INET) continue;
                const SOCKADDR_IN *sin = (const SOCKADDR_IN *)u->Address.lpSockaddr;
                const BYTE *b = (const BYTE *)&sin->sin_addr.S_un.S_addr;
                /* 跳过 0.0.0.0、127.x、169.254.x */
                if (b[0] == 0 || b[0] == 127 || (b[0] == 169 && b[1] == 254)) continue;
                items[count].b[0] = b[0];
                items[count].b[1] = b[1];
                items[count].b[2] = b[2];
                items[count].b[3] = b[3];
                items[count].score = hasGateway * 4 + (virt ? 0 : 2);
                count++;
            }
        }
    }
    free(buf);

    /* 简单插入排序：有默认网关、非虚拟网卡优先，同分保持原序 */
    for (int i = 1; i < count; ++i) {
        IP_CANDIDATE key = items[i];
        int j = i - 1;
        while (j >= 0 && items[j].score < key.score) {
            items[j + 1] = items[j];
            --j;
        }
        items[j + 1] = key;
    }

    /* 去重：同一 IP 可能出现在多个虚拟/物理网卡上 */
    int unique[24];
    int uniqCount = 0;
    for (int i = 0; i < count; ++i) {
        int dup = 0;
        for (int j = 0; j < uniqCount; ++j) {
            const IP_CANDIDATE *p = &items[unique[j]];
            if (p->b[0] == items[i].b[0] && p->b[1] == items[i].b[1] &&
                p->b[2] == items[i].b[2] && p->b[3] == items[i].b[3]) {
                dup = 1;
                break;
            }
        }
        if (!dup) unique[uniqCount++] = i;
    }

    WCHAR out[MAX_IP_CHARS + 1] = L"IP: ";
    size_t pos = wcslen(out);
    if (uniqCount == 0) {
        wcscat_s(out, MAX_IP_CHARS + 1, L"未检测到网络连接");
    } else {
        int show = uniqCount < 3 ? uniqCount : 3;
        for (int i = 0; i < show; ++i) {
            WCHAR ip[20];
            FormatIPv4(items[unique[i]].b, ip, 20);
            if (i > 0) wcscat_s(out, MAX_IP_CHARS + 1, L" | ");
            if (pos + wcslen(ip) + 4 < MAX_IP_CHARS)
                wcscat_s(out, MAX_IP_CHARS + 1, ip);
            pos += wcslen(ip) + 3;
        }
    }
    wcscpy_s(g_ipText, MAX_IP_CHARS + 1, out);
}

/* 网络接口变化回调（系统线程），只投递消息，不做 UI 操作 */
static VOID NETIOAPI_API_ IpChangeCallback(PVOID Context,
                                           PMIB_IPINTERFACE_ROW Row,
                                           MIB_NOTIFICATION_TYPE NotificationType)
{
    (void)Context; (void)Row; (void)NotificationType;
    if (g_hwndMsg) PostMessageW(g_hwndMsg, WM_APP_REFRESH, 0, 0);
}

/* ---------------- 桌面嵌入 ---------------- */

static BOOL CALLBACK EnumDefViewParentProc(HWND hwnd, LPARAM lParam)
{
    if (FindWindowExW(hwnd, NULL, L"SHELLDLL_DefView", NULL)) {
        *(HWND *)lParam = hwnd;
        return FALSE;
    }
    return TRUE;
}

/* 0x052C 让 Explorer 创建 WorkerW 桌面层（仅新建挂件时调用一次，避免重复创建层） */
static void InitDesktopLayer(void)
{
    HWND progman = FindWindowW(L"Progman", NULL);
    if (!progman) return;
    SendMessageTimeoutW(progman, 0x052C, 0, 1, SMTO_NORMAL, 1000, NULL);
    SendMessageTimeoutW(progman, 0x052C, 0, 0, SMTO_NORMAL, 1000, NULL);
}

static HWND FindDesktopLayer(void)
{
    HWND progman = FindWindowW(L"Progman", NULL);
    if (!progman) return NULL;

    HWND defParent = NULL;
    EnumWindows(EnumDefViewParentProc, (LPARAM)&defParent);

    if (defParent && defParent != progman) {
        /* Win10/11：DefView 在 WorkerW 内，取其后那层 WorkerW（图标之下、壁纸之上） */
        HWND worker = FindWindowExW(NULL, defParent, L"WorkerW", NULL);
        return worker ? worker : defParent;
    }
    /* Server2012 R2：DefView 直接在 Progman 下，必须挂 Progman 并置底；
       若误挂到 Progman 之后的 WorkerW，会被 Progman 绘制的壁纸盖住。 */
    return progman;
}

/* 创建并挂接到当前桌面层 */
static BOOL CreateOverlayWindow(void)
{
    InitDesktopLayer();
    g_hwndDesktop = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
        L"DesktopIPOverlayClass", APP_NAME, WS_POPUP,
        0, 0, 100, 40, NULL, NULL, g_hInst, NULL);
    if (!g_hwndDesktop) return FALSE;

    HWND layer = FindDesktopLayer();
    SetParent(g_hwndDesktop, layer ? layer : HWND_DESKTOP);
    /* Server2012 等系统上保证位于图标层之下，不出现在 Alt-Tab */
    SetWindowPos(g_hwndDesktop, HWND_BOTTOM, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    PostMessageW(g_hwndDesktop, WM_APP_REFRESH, 0, 0);
    return TRUE;
}

/* Explorer 重启后 WorkerW/Progman 会重建并销毁原子窗口，此处检测并恢复挂件 */
static void EnsureDesktopOverlay(void)
{
    if (g_overlayHidden) return;

    if (g_hwndDesktop && IsWindow(g_hwndDesktop)) {
        HWND parent = GetAncestor(g_hwndDesktop, GA_PARENT);
        HWND expected = FindDesktopLayer();
        if (expected && parent == expected && IsWindow(parent)) {
            if (!IsWindowVisible(g_hwndDesktop))
                ShowWindow(g_hwndDesktop, SW_SHOW);
            return;
        }
        if (expected) {
            SetParent(g_hwndDesktop, expected);
            SetWindowPos(g_hwndDesktop, HWND_BOTTOM, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            PostMessageW(g_hwndDesktop, WM_APP_REFRESH, 0, 0);
            return;
        }
        DestroyWindow(g_hwndDesktop);
        g_hwndDesktop = NULL;
    }
    CreateOverlayWindow();
}

/* ---------------- 桌面绘制窗口 ---------------- */

static void ResizeDesktopWindow(void)
{
    HDC hdc = GetDC(g_hwndDesktop);
    HFONT old = SelectObject(hdc, g_font);
    const WCHAR *lines[3] = { g_ipText, g_line1, g_line2 };
    int maxW = 220;
    int visible = 0;
    for (int i = 0; i < 3; ++i) {
        if (lines[i] && lines[i][0]) {
            SIZE sz;
            GetTextExtentPoint32W(hdc, lines[i], (int)wcslen(lines[i]), &sz);
            if (sz.cx + PAD_X * 2 > maxW) maxW = sz.cx + PAD_X * 2;
            ++visible;
        }
    }
    SelectObject(hdc, old);
    ReleaseDC(g_hwndDesktop, hdc);

    int screenW = GetSystemMetrics(SM_CXSCREEN);
    int screenH = GetSystemMetrics(SM_CYSCREEN);
    if (maxW > screenW - 40) maxW = screenW - 40;
    int height = PAD_Y * 2 + (visible > 0 ? visible * LINE_H : LINE_H);
    int x = screenW - maxW - MARGIN_RIGHT;
    int y = MARGIN_TOP;
    if (x < 0) x = 0;
    if (height > screenH - MARGIN_TOP * 2) height = screenH - MARGIN_TOP * 2;

    SetWindowPos(g_hwndDesktop, NULL, x, y, maxW, height,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    /* 用窗口区域实现圆角与四角穿透，避免依赖 Server2012 R2 上不稳定的跨进程分层窗口 */
    HRGN rgn = CreateRoundRectRgn(0, 0, maxW, height, 14, 14);
    if (rgn) SetWindowRgn(g_hwndDesktop, rgn, TRUE);
}

static LRESULT CALLBACK DesktopWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_APP_REFRESH:
        RefreshIpText();
        ResizeDesktopWindow();
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;

    case WM_APP_RELOAD:
        LoadConfig();
        ResizeDesktopWindow();
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);
        HBRUSH panelBrush = CreateSolidBrush(PANEL_COLOR);
        FillRect(hdc, &rc, panelBrush);
        HPEN pen = CreatePen(PS_SOLID, 1, BORDER_COLOR);
        HBRUSH oldBrush = (HBRUSH)SelectObject(hdc, GetStockObject(NULL_BRUSH));
        HPEN oldPen = (HPEN)SelectObject(hdc, pen);
        RoundRect(hdc, 0, 0, rc.right, rc.bottom, 14, 14);
        SelectObject(hdc, oldBrush);
        SelectObject(hdc, oldPen);
        DeleteObject(panelBrush);
        DeleteObject(pen);

        SetBkMode(hdc, TRANSPARENT);
        HFONT oldFont = (HFONT)SelectObject(hdc, g_font);
        const WCHAR *lines[3] = { g_ipText, g_line1, g_line2 };
        int y = PAD_Y;
        for (int i = 0; i < 3; ++i) {
            if (!lines[i] || !lines[i][0]) continue;
            SetTextColor(hdc, i == 0 ? TEXT_IP_COLOR : TEXT_CUS_COLOR);
            RECT lineRect = { PAD_X, y, rc.right - PAD_X, y + LINE_H };
            DrawTextW(hdc, lines[i], -1, &lineRect,
                      DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS | DT_NOPREFIX);
            y += LINE_H;
        }
        SelectObject(hdc, oldFont);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/* ---------------- 托盘图标与菜单 ---------------- */

static void ShowTrayMenu(void)
{
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, IDM_REFRESH, L"刷新 IP(&R)");
    AppendMenuW(menu, MF_STRING, IDM_SETTINGS, L"设置两行文字(&S)...");
    AppendMenuW(menu, MF_STRING, IDM_RELOAD, L"重新载入配置(&L)");
    AppendMenuW(menu, MF_STRING | (g_overlayHidden ? 0 : MF_CHECKED),
                IDM_VISIBILITY, L"显示桌面挂件(&V)");
    AppendMenuW(menu, MF_STRING | (IsAutoStartEnabled() ? MF_CHECKED : 0),
                IDM_AUTOSTART, L"开机自动启动(&A)");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, IDM_EXIT, L"退出程序(&X)");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(g_hwndMsg);
    UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                              pt.x, pt.y, 0, g_hwndMsg, NULL);
    PostMessageW(g_hwndMsg, WM_NULL, 0, 0);
    DestroyMenu(menu);

    switch (cmd) {
    case IDM_REFRESH:
        PostMessageW(g_hwndMsg, WM_APP_REFRESH, 0, 0);
        break;
    case IDM_SETTINGS:
        if (g_hwndSettings) {
            SetForegroundWindow(g_hwndSettings);
        } else {
            int x = (GetSystemMetrics(SM_CXSCREEN) - 380) / 2;
            int y = (GetSystemMetrics(SM_CYSCREEN) - 200) / 2;
            HWND h = CreateWindowExW(WS_EX_DLGMODALFRAME, L"DesktopIPSettingsClass",
                                     L"桌面显示设置",
                                     WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
                                     x, y, 380, 200, NULL, NULL, g_hInst, NULL);
            if (h) SetForegroundWindow(h);
        }
        break;
    case IDM_RELOAD:
        LoadConfig();
        if (g_hwndDesktop && IsWindow(g_hwndDesktop))
            PostMessageW(g_hwndDesktop, WM_APP_REFRESH, 0, 0);
        break;
    case IDM_VISIBILITY:
        g_overlayHidden = !g_overlayHidden;
        if (g_overlayHidden) {
            if (g_hwndDesktop && IsWindow(g_hwndDesktop))
                ShowWindow(g_hwndDesktop, SW_HIDE);
        } else {
            if (g_hwndDesktop && IsWindow(g_hwndDesktop))
                ShowWindow(g_hwndDesktop, SW_SHOW);
            EnsureDesktopOverlay();
            if (g_hwndDesktop && IsWindow(g_hwndDesktop))
                PostMessageW(g_hwndDesktop, WM_APP_REFRESH, 0, 0);
        }
        break;
    case IDM_AUTOSTART:
        SetAutoStart(!IsAutoStartEnabled());
        break;
    case IDM_EXIT:
        PostMessageW(g_hwndMsg, WM_CLOSE, 0, 0);
        break;
    }
}

static BOOL AddTrayIcon(void)
{
    NOTIFYICONDATAW nid;
    ZeroMemory(&nid, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_hwndMsg;
    nid.uID = 1;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = WM_TRAYICON;
    nid.hIcon = LoadIconW(NULL, IDI_INFORMATION);
    wcscpy_s(nid.szTip, 128, L"桌面 IP 信息 · 右键设置/退出");
    return Shell_NotifyIconW(NIM_ADD, &nid);
}

static void RemoveTrayIcon(void)
{
    NOTIFYICONDATAW nid;
    ZeroMemory(&nid, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_hwndMsg;
    nid.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &nid);
}

static LRESULT CALLBACK MsgWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (g_taskbarCreated && msg == g_taskbarCreated) {
        AddTrayIcon();
        EnsureDesktopOverlay();
        return 0;
    }
    switch (msg) {
    case WM_TRAYICON:
        if (wParam == 1 && (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU))
            ShowTrayMenu();
        else if (wParam == 1 && lParam == WM_LBUTTONDBLCLK)
            PostMessageW(g_hwndMsg, WM_APP_REFRESH, 0, 0);
        return 0;

    case WM_APP_REFRESH:
        if (g_hwndDesktop && IsWindow(g_hwndDesktop))
            PostMessageW(g_hwndDesktop, WM_APP_REFRESH, 0, 0);
        return 0;

    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        RemoveTrayIcon();
        if (g_hIpNotify) {
            CancelMibChangeNotify2(g_hIpNotify);
            g_hIpNotify = NULL;
        }
        KillTimer(hwnd, 1);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/* ---------------- 设置窗口 ---------------- */

static LRESULT CALLBACK SettingsWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_CREATE: {
        HFONT font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
        HWND lbl1 = CreateWindowExW(0, L"Static", L"自定义第 1 行：",
            WS_CHILD | WS_VISIBLE, 16, 18, 120, 22, hwnd, (HMENU)IDC_LBL1, g_hInst, NULL);
        HWND lbl2 = CreateWindowExW(0, L"Static", L"自定义第 2 行：",
            WS_CHILD | WS_VISIBLE, 16, 56, 120, 22, hwnd, (HMENU)IDC_LBL2, g_hInst, NULL);
        HWND ed1 = CreateWindowExW(WS_EX_CLIENTEDGE, L"Edit", g_line1,
            WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 136, 16, 216, 24, hwnd,
            (HMENU)IDC_EDIT1, g_hInst, NULL);
        HWND ed2 = CreateWindowExW(WS_EX_CLIENTEDGE, L"Edit", g_line2,
            WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 136, 54, 216, 24, hwnd,
            (HMENU)IDC_EDIT2, g_hInst, NULL);
        CreateWindowExW(0, L"Button", L"保存", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
            176, 104, 80, 28, hwnd, (HMENU)IDC_BTN_SAVE, g_hInst, NULL);
        CreateWindowExW(0, L"Button", L"取消", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            272, 104, 80, 28, hwnd, (HMENU)IDC_BTN_CANCEL, g_hInst, NULL);
        SendMessageW(lbl1, WM_SETFONT, (WPARAM)font, TRUE);
        SendMessageW(lbl2, WM_SETFONT, (WPARAM)font, TRUE);
        SendMessageW(ed1, WM_SETFONT, (WPARAM)font, TRUE);
        SendMessageW(ed2, WM_SETFONT, (WPARAM)font, TRUE);
        g_hwndSettings = hwnd;
        return 0;
    }
    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDC_BTN_SAVE:
        case IDOK:
            GetWindowTextW(GetDlgItem(hwnd, IDC_EDIT1), g_line1, MAX_LINE_CHARS + 1);
            GetWindowTextW(GetDlgItem(hwnd, IDC_EDIT2), g_line2, MAX_LINE_CHARS + 1);
            SaveConfig();
            if (g_hwndDesktop && IsWindow(g_hwndDesktop))
                PostMessageW(g_hwndDesktop, WM_APP_RELOAD, 0, 0);
            DestroyWindow(hwnd);
            return 0;
        case IDC_BTN_CANCEL:
        case IDCANCEL:
            DestroyWindow(hwnd);
            return 0;
        }
        return 0;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        g_hwndSettings = NULL;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/* ---------------- 入口 ---------------- */

static BOOL RegisterClasses(void)
{
    WNDCLASSW msgClass = { 0 };
    msgClass.lpfnWndProc = MsgWndProc;
    msgClass.hInstance = g_hInst;
    msgClass.lpszClassName = L"DesktopIPMsgClass";
    if (!RegisterClassW(&msgClass)) return FALSE;

    WNDCLASSW deskClass = { 0 };
    deskClass.lpfnWndProc = DesktopWndProc;
    deskClass.hInstance = g_hInst;
    deskClass.lpszClassName = L"DesktopIPOverlayClass";
    if (!RegisterClassW(&deskClass)) return FALSE;

    WNDCLASSW setClass = { 0 };
    setClass.lpfnWndProc = SettingsWndProc;
    setClass.hInstance = g_hInst;
    setClass.lpszClassName = L"DesktopIPSettingsClass";
    setClass.hCursor = LoadCursorW(NULL, IDC_ARROW);
    setClass.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    if (!RegisterClassW(&setClass)) return FALSE;
    return TRUE;
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrev, PWSTR cmdLine, int nCmdShow)
{
    (void)hPrev; (void)cmdLine; (void)nCmdShow;
    FreeConsole();   /* 兜底：即使被控制台父进程附加，也不显示黑色控制台窗口 */
    g_hInst = hInst;

    HANDLE hMutex = CreateMutexW(NULL, TRUE, MUTEX_NAME);
    if (hMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(hMutex);
        return 0;
    }
    SetProcessDPIAware();

    if (!RegisterClasses()) return 1;
    LoadConfig();
    RefreshIpText();

    g_font = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                         DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                         CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");

    /* 隐藏消息/托盘窗口：不能用 HWND_MESSAGE，否则收不到 TaskbarCreated 广播 */
    g_hwndMsg = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                L"DesktopIPMsgClass", APP_NAME, WS_POPUP,
                                0, 0, 0, 0, NULL, NULL, hInst, NULL);
    if (!g_hwndMsg) return 1;

    /* 桌面绘制窗口：普通 GDI 子窗口 + 圆角区域，兼容 Win10/Win11/Server2012 R2 */
    if (!CreateOverlayWindow()) return 1;

    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    AddTrayIcon();

    /* 事件驱动：网络变化立即刷新；5 分钟兜底一次，空闲 CPU 接近 0 */
    NotifyIpInterfaceChange(AF_INET, IpChangeCallback, NULL, FALSE, &g_hIpNotify);
    SetTimer(g_hwndMsg, 1, 300000, NULL);

    /*  Trim 工作集，常驻内存回落到实际私有内存水平（约 3 MB） */
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (msg.message == WM_TIMER && msg.wParam == 1) {
            EnsureDesktopOverlay();
            if (g_hwndDesktop && IsWindow(g_hwndDesktop))
                PostMessageW(g_hwndDesktop, WM_APP_REFRESH, 0, 0);
            continue;
        }
        /* 让设置窗口支持 Enter 保存 / Esc 取消 */
        if (g_hwndSettings && IsDialogMessageW(g_hwndSettings, &msg))
            continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (g_font) DeleteObject(g_font);
    if (hMutex) CloseHandle(hMutex);
    return 0;
}
