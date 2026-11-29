#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0600
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif

#include "app_config.h"
#include "platform.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wchar.h>
#include <wincodec.h>
#include <winhttp.h>

int app_system_dark(void) {
    HKEY key;
    DWORD value = 1, size = sizeof value;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                      0, KEY_READ, &key) != ERROR_SUCCESS)
        return -1;
    LONG r = RegQueryValueExW(key, L"AppsUseLightTheme", NULL, NULL, (LPBYTE)&value, &size);
    RegCloseKey(key);
    if (r != ERROR_SUCCESS) return -1;
    return value == 0 ? 1 : 0;
}

bool app_os_info(char *out, size_t capacity) {
    if (!out || capacity == 0) return false;
#if defined(_M_ARM64) || defined(__aarch64__)
    const char *arch = "arm64";
#elif defined(_M_X64) || defined(__x86_64__)
    const char *arch = "x64";
#elif defined(_M_IX86) || defined(__i386__)
    const char *arch = "x86";
#else
    const char *arch = "unknown";
#endif
    int n = snprintf(out, capacity, "Windows (%s)", arch);
    return n > 0 && (size_t)n < capacity;
}

const char *app_reveal_in_file_manager_label(void) {
    return "Show in Explorer";
}

const char *app_open_folder_label(void) {
    return "Open Folder in Explorer";
}

bool app_window_is_focused(void *native_window, const char *backend) {
    if (!native_window || !backend || strcmp(backend, "win32") != 0) return true;
    return GetForegroundWindow() == (HWND)native_window;
}

void app_window_poll_hooks(void *native_window, const char *backend) {
    (void)native_window;
    (void)backend;
}

int app_clipboard_get_file_paths(char (*out_paths)[4096], int max_paths) {
    if (!out_paths || max_paths <= 0) return 0;
    if (!IsClipboardFormatAvailable(CF_HDROP)) return 0;
    if (!OpenClipboard(NULL)) return 0;
    int count = 0;
    HDROP hdrop = (HDROP)GetClipboardData(CF_HDROP);
    if (hdrop) {
        UINT total = DragQueryFileW(hdrop, 0xFFFFFFFFu, NULL, 0);
        for (UINT i = 0; i < total && count < max_paths; ++i) {
            wchar_t wpath[4096];
            UINT n = DragQueryFileW(hdrop, i, wpath, 4096);
            if (n == 0 || n >= 4096) continue;
            int u8 = WideCharToMultiByte(CP_UTF8, 0, wpath, -1, out_paths[count], 4096, NULL, NULL);
            if (u8 > 1 && GetFileAttributesW(wpath) != INVALID_FILE_ATTRIBUTES) {
                count++;
            }
        }
    }
    CloseClipboard();
    return count;
}

bool app_clipboard_save_image(const char *dest_png_path) {
    if (!dest_png_path || !dest_png_path[0]) return false;
    wchar_t wdst[4096];
    if (MultiByteToWideChar(CP_UTF8, 0, dest_png_path, -1, wdst, 4096) <= 0) return false;
    if (!OpenClipboard(NULL)) return false;

    bool ok = false;
    UINT png_fmt = RegisterClipboardFormatW(L"PNG");
    if (png_fmt && IsClipboardFormatAvailable(png_fmt)) {
        HANDLE h = GetClipboardData(png_fmt);
        if (h) {
            SIZE_T sz = GlobalSize(h);
            const void *ptr = GlobalLock(h);
            if (ptr && sz >= 16) {
                FILE *f = _wfopen(wdst, L"wb");
                if (f) {
                    ok = (fwrite(ptr, 1, (size_t)sz, f) == (size_t)sz);
                    if (fclose(f) != 0) ok = false;
                }
            }
            if (ptr) GlobalUnlock(h);
        }
    }
    if (!ok && IsClipboardFormatAvailable(CF_BITMAP)) {
        HBITMAP hbmp = (HBITMAP)GetClipboardData(CF_BITMAP);
        if (hbmp) {
            HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
            bool com_inited = (hr == S_OK || hr == S_FALSE);
            IWICImagingFactory *fac = NULL;
            IWICBitmap *wbmp = NULL;
            IWICStream *stream = NULL;
            IWICBitmapEncoder *enc = NULL;
            IWICBitmapFrameEncode *frame = NULL;
            do {
                if (FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                                            &IID_IWICImagingFactory, (void **)&fac)) || !fac) break;
                if (FAILED(IWICImagingFactory_CreateBitmapFromHBITMAP(
                        fac, hbmp, NULL, WICBitmapIgnoreAlpha, &wbmp)) || !wbmp) break;
                if (FAILED(IWICImagingFactory_CreateStream(fac, &stream)) || !stream) break;
                if (FAILED(IWICStream_InitializeFromFilename(stream, wdst, GENERIC_WRITE))) break;
                if (FAILED(IWICImagingFactory_CreateEncoder(
                        fac, &GUID_ContainerFormatPng, NULL, &enc)) || !enc) break;
                if (FAILED(IWICBitmapEncoder_Initialize(enc, (IStream *)stream,
                                                        WICBitmapEncoderNoCache))) break;
                if (FAILED(IWICBitmapEncoder_CreateNewFrame(enc, &frame, NULL)) || !frame) break;
                if (FAILED(IWICBitmapFrameEncode_Initialize(frame, NULL))) break;
                if (FAILED(IWICBitmapFrameEncode_WriteSource(frame, (IWICBitmapSource *)wbmp, NULL))) break;
                if (FAILED(IWICBitmapFrameEncode_Commit(frame))) break;
                if (FAILED(IWICBitmapEncoder_Commit(enc))) break;
                ok = true;
            } while (0);
            if (frame) IWICBitmapFrameEncode_Release(frame);
            if (enc) IWICBitmapEncoder_Release(enc);
            if (stream) IWICStream_Release(stream);
            if (wbmp) IWICBitmap_Release(wbmp);
            if (fac) IWICImagingFactory_Release(fac);
            if (com_inited) CoUninitialize();
        }
    }
    CloseClipboard();
    if (!ok) DeleteFileW(wdst);
    return ok;
}

static void win32_sanitize_ps(const char *src, char *dst, size_t cap) {
    size_t w = 0;
    for (; src && *src && w + 1 < cap; ++src) {
        char c = *src;
        dst[w++] = (c == '\'' || c == '"' || c == '\r' || c == '\n' || c == '`') ? ' ' : c;
    }
    dst[w] = '\0';
}

void app_notify_os(const char *title, const char *body, bool play_sound) {
    if (play_sound) MessageBeep(MB_OK);
    if ((!title || !title[0]) && (!body || !body[0])) return;
    char clean_t[160], clean_b[256], cmd_u8[1024];
    win32_sanitize_ps((title && title[0]) ? title : APP_NAME, clean_t, sizeof clean_t);
    win32_sanitize_ps(body ? body : "", clean_b, sizeof clean_b);
    snprintf(cmd_u8, sizeof cmd_u8,
             "powershell.exe -NoProfile -NonInteractive -WindowStyle Hidden -Command "
             "\"Add-Type -AssemblyName System.Windows.Forms;"
             "$n=New-Object System.Windows.Forms.NotifyIcon;"
             "$n.Icon=[System.Drawing.SystemIcons]::Information;$n.Visible=$true;"
             "$n.ShowBalloonTip(4000,'%s','%s',[System.Windows.Forms.ToolTipIcon]::Info);"
             "Start-Sleep -Seconds 5;$n.Dispose()\"", clean_t, clean_b);
    wchar_t wcmd[1024];
    if (MultiByteToWideChar(CP_UTF8, 0, cmd_u8, -1, wcmd, 1024) > 0) {
        STARTUPINFOW si = { .cb = sizeof si };
        PROCESS_INFORMATION pi = { 0 };
        if (CreateProcessW(NULL, wcmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }
}

bool app_reveal_in_file_manager(const char *path) {
    if (!path || !path[0]) return false;
    wchar_t wide[4096];
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wide,
                            (int)(sizeof wide / sizeof wide[0])) <= 0) {
        return false;
    }
    for (wchar_t *p = wide; *p; ++p) {
        if (*p == L'/') *p = L'\\';
    }
    if (GetFileAttributesW(wide) == INVALID_FILE_ATTRIBUTES) {
        return false;
    }

    HRESULT com_hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    bool com_inited = (com_hr == S_OK || com_hr == S_FALSE);
    bool ok = false;
    PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(wide);
    if (pidl) {
        ok = SUCCEEDED(SHOpenFolderAndSelectItems(pidl, 0, NULL, 0));
        ILFree(pidl);
    }
    if (com_inited) {
        CoUninitialize();
    }
    if (!ok) {
        wchar_t params[4128];
        if (swprintf(params, sizeof params / sizeof params[0], L"/select,\"%ls\"", wide) > 0) {
            ok = (INT_PTR)ShellExecuteW(NULL, L"open", L"explorer.exe", params, NULL, SW_SHOWNORMAL) > 32;
        }
    }
    return ok;
}

typedef HRESULT (WINAPI *PFN_DwmSetWindowAttribute)(HWND, DWORD, LPCVOID, DWORD);

static HWND g_hook_hwnd = NULL;
static WNDPROC g_prev_wndproc = NULL;
static app_window_hooks g_window_hooks = { 0 };

static LRESULT CALLBACK win32_window_hook_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    WNDPROC prev = g_prev_wndproc;
    app_window_hooks hooks = g_window_hooks;
    if (msg == WM_CLOSE && hooks.on_closing) {
        hooks.on_closing(hooks.user);
    } else if (msg == WM_EXITSIZEMOVE && hooks.on_moved) {
        hooks.on_moved(hooks.user);
    } else if (msg == WM_SETTINGCHANGE && lp &&
               lstrcmpW((LPCWSTR)lp, L"ImmersiveColorSet") == 0 &&
               hooks.on_theme_changed) {
        hooks.on_theme_changed(hooks.user);
    } else if (msg == WM_ACTIVATE && LOWORD(wp) != WA_INACTIVE && hooks.on_focused) {
        hooks.on_focused(hooks.user);
    } else if (msg == WM_NCDESTROY && hwnd == g_hook_hwnd) {
        if (prev) SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)prev);
        g_hook_hwnd = NULL;
        g_prev_wndproc = NULL;
        memset(&g_window_hooks, 0, sizeof g_window_hooks);
    }
    return prev ? CallWindowProcW(prev, hwnd, msg, wp, lp)
                : DefWindowProcW(hwnd, msg, wp, lp);
}

bool app_window_is_normal(void *native_window, const char *backend) {
    if (!native_window || !backend || strcmp(backend, "win32") != 0) return true;
    HWND hwnd = (HWND)native_window;
    return !IsIconic(hwnd) && !IsZoomed(hwnd);
}

bool app_window_get_pos(void *native_window, const char *backend, int *x, int *y) {
    if (!native_window || !backend || !x || !y || strcmp(backend, "win32") != 0) return false;
    HWND hwnd = (HWND)native_window;
    if (IsIconic(hwnd) || IsZoomed(hwnd)) return false;
    RECT r;
    if (!GetWindowRect(hwnd, &r)) return false;
    *x = (int)r.left;
    *y = (int)r.top;
    return true;
}

bool app_window_get_bounds(void *native_window, const char *backend,
                           bool *fullscreen, bool *normal,
                           int *width, int *height,
                           bool *has_pos, int *x, int *y) {
    if (!native_window || !backend || strcmp(backend, "win32") != 0) return false;
    HWND hwnd = (HWND)native_window;
    RECT wr, cr;
    if (!GetWindowRect(hwnd, &wr) || !GetClientRect(hwnd, &cr)) return false;

    bool is_full = false;
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { .cbSize = sizeof mi };
    if (mon && GetMonitorInfoW(mon, &mi)) {
        LONG style = GetWindowLongW(hwnd, GWL_STYLE);
        bool borderless = (style & WS_OVERLAPPEDWINDOW) == 0;
        if (borderless &&
            wr.left <= mi.rcMonitor.left && wr.top <= mi.rcMonitor.top &&
            wr.right >= mi.rcMonitor.right && wr.bottom >= mi.rcMonitor.bottom) {
            is_full = true;
        }
    }
    bool is_norm = !is_full && !IsIconic(hwnd) && !IsZoomed(hwnd);
    if (fullscreen) *fullscreen = is_full;
    if (normal) *normal = is_norm;

    /* Convert client pixels to logical points using system DPI when available. */
    UINT dpi = 96;
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        typedef UINT (WINAPI *PFN_GetDpiForWindow)(HWND);
        PFN_GetDpiForWindow fn = (PFN_GetDpiForWindow)(void *)GetProcAddress(u32, "GetDpiForWindow");
        if (fn) {
            UINT d = fn(hwnd);
            if (d >= 48 && d <= 480) dpi = d;
        }
    }
    int cw = (int)(((double)(cr.right - cr.left) * 96.0) / (double)dpi + 0.5);
    int ch = (int)(((double)(cr.bottom - cr.top) * 96.0) / (double)dpi + 0.5);
    if (width) *width = cw;
    if (height) *height = ch;
    if (has_pos) *has_pos = is_norm;
    if (x) *x = (int)wr.left;
    if (y) *y = (int)wr.top;
    return true;
}

bool app_window_set_pos(void *native_window, const char *backend, int x, int y) {
    if (!native_window || !backend || strcmp(backend, "win32") != 0) return false;
    if (x < APP_WINDOW_POS_MIN || x > APP_WINDOW_POS_MAX ||
        y < APP_WINDOW_POS_MIN || y > APP_WINDOW_POS_MAX)
        return false;
    HWND hwnd = (HWND)native_window;
    RECT cur;
    if (!GetWindowRect(hwnd, &cur)) return false;
    LONG w = cur.right - cur.left;
    LONG h = cur.bottom - cur.top;
    LONG bar_h = h < 32 ? h : 32;
    RECT titlebar = { x, y, x + w, y + bar_h };
    HMONITOR mon = MonitorFromRect(&titlebar, MONITOR_DEFAULTTONULL);
    if (!mon) return false;
    MONITORINFO mi = { .cbSize = sizeof mi };
    if (!GetMonitorInfoW(mon, &mi)) return false;
    RECT overlap;
    if (!IntersectRect(&overlap, &titlebar, &mi.rcWork) ||
        (overlap.right - overlap.left) < 64 || (overlap.bottom - overlap.top) < 16)
        return false;
    return SetWindowPos(hwnd, NULL, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE) != 0;
}

void app_window_center(void *native_window, const char *backend, int width, int height) {
    (void)width;
    (void)height;
    if (!native_window || !backend || strcmp(backend, "win32") != 0) return;
    HWND hwnd = (HWND)native_window;
    RECT r;
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { .cbSize = sizeof mi };
    if (GetWindowRect(hwnd, &r) && mon && GetMonitorInfoW(mon, &mi)) {
        int w = r.right - r.left;
        int h = r.bottom - r.top;
        int cx = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - w) / 2;
        int cy = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - h) / 2;
        SetWindowPos(hwnd, NULL, cx, cy, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

void app_window_apply_metadata(void *native_window, const char *backend) {
    if (!native_window || !backend || strcmp(backend, "win32") != 0) return;
    HWND hwnd = (HWND)native_window;
    HINSTANCE inst = GetModuleHandleW(NULL);
    HANDLE small_icon = LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                   GetSystemMetrics(SM_CXSMICON),
                                   GetSystemMetrics(SM_CYSMICON),
                                   LR_DEFAULTCOLOR | LR_SHARED);
    if (small_icon) {
        SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)small_icon);
    }
    HANDLE big_icon = LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                 GetSystemMetrics(SM_CXICON),
                                 GetSystemMetrics(SM_CYICON),
                                 LR_DEFAULTCOLOR | LR_SHARED);
    if (big_icon) {
        SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)big_icon);
    }
}

void app_window_set_hooks(void *native_window, const char *backend, const app_window_hooks *hooks) {
    if (!native_window || !backend || strcmp(backend, "win32") != 0) return;
    HWND hwnd = (HWND)native_window;
    if (!hooks) {
        if (hwnd == g_hook_hwnd && g_prev_wndproc) {
            SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)g_prev_wndproc);
            g_hook_hwnd = NULL;
            g_prev_wndproc = NULL;
            memset(&g_window_hooks, 0, sizeof g_window_hooks);
        }
        return;
    }
    if (hwnd != g_hook_hwnd) {
        if (g_hook_hwnd && IsWindow(g_hook_hwnd) && g_prev_wndproc) {
            SetWindowLongPtrW(g_hook_hwnd, GWLP_WNDPROC, (LONG_PTR)g_prev_wndproc);
        }
        WNDPROC prev = (WNDPROC)(LONG_PTR)SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                                                            (LONG_PTR)win32_window_hook_proc);
        if (!prev) return;
        g_hook_hwnd = hwnd;
        g_prev_wndproc = prev;
    }
    g_window_hooks = *hooks;
}

void app_window_set_dark(void *native_window, const char *backend, bool dark) {
    if (!native_window || !backend || strcmp(backend, "win32") != 0) return;
    static PFN_DwmSetWindowAttribute set_attr = NULL;
    static bool tried = false;
    static HWND last_hwnd = NULL;
    static int last_dark = -1;
    HWND hwnd = (HWND)native_window;
    int want = dark ? 1 : 0;
    if (hwnd == last_hwnd && want == last_dark) return;
    if (!tried) {
        tried = true;
        HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
        if (dwm) {
            set_attr = (PFN_DwmSetWindowAttribute)(void *)GetProcAddress(dwm, "DwmSetWindowAttribute");
        }
    }
    if (!set_attr) return;
    BOOL v = dark ? TRUE : FALSE;
    if (FAILED(set_attr(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &v, sizeof v))) {
        set_attr(hwnd, 19 /* pre-20H1 DWMWA_USE_IMMERSIVE_DARK_MODE */, &v, sizeof v);
    }
    last_hwnd = hwnd;
    last_dark = want;
}

bool app_window_enable_integrated_titlebar(void *native_window, const char *backend, float height) {
    (void)native_window;
    (void)backend;
    (void)height;
    return false;
}

float app_window_titlebar_left_inset(void *native_window, const char *backend) {
    (void)native_window;
    (void)backend;
    return 0.0f;
}

void app_window_start_drag(void *native_window, const char *backend) {
    (void)native_window;
    (void)backend;
}

void app_window_titlebar_double_click(void *native_window, const char *backend) {
    (void)native_window;
    (void)backend;
}

void app_platform_flush_window_close(void) {
}

void app_platform_shutdown(void) {
    if (g_hook_hwnd && IsWindow(g_hook_hwnd) && g_prev_wndproc) {
        SetWindowLongPtrW(g_hook_hwnd, GWLP_WNDPROC, (LONG_PTR)g_prev_wndproc);
    }
    g_hook_hwnd = NULL;
    g_prev_wndproc = NULL;
    memset(&g_window_hooks, 0, sizeof g_window_hooks);
}

static void win32_set_err(char *err, size_t err_cap, const char *msg) {
    if (!err || err_cap == 0) return;
    snprintf(err, err_cap, "%s", msg ? msg : "Unknown error.");
}

bool app_http_resolve_redirect(const char *url, char *final_url, size_t capacity,
                               app_updater_abort_fn should_abort, void *abort_user,
                               char *err, size_t err_cap) {
    if (!url || !final_url || capacity == 0) {
        win32_set_err(err, err_cap, "Invalid update check request.");
        return false;
    }
    final_url[0] = '\0';
    if (should_abort && should_abort(abort_user)) {
        win32_set_err(err, err_cap, "Update check cancelled.");
        return false;
    }

    wchar_t wide_url[2048];
    if (MultiByteToWideChar(CP_UTF8, 0, url, -1, wide_url,
                            (int)(sizeof wide_url / sizeof wide_url[0])) <= 0) {
        win32_set_err(err, err_cap, "Invalid update URL.");
        return false;
    }

    wchar_t host[256] = { 0 }, path[1536] = { 0 };
    URL_COMPONENTSW parts = {
        .dwStructSize = sizeof parts,
        .lpszHostName = host,
        .dwHostNameLength = (DWORD)(sizeof host / sizeof host[0]),
        .lpszUrlPath = path,
        .dwUrlPathLength = (DWORD)(sizeof path / sizeof path[0]),
    };
    if (!WinHttpCrackUrl(wide_url, 0, 0, &parts) || !host[0]) {
        win32_set_err(err, err_cap, "Invalid update URL.");
        return false;
    }

    bool ok = false;
    HINTERNET session = NULL, connect = NULL, request = NULL;

    do {
        wchar_t ua_buf[256];
        const wchar_t *user_agent =
            MultiByteToWideChar(CP_UTF8, 0, APP_NAME "/" APP_VERSION, -1,
                                ua_buf, (int)(sizeof ua_buf / sizeof ua_buf[0])) > 0
                ? ua_buf : L"CUIApp";
#ifdef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
        session = WinHttpOpen(user_agent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!session && GetLastError() == ERROR_INVALID_PARAMETER) {
            session = WinHttpOpen(user_agent, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        }
#else
        session = WinHttpOpen(user_agent, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
#endif
        if (!session) {
            win32_set_err(err, err_cap, "Could not initialize HTTP client.");
            break;
        }
        WinHttpSetTimeouts(session, 10000, 10000, 15000, 15000);

        if (should_abort && should_abort(abort_user)) {
            win32_set_err(err, err_cap, "Update check cancelled.");
            break;
        }

        connect = WinHttpConnect(session, host, parts.nPort, 0);
        if (!connect) {
            win32_set_err(err, err_cap, "Could not connect to GitHub.");
            break;
        }

        DWORD flags = (parts.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
        request = WinHttpOpenRequest(connect, L"HEAD", path[0] ? path : L"/",
                                     NULL, WINHTTP_NO_REFERER,
                                     WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!request) {
            win32_set_err(err, err_cap, "Could not create HTTP request.");
            break;
        }

        if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(request, NULL)) {
            win32_set_err(err, err_cap, "Could not reach GitHub.");
            break;
        }
        if (should_abort && should_abort(abort_user)) {
            win32_set_err(err, err_cap, "Update check cancelled.");
            break;
        }

        DWORD status = 0;
        DWORD status_size = sizeof status;
        if (!WinHttpQueryHeaders(request,
                                 WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                                 WINHTTP_NO_HEADER_INDEX) ||
            status < 200 || status >= 400) {
            char buf[64];
            snprintf(buf, sizeof buf, "Server returned HTTP %lu.", (unsigned long)status);
            win32_set_err(err, err_cap, buf);
            break;
        }

        wchar_t resolved[2048];
        DWORD resolved_bytes = (DWORD)sizeof resolved;
        if (!WinHttpQueryOption(request, WINHTTP_OPTION_URL, resolved, &resolved_bytes)) {
            win32_set_err(err, err_cap, "Could not read resolved update URL.");
            break;
        }
        int utf8_len = WideCharToMultiByte(CP_UTF8, 0, resolved, -1,
                                           final_url, (int)capacity, NULL, NULL);
        if (utf8_len <= 0) {
            final_url[0] = '\0';
            win32_set_err(err, err_cap, "Resolved URL is too long.");
            break;
        }
        ok = true;
    } while (0);

    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    if (session) WinHttpCloseHandle(session);
    return ok;
}

bool app_http_download_file(const char *url, const char *dest_path, size_t max_bytes,
                            app_updater_abort_fn should_abort, void *abort_user) {
    if (!url || !url[0] || !dest_path || !dest_path[0]) return false;
    wchar_t wide_url[2048], host[256] = { 0 }, path[2048] = { 0 };
    if (MultiByteToWideChar(CP_UTF8, 0, url, -1, wide_url, 2048) <= 0) return false;
    URL_COMPONENTSW parts = {
        .dwStructSize = sizeof parts,
        .lpszHostName = host, .dwHostNameLength = 256,
        .lpszUrlPath = path, .dwUrlPathLength = 2048,
    };
    if (!WinHttpCrackUrl(wide_url, 0, 0, &parts) || !host[0] ||
        (parts.nScheme != INTERNET_SCHEME_HTTP && parts.nScheme != INTERNET_SCHEME_HTTPS)) {
        return false;
    }

    HINTERNET session = WinHttpOpen(L"Mcode/" L"0.1", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET connect = NULL, request = NULL;
    FILE *f = NULL;
    bool ok = false;
    do {
        if (!session) break;
        WinHttpSetTimeouts(session, 10000, 10000, 15000, 20000);
        connect = WinHttpConnect(session, host, parts.nPort, 0);
        if (!connect) break;
        DWORD flags = (parts.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
        request = WinHttpOpenRequest(connect, L"GET", path[0] ? path : L"/",
                                     NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!request || !WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(request, NULL)) {
            break;
        }
        DWORD status = 0, ssz = sizeof status;
        if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 WINHTTP_HEADER_NAME_BY_INDEX, &status, &ssz, WINHTTP_NO_HEADER_INDEX) ||
            status < 200 || status >= 300) {
            break;
        }
        f = fopen(dest_path, "wb");
        if (!f) break;
        size_t total = 0;
        unsigned char chunk[16384];
        bool read_ok = true;
        for (;;) {
            if (should_abort && should_abort(abort_user)) { read_ok = false; break; }
            DWORD avail = 0, got = 0;
            if (!WinHttpQueryDataAvailable(request, &avail)) { read_ok = false; break; }
            if (avail == 0) break;
            if (avail > sizeof chunk) avail = (DWORD)sizeof chunk;
            if (!WinHttpReadData(request, chunk, avail, &got)) { read_ok = false; break; }
            if (got == 0) break;
            total += got;
            if ((max_bytes > 0 && total > max_bytes) || fwrite(chunk, 1, got, f) != got) {
                read_ok = false;
                break;
            }
        }
        ok = read_ok && total > 0;
    } while (0);

    if (f && fclose(f) != 0) ok = false;
    if (!ok) (void)remove(dest_path);
    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    if (session) WinHttpCloseHandle(session);
    return ok;
}

bool app_image_decode_file_rgba(const char *path, int max_dim,
                                unsigned char **out_rgba, int *out_w, int *out_h) {
    if (out_rgba) *out_rgba = NULL;
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (!path || !path[0] || !out_rgba || !out_w || !out_h) return false;
    wchar_t wpath[4096];
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, 4096) <= 0) return false;

    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    bool com_inited = (hr == S_OK || hr == S_FALSE);
    IWICImagingFactory *fac = NULL;
    IWICBitmapDecoder *dec = NULL;
    IWICBitmapFrameDecode *frm = NULL;
    IWICBitmapScaler *scl = NULL;
    IWICFormatConverter *conv = NULL;
    unsigned char *rgba = NULL;
    bool ok = false;
    do {
        if (FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                                    &IID_IWICImagingFactory, (void **)&fac)) || !fac) break;
        if (FAILED(IWICImagingFactory_CreateDecoderFromFilename(
                fac, wpath, NULL, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) || !dec) break;
        if (FAILED(IWICBitmapDecoder_GetFrame(dec, 0, &frm)) || !frm) break;
        UINT w = 0, h = 0;
        if (FAILED(IWICBitmapFrameDecode_GetSize(frm, &w, &h)) || !w || !h) break;
        UINT dw = w, dh = h, limit = (UINT)(max_dim > 0 ? max_dim : 4096);
        if (dw > limit || dh > limit) {
            double sc = (double)limit / (double)(dw > dh ? dw : dh);
            dw = (UINT)(dw * sc + 0.5);
            dh = (UINT)(dh * sc + 0.5);
            if (!dw) dw = 1;
            if (!dh) dh = 1;
        }
        if (dw > 8192 || dh > 8192 || (uint64_t)dw * dh > 33554432u) break;
        IWICBitmapSource *src = (IWICBitmapSource *)frm;
        if ((dw != w || dh != h) &&
            SUCCEEDED(IWICImagingFactory_CreateBitmapScaler(fac, &scl)) && scl &&
            SUCCEEDED(IWICBitmapScaler_Initialize(scl, src, dw, dh, WICBitmapInterpolationModeFant))) {
            src = (IWICBitmapSource *)scl;
        }
        if (FAILED(IWICImagingFactory_CreateFormatConverter(fac, &conv)) || !conv) break;
        if (FAILED(IWICFormatConverter_Initialize(
                conv, src, &GUID_WICPixelFormat32bppRGBA,
                WICBitmapDitherTypeNone, NULL, 0.0, WICBitmapPaletteTypeCustom))) break;
        UINT stride = dw * 4u, bsz = stride * dh;
        rgba = malloc(bsz);
        if (!rgba || FAILED(IWICFormatConverter_CopyPixels(conv, NULL, stride, bsz, rgba))) break;
        *out_rgba = rgba; *out_w = (int)dw; *out_h = (int)dh;
        rgba = NULL;
        ok = true;
    } while (0);
    free(rgba);
    if (conv) IWICFormatConverter_Release(conv);
    if (scl) IWICBitmapScaler_Release(scl);
    if (frm) IWICBitmapFrameDecode_Release(frm);
    if (dec) IWICBitmapDecoder_Release(dec);
    if (fac) IWICImagingFactory_Release(fac);
    if (com_inited) CoUninitialize();
    return ok;
}

static const char *win32_release_arch(void) {
#if defined(_M_ARM64) || defined(__aarch64__)
    return "arm64";
#elif defined(_M_X64) || defined(__x86_64__)
    return "x64";
#else
    return NULL;
#endif
}

static bool win32_exe_paths(wchar_t *exe_path, size_t exe_cap,
                            wchar_t *parent_dir, size_t parent_cap) {
    DWORD n = GetModuleFileNameW(NULL, exe_path, (DWORD)exe_cap);
    if (n == 0 || n >= exe_cap) return false;
    wcsncpy(parent_dir, exe_path, parent_cap - 1);
    parent_dir[parent_cap - 1] = L'\0';
    wchar_t *slash = wcsrchr(parent_dir, L'\\');
    if (!slash) return false;
    *slash = L'\0';
    return true;
}

bool app_updater_can_self_update(void) {
    if (!win32_release_arch()) return false;
    wchar_t exe[MAX_PATH], dir[MAX_PATH], probe[MAX_PATH];
    if (!win32_exe_paths(exe, MAX_PATH, dir, MAX_PATH)) return false;
    if (!GetTempFileNameW(dir, L"upd", 0, probe)) return false;
    DeleteFileW(probe);
    return true;
}

static bool win32_run_hidden(const wchar_t *cmdline, app_updater_abort_fn should_abort,
                             void *abort_user) {
    wchar_t buf[2048];
    wcsncpy(buf, cmdline, 2047);
    buf[2047] = L'\0';
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof si);
    ZeroMemory(&pi, sizeof pi);
    si.cb = sizeof si;
    if (!CreateProcessW(NULL, buf, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        return false;
    }
    bool aborted = false;
    for (;;) {
        DWORD wr = WaitForSingleObject(pi.hProcess, 50);
        if (wr == WAIT_OBJECT_0) break;
        if (should_abort && should_abort(abort_user)) {
            aborted = true;
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 1000);
            break;
        }
    }
    DWORD ec = 1;
    GetExitCodeProcess(pi.hProcess, &ec);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return !aborted && ec == 0;
}

bool app_updater_install_release(const char *repo, const char *tag,
                                 char *relaunch_path, size_t relaunch_cap,
                                 app_updater_abort_fn should_abort, void *abort_user,
                                 char *err, size_t err_cap) {
    if (!repo || !tag || !app_updater_can_self_update()) {
        win32_set_err(err, err_cap, "In-place update is unavailable for this installation.");
        return false;
    }
    const char *slash = strchr(repo, '/');
    const char *arch = win32_release_arch();
    if (!slash || !slash[1] || !arch) {
        win32_set_err(err, err_cap, "Invalid repository or architecture.");
        return false;
    }

    wchar_t cur_exe[MAX_PATH], cur_dir[MAX_PATH], tmp_root[MAX_PATH];
    if (!win32_exe_paths(cur_exe, MAX_PATH, cur_dir, MAX_PATH) ||
        GetTempPathW(MAX_PATH, tmp_root) == 0) {
        win32_set_err(err, err_cap, "Could not resolve installation paths.");
        return false;
    }

    wchar_t work_dir[MAX_PATH], zip_w[MAX_PATH], ext_w[MAX_PATH], script_w[MAX_PATH];
    DWORD pid = GetCurrentProcessId();
    swprintf(work_dir, MAX_PATH, L"%lsapp-update-%lu", tmp_root, (unsigned long)pid);
    CreateDirectoryW(work_dir, NULL);
    swprintf(zip_w, MAX_PATH, L"%ls\\update.zip", work_dir);
    swprintf(ext_w, MAX_PATH, L"%ls\\extract", work_dir);
    CreateDirectoryW(ext_w, NULL);
    swprintf(script_w, MAX_PATH, L"%ls\\apply_update.cmd", work_dir);

    char zip_u8[1024];
    if (WideCharToMultiByte(CP_UTF8, 0, zip_w, -1, zip_u8, (int)sizeof zip_u8, NULL, NULL) <= 0) {
        win32_set_err(err, err_cap, "Temporary path error.");
        return false;
    }

    char url[1024];
    snprintf(url, sizeof url,
             "https://github.com/%s/releases/download/%s/%s-%s-windows-%s.zip",
             repo, tag, slash + 1, tag, arch);
    if (!app_http_download_file(url, zip_u8, 256u * 1024u * 1024u, should_abort, abort_user)) {
        win32_set_err(err, err_cap, "Could not download the Windows release archive.");
        return false;
    }

    wchar_t extract_cmd[2048];
    swprintf(extract_cmd, 2048,
             L"powershell.exe -NoProfile -NonInteractive -Command "
             L"\"Expand-Archive -Force -Path '%ls' -DestinationPath '%ls'\"",
             zip_w, ext_w);
    if (!win32_run_hidden(extract_cmd, should_abort, abort_user)) {
        win32_set_err(err, err_cap, "Could not extract the Windows update archive.");
        return false;
    }

    /* Locate extracted .exe */
    wchar_t search[MAX_PATH], new_exe[MAX_PATH] = L"";
    swprintf(search, MAX_PATH, L"%ls\\*.exe", ext_w);
    WIN32_FIND_DATAW fd;
    HANDLE fh = FindFirstFileW(search, &fd);
    if (fh != INVALID_HANDLE_VALUE) {
        swprintf(new_exe, MAX_PATH, L"%ls\\%ls", ext_w, fd.cFileName);
        FindClose(fh);
    }
    if (!new_exe[0]) {
        win32_set_err(err, err_cap, "Downloaded archive does not contain an executable.");
        return false;
    }

    FILE *sf = _wfopen(script_w, L"wb");
    if (!sf) {
        win32_set_err(err, err_cap, "Could not stage update script.");
        return false;
    }
    char cur_u8[1024], new_u8[1024], work_u8[1024];
    WideCharToMultiByte(CP_UTF8, 0, cur_exe, -1, cur_u8, (int)sizeof cur_u8, NULL, NULL);
    WideCharToMultiByte(CP_UTF8, 0, new_exe, -1, new_u8, (int)sizeof new_u8, NULL, NULL);
    WideCharToMultiByte(CP_UTF8, 0, work_dir, -1, work_u8, (int)sizeof work_u8, NULL, NULL);
    fprintf(sf,
            "@echo off\r\n"
            "setlocal\r\n"
            "for /L %%%%i in (1,1,60) do (\r\n"
            "  tasklist /FI \"PID eq %lu\" 2>NUL | find \"%lu\" >NUL\r\n"
            "  if errorlevel 1 goto :swap\r\n"
            "  timeout /t 1 /nobreak >NUL\r\n"
            ")\r\n"
            ":swap\r\n"
            "move /Y \"%s\" \"%s\" >NUL\r\n"
            "start \"\" \"%s\"\r\n"
            "rd /S /Q \"%s\" >NUL 2>&1\r\n",
            (unsigned long)pid, (unsigned long)pid, new_u8, cur_u8, cur_u8, work_u8);
    fclose(sf);

    if (relaunch_path && relaunch_cap > 0) {
        WideCharToMultiByte(CP_UTF8, 0, script_w, -1, relaunch_path, (int)relaunch_cap, NULL, NULL);
    }
    return true;
}
