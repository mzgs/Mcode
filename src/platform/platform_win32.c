#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0600
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif

#include "app_config.h"
#include "fs_watch_filter.h"
#include "net_safety.h"
#include "platform.h"
#include "win32_relaunch_script.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include <windows.h>
#include <commdlg.h>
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

static bool win32_b64_encode(const char *src, char *dst, size_t cap) {
    static const char k_b64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (!dst || cap == 0) return false;
    const unsigned char *in = (const unsigned char *)(src ? src : "");
    size_t len = strlen((const char *)in);
    size_t need = ((len + 2) / 3) * 4 + 1;
    if (need > cap) {
        dst[0] = '\0';
        return false;
    }
    size_t w = 0;
    for (size_t i = 0; i < len; i += 3) {
        unsigned int a = in[i];
        unsigned int b = (i + 1 < len) ? in[i + 1] : 0;
        unsigned int c = (i + 2 < len) ? in[i + 2] : 0;
        unsigned int triple = (a << 16) | (b << 8) | c;
        dst[w++] = k_b64[(triple >> 18) & 0x3f];
        dst[w++] = k_b64[(triple >> 12) & 0x3f];
        dst[w++] = (i + 1 < len) ? k_b64[(triple >> 6) & 0x3f] : '=';
        dst[w++] = (i + 2 < len) ? k_b64[triple & 0x3f] : '=';
    }
    dst[w] = '\0';
    return true;
}

static bool win32_powershell_exe(wchar_t *out, size_t cap) {
    wchar_t sysdir[MAX_PATH];
    UINT n = GetSystemDirectoryW(sysdir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;
    int w = swprintf(out, cap, L"%ls\\WindowsPowerShell\\v1.0\\powershell.exe", sysdir);
    return w > 0 && (size_t)w < cap;
}

void app_notify_os(const char *title, const char *body, bool play_sound) {
    if (play_sound) MessageBeep(MB_OK);
    if ((!title || !title[0]) && (!body || !body[0])) return;
    char t_trunc[160], b_trunc[256];
    snprintf(t_trunc, sizeof t_trunc, "%s", (title && title[0]) ? title : APP_NAME);
    snprintf(b_trunc, sizeof b_trunc, "%s", body ? body : "");
    char t_b64[256], b_b64[400], cmd_u8[1400];
    if (!win32_b64_encode(t_trunc, t_b64, sizeof t_b64) ||
        !win32_b64_encode(b_trunc, b_b64, sizeof b_b64)) {
        return;
    }
    snprintf(cmd_u8, sizeof cmd_u8,
             "powershell.exe -NoProfile -NonInteractive -WindowStyle Hidden -Command "
             "\"Add-Type -AssemblyName System.Windows.Forms;"
             "$t=[Text.Encoding]::UTF8.GetString([Convert]::FromBase64String('%s'));"
             "$b=[Text.Encoding]::UTF8.GetString([Convert]::FromBase64String('%s'));"
             "$n=New-Object System.Windows.Forms.NotifyIcon;"
             "$n.Icon=[System.Drawing.SystemIcons]::Information;$n.Visible=$true;"
             "$n.ShowBalloonTip(4000,$t,$b,[System.Windows.Forms.ToolTipIcon]::Info);"
             "Start-Sleep -Seconds 5;$n.Dispose()\"", t_b64, b_b64);
    wchar_t wcmd[1400], ps_exe[MAX_PATH];
    if (win32_powershell_exe(ps_exe, MAX_PATH) &&
        MultiByteToWideChar(CP_UTF8, 0, cmd_u8, -1, wcmd, 1400) > 0) {
        STARTUPINFOW si = { .cb = sizeof si };
        PROCESS_INFORMATION pi = { 0 };
        if (CreateProcessW(ps_exe, wcmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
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

static bool win32_w_append_utf8(wchar_t *buf, int cap, int *n, const char *s) {
    if (!buf || !n || *n >= cap) return false;
    int k = MultiByteToWideChar(CP_UTF8, 0, s ? s : "", -1, buf + *n, cap - *n);
    if (k <= 0) return false;
    *n += k;
    return true;
}

bool app_file_dialog(bool save, const char *title, const char *default_dir,
                     const char *default_name, const char *filter_name,
                     const char *filter, char *out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = '\0';

    wchar_t wtitle[256] = { 0 };
    wchar_t wpath[MAX_PATH * 4] = { 0 };
    wchar_t wdir[MAX_PATH * 4] = { 0 };
    wchar_t wfilter[512] = { 0 };

    MultiByteToWideChar(CP_UTF8, 0,
                        (title && title[0]) ? title : (save ? "Save" : "Open"),
                        -1, wtitle, (int)(sizeof wtitle / sizeof wtitle[0]));
    if (save && default_name && default_name[0]) {
        MultiByteToWideChar(CP_UTF8, 0, default_name, -1,
                            wpath, (int)(sizeof wpath / sizeof wpath[0]));
    }
    const wchar_t *init_dir = NULL;
    if (default_dir && default_dir[0] &&
        MultiByteToWideChar(CP_UTF8, 0, default_dir, -1,
                            wdir, (int)(sizeof wdir / sizeof wdir[0])) > 0) {
        for (wchar_t *p = wdir; *p; ++p) {
            if (*p == L'/') *p = L'\\';
        }
        DWORD attr = GetFileAttributesW(wdir);
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            init_dir = wdir;
        }
    }

    int fn = 0;
    if (filter && filter[0]) {
        char spec[384] = "";
        size_t pos = 0;
        bool fit = true;
        for (const char *p = filter; *p;) {
            const char *e = strchr(p, ';');
            size_t l = e ? (size_t)(e - p) : strlen(p);
            if (l > 0) {
                int w = snprintf(spec + pos, sizeof spec - pos, "%s*.%.*s",
                                 pos ? ";" : "", (int)l, p);
                if (w < 0 || (size_t)w >= sizeof spec - pos) { fit = false; break; }
                pos += (size_t)w;
            }
            p = e ? e + 1 : p + l;
        }
        if (fit && pos > 0) {
            if (!win32_w_append_utf8(wfilter, 511, &fn,
                                     (filter_name && filter_name[0]) ? filter_name : "Files") ||
                !win32_w_append_utf8(wfilter, 511, &fn, spec)) {
                fn = 0;
            }
        }
    }
    if (!win32_w_append_utf8(wfilter, 511, &fn, "All files") ||
        !win32_w_append_utf8(wfilter, 511, &fn, "*.*")) {
        fn = 0;
    }
    wfilter[fn] = L'\0';

    OPENFILENAMEW ofn;
    memset(&ofn, 0, sizeof ofn);
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = GetActiveWindow();
    ofn.lpstrFilter = fn > 0 ? wfilter : NULL;
    ofn.lpstrFile = wpath;
    ofn.nMaxFile = (DWORD)(sizeof wpath / sizeof wpath[0]);
    ofn.lpstrInitialDir = init_dir;
    ofn.lpstrTitle = wtitle;
    ofn.Flags = OFN_EXPLORER | OFN_NOCHANGEDIR |
                (save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);

    BOOL ok = save ? GetSaveFileNameW(&ofn) : GetOpenFileNameW(&ofn);
    if (!ok) return false;
    int limit = cap > (size_t)INT_MAX ? INT_MAX : (int)cap;
    int u8 = WideCharToMultiByte(CP_UTF8, 0, wpath, -1, out, limit, NULL, NULL);
    if (u8 <= 1) {
        out[0] = '\0';
        return false;
    }
    return true;
}

typedef HRESULT (WINAPI *PFN_DwmSetWindowAttribute)(HWND, DWORD, LPCVOID, DWORD);

static HWND g_hook_hwnd = NULL;
static WNDPROC g_prev_wndproc = NULL;
static app_window_hooks g_window_hooks = { 0 };

static LRESULT CALLBACK win32_window_hook_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    WNDPROC prev = g_prev_wndproc;
    app_window_hooks hooks = g_window_hooks;
    if (msg == WM_CLOSE) {
        if (hooks.on_close_request && !hooks.on_close_request(hooks.user)) {
            return 0;
        }
        if (hooks.on_closing) {
            hooks.on_closing(hooks.user);
        }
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

static bool g_keep_awake_active = false;

void app_platform_set_keep_awake(bool active, const char *reason) {
    (void)reason;
    if (active == g_keep_awake_active) return;
    if (active) {
        if (SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED) != 0) {
            g_keep_awake_active = true;
        }
    } else {
        (void)SetThreadExecutionState(ES_CONTINUOUS);
        g_keep_awake_active = false;
    }
}

bool app_platform_is_keep_awake_active(void) {
    return g_keep_awake_active;
}

void app_platform_shutdown(void) {
    app_platform_set_keep_awake(false, NULL);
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
    if (!app_url_is_public_http(url)) return false;
    wchar_t wide_url[2048], wdest[4096], host[256] = { 0 }, path[2048] = { 0 };
    if (MultiByteToWideChar(CP_UTF8, 0, url, -1, wide_url, 2048) <= 0 ||
        MultiByteToWideChar(CP_UTF8, 0, dest_path, -1, wdest, 4096) <= 0) {
        return false;
    }
    URL_COMPONENTSW parts = {
        .dwStructSize = sizeof parts,
        .lpszHostName = host, .dwHostNameLength = 256,
        .lpszUrlPath = path, .dwUrlPathLength = 2048,
    };
    if (!WinHttpCrackUrl(wide_url, 0, 0, &parts) || !host[0] ||
        (parts.nScheme != INTERNET_SCHEME_HTTP && parts.nScheme != INTERNET_SCHEME_HTTPS)) {
        return false;
    }

    HINTERNET session = WinHttpOpen(L"Mcode/" L"0.1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        session = WinHttpOpen(L"Mcode/" L"0.1", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    }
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
        if (!request) break;
        if (parts.nScheme == INTERNET_SCHEME_HTTPS) {
            DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
            (void)WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof policy);
        }
        if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(request, NULL)) {
            break;
        }
        wchar_t final_w[2048] = { 0 };
        DWORD final_sz = (DWORD)sizeof final_w;
        if (WinHttpQueryOption(request, WINHTTP_OPTION_URL, final_w, &final_sz)) {
            char final_u8[2048] = "";
            if (WideCharToMultiByte(CP_UTF8, 0, final_w, -1, final_u8, (int)sizeof final_u8, NULL, NULL) <= 0 ||
                !app_url_is_public_http(final_u8)) {
                break;
            }
        }
        DWORD status = 0, ssz = sizeof status;
        if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 WINHTTP_HEADER_NAME_BY_INDEX, &status, &ssz, WINHTTP_NO_HEADER_INDEX) ||
            status < 200 || status >= 300) {
            break;
        }
        f = _wfopen(wdest, L"wb");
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
    if (!ok) (void)DeleteFileW(wdest);
    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    if (session) WinHttpCloseHandle(session);
    return ok;
}

bool app_http_https_request(const char *method,
                            const char *url,
                            const char *bearer_token,
                            const char *accept_header,
                            const char *content_type,
                            const char *req_body,
                            size_t req_body_len,
                            size_t max_response_bytes,
                            app_updater_abort_fn should_abort,
                            void *abort_user,
                            app_http_response *out) {
    if (!out) return false;
    memset(out, 0, sizeof *out);
    if (!method || (strcmp(method, "GET") != 0 && strcmp(method, "POST") != 0) ||
        !url || _strnicmp(url, "https://", 8) != 0) {
        win32_set_err(out->error, sizeof out->error, "Invalid HTTPS request.");
        return false;
    }
    if (!app_url_is_public_http(url)) {
        win32_set_err(out->error, sizeof out->error, "Refused request to a private or local network address.");
        return false;
    }
    if ((bearer_token && bearer_token[0] && !app_http_token_safe(bearer_token)) ||
        !app_http_header_value_safe(accept_header) ||
        !app_http_header_value_safe(content_type) ||
        req_body_len > 4 * 1024 * 1024) {
        win32_set_err(out->error, sizeof out->error, "Invalid HTTP request parameters.");
        return false;
    }
    if (should_abort && should_abort(abort_user)) {
        win32_set_err(out->error, sizeof out->error, "Request cancelled.");
        return false;
    }
    if (max_response_bytes == 0) max_response_bytes = 4 * 1024 * 1024;

    wchar_t wide_url[2048], host[256] = { 0 }, path[2048] = { 0 };
    if (MultiByteToWideChar(CP_UTF8, 0, url, -1, wide_url, 2048) <= 0) {
        win32_set_err(out->error, sizeof out->error, "Invalid HTTPS URL.");
        return false;
    }
    URL_COMPONENTSW parts = {
        .dwStructSize = sizeof parts,
        .lpszHostName = host, .dwHostNameLength = 256,
        .lpszUrlPath = path, .dwUrlPathLength = 2048,
    };
    if (!WinHttpCrackUrl(wide_url, 0, 0, &parts) || !host[0] ||
        parts.nScheme != INTERNET_SCHEME_HTTPS) {
        win32_set_err(out->error, sizeof out->error, "Invalid HTTPS URL.");
        return false;
    }

    wchar_t ua_buf[256];
    const wchar_t *user_agent =
        MultiByteToWideChar(CP_UTF8, 0, APP_NAME "/" APP_VERSION, -1,
                            ua_buf, (int)(sizeof ua_buf / sizeof ua_buf[0])) > 0
            ? ua_buf : L"Mcode";
#ifdef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
    HINTERNET session = WinHttpOpen(user_agent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session && GetLastError() == ERROR_INVALID_PARAMETER) {
        session = WinHttpOpen(user_agent, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    }
#else
    HINTERNET session = WinHttpOpen(user_agent, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
#endif
    HINTERNET connect = NULL, request = NULL;
    char *body = NULL;
    char hdr_u8[2048] = "";
    wchar_t hdr_w[2048] = { 0 };
    bool ok = false;

    do {
        if (!session) {
            win32_set_err(out->error, sizeof out->error, "Could not initialize HTTP client.");
            break;
        }
        WinHttpSetTimeouts(session, 10000, 10000, 15000, 30000);
        connect = WinHttpConnect(session, host, parts.nPort, 0);
        if (!connect) {
            win32_set_err(out->error, sizeof out->error, "Could not connect to server.");
            break;
        }
        const wchar_t *wmethod = (strcmp(method, "POST") == 0) ? L"POST" : L"GET";
        request = WinHttpOpenRequest(connect, wmethod, path[0] ? path : L"/",
                                     NULL, WINHTTP_NO_REFERER,
                                     WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (!request) {
            win32_set_err(out->error, sizeof out->error, "Could not create HTTPS request.");
            break;
        }
        DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
        (void)WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof policy);

        size_t hlen = 0;
        if (accept_header && accept_header[0]) {
            int n = snprintf(hdr_u8 + hlen, sizeof hdr_u8 - hlen, "Accept: %s\r\n", accept_header);
            if (n > 0 && (size_t)n < sizeof hdr_u8 - hlen) hlen += (size_t)n;
        }
        if (content_type && content_type[0]) {
            int n = snprintf(hdr_u8 + hlen, sizeof hdr_u8 - hlen, "Content-Type: %s\r\n", content_type);
            if (n > 0 && (size_t)n < sizeof hdr_u8 - hlen) hlen += (size_t)n;
        }
        if (bearer_token && bearer_token[0]) {
            int n = snprintf(hdr_u8 + hlen, sizeof hdr_u8 - hlen, "Authorization: Bearer %s\r\n", bearer_token);
            if (n > 0 && (size_t)n < sizeof hdr_u8 - hlen) hlen += (size_t)n;
        }
        if (_wcsicmp(host, L"api.github.com") == 0) {
            int n = snprintf(hdr_u8 + hlen, sizeof hdr_u8 - hlen, "X-GitHub-Api-Version: 2022-11-28\r\n");
            if (n > 0 && (size_t)n < sizeof hdr_u8 - hlen) hlen += (size_t)n;
        }
        if (hlen > 0) {
            if (MultiByteToWideChar(CP_UTF8, 0, hdr_u8, -1, hdr_w, 2048) <= 0 ||
                !WinHttpAddRequestHeaders(request, hdr_w, (DWORD)-1L,
                                          WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE)) {
                win32_set_err(out->error, sizeof out->error, "Could not set HTTP headers.");
                break;
            }
        }
        if (should_abort && should_abort(abort_user)) {
            win32_set_err(out->error, sizeof out->error, "Request cancelled.");
            break;
        }
        if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                (LPVOID)(req_body && req_body_len > 0 ? req_body : WINHTTP_NO_REQUEST_DATA),
                                (DWORD)req_body_len, (DWORD)req_body_len, 0) ||
            !WinHttpReceiveResponse(request, NULL)) {
            win32_set_err(out->error, sizeof out->error, "Could not reach server.");
            break;
        }
        wchar_t final_w[2048] = { 0 };
        DWORD final_sz = (DWORD)sizeof final_w;
        if (WinHttpQueryOption(request, WINHTTP_OPTION_URL, final_w, &final_sz)) {
            char final_u8[2048] = "";
            if (WideCharToMultiByte(CP_UTF8, 0, final_w, -1, final_u8, (int)sizeof final_u8, NULL, NULL) <= 0 ||
                _strnicmp(final_u8, "https://", 8) != 0 ||
                !app_url_is_public_http(final_u8)) {
                win32_set_err(out->error, sizeof out->error, "Refused insecure or private redirect.");
                break;
            }
        }

        DWORD status = 0, ssz = sizeof status;
        if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 WINHTTP_HEADER_NAME_BY_INDEX, &status, &ssz, WINHTTP_NO_HEADER_INDEX) ||
            status == 0) {
            win32_set_err(out->error, sizeof out->error, "Could not read HTTP status.");
            break;
        }

        size_t cap = 4096, len = 0;
        body = (char *)malloc(cap);
        if (!body) {
            win32_set_err(out->error, sizeof out->error, "Out of memory.");
            break;
        }
        bool read_ok = true;
        for (;;) {
            if (should_abort && should_abort(abort_user)) {
                win32_set_err(out->error, sizeof out->error, "Request cancelled.");
                read_ok = false;
                break;
            }
            DWORD avail = 0, got = 0;
            if (!WinHttpQueryDataAvailable(request, &avail)) {
                win32_set_err(out->error, sizeof out->error, "Failed reading HTTP response.");
                read_ok = false;
                break;
            }
            if (avail == 0) break;
            if (len + (size_t)avail > max_response_bytes) {
                win32_set_err(out->error, sizeof out->error, "Response exceeded maximum allowed size.");
                read_ok = false;
                break;
            }
            if (len + (size_t)avail + 1 > cap) {
                size_t ncap = cap;
                while (ncap < len + (size_t)avail + 1) ncap *= 2;
                char *grown = (char *)realloc(body, ncap);
                if (!grown) {
                    win32_set_err(out->error, sizeof out->error, "Out of memory.");
                    read_ok = false;
                    break;
                }
                body = grown;
                cap = ncap;
            }
            if (!WinHttpReadData(request, body + len, avail, &got)) {
                win32_set_err(out->error, sizeof out->error, "Failed reading HTTP response.");
                read_ok = false;
                break;
            }
            if (got == 0) break;
            len += (size_t)got;
        }
        if (!read_ok) break;
        body[len] = '\0';
        out->status_code = (int)status;
        out->body = body;
        out->body_len = len;
        body = NULL;
        ok = true;
    } while (0);

    SecureZeroMemory(hdr_u8, sizeof hdr_u8);
    SecureZeroMemory(hdr_w, sizeof hdr_w);
    free(body);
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

static bool win32_run_hidden(const wchar_t *app_path, const wchar_t *cmdline,
                             app_updater_abort_fn should_abort, void *abort_user) {
    wchar_t buf[4096];
    wcsncpy(buf, cmdline, 4095);
    buf[4095] = L'\0';
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof si);
    ZeroMemory(&pi, sizeof pi);
    si.cb = sizeof si;
    if (!CreateProcessW(app_path, buf, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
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

static void win32_remove_tree_w(const wchar_t *path, int depth) {
    if (!path || !path[0] || depth > 16) return;
    DWORD attrs = GetFileAttributesW(path);
    if (attrs == INVALID_FILE_ATTRIBUTES) return;
    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
        if (attrs & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryW(path);
        else DeleteFileW(path);
        return;
    }
    if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
        wchar_t pat[MAX_PATH + 8];
        if (swprintf(pat, sizeof pat / sizeof pat[0], L"%ls\\*", path) > 0) {
            WIN32_FIND_DATAW fd;
            HANDLE h = FindFirstFileW(pat, &fd);
            if (h != INVALID_HANDLE_VALUE) {
                do {
                    if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                    wchar_t child[MAX_PATH + 256];
                    if (swprintf(child, sizeof child / sizeof child[0], L"%ls\\%ls", path, fd.cFileName) > 0) {
                        win32_remove_tree_w(child, depth + 1);
                    }
                } while (FindNextFileW(h, &fd));
                FindClose(h);
            }
        }
        RemoveDirectoryW(path);
    } else {
        DeleteFileW(path);
    }
}

static bool win32_escape_cmd_percent(const char *src, char *dst, size_t cap) {
    size_t w = 0;
    for (; src && *src; ++src) {
        if (*src == '%') {
            if (w + 2 >= cap) return false;
            dst[w++] = '%';
            dst[w++] = '%';
        } else {
            if (w + 1 >= cap) return false;
            dst[w++] = *src;
        }
    }
    dst[w] = '\0';
    return true;
}

static bool win32_extract_expected_sha256(const wchar_t *sums_w, const char *asset_name,
                                          char out_hex[65]) {
    FILE *f = _wfopen(sums_w, L"rb");
    if (!f) return false;
    char line[1024];
    bool found = false;
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') ++p;
        char *sp = p;
        while (*sp && *sp != ' ' && *sp != '\t') ++sp;
        if ((size_t)(sp - p) != 64) continue;
        bool hex_ok = true;
        for (int i = 0; i < 64; ++i) {
            if (!isxdigit((unsigned char)p[i])) { hex_ok = false; break; }
        }
        if (!hex_ok) continue;
        char *fn = sp;
        while (*fn == ' ' || *fn == '\t') ++fn;
        if (*fn == '*') ++fn;
        size_t flen = strlen(fn);
        while (flen > 0 && (fn[flen - 1] == '\r' || fn[flen - 1] == '\n' || fn[flen - 1] == ' ')) {
            fn[--flen] = '\0';
        }
        if (strcmp(fn, asset_name) == 0) {
            for (int i = 0; i < 64; ++i) out_hex[i] = (char)tolower((unsigned char)p[i]);
            out_hex[64] = '\0';
            found = true;
            break;
        }
    }
    fclose(f);
    return found;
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

    wchar_t ps_exe[MAX_PATH] = { 0 };
    if (!win32_powershell_exe(ps_exe, MAX_PATH)) {
        win32_set_err(err, err_cap, "Could not locate Windows PowerShell.");
        return false;
    }

    wchar_t work_dir[MAX_PATH] = { 0 }, zip_w[MAX_PATH] = { 0 }, sums_w[MAX_PATH] = { 0 },
            ext_w[MAX_PATH] = { 0 }, script_w[MAX_PATH] = { 0 };
    DWORD pid = GetCurrentProcessId();
    ULONGLONG tick = GetTickCount64();
    bool dir_created = false;
    for (unsigned int attempt = 0; attempt < 32; ++attempt) {
        int wn = swprintf(work_dir, MAX_PATH, L"%lsapp-update-%lu-%llu-%u",
                          tmp_root, (unsigned long)pid, (unsigned long long)tick, attempt);
        if (wn <= 0 || wn >= MAX_PATH) break;
        if (CreateDirectoryW(work_dir, NULL)) {
            dir_created = true;
            break;
        }
    }
    if (!dir_created) {
        win32_set_err(err, err_cap, "Could not create a unique temporary directory.");
        return false;
    }

    bool ok = false;
    do {
        int n1 = swprintf(zip_w, MAX_PATH, L"%ls\\update.zip", work_dir);
        int n2 = swprintf(sums_w, MAX_PATH, L"%ls\\SHA256SUMS.txt", work_dir);
        int n3 = swprintf(ext_w, MAX_PATH, L"%ls\\extract", work_dir);
        int n4 = swprintf(script_w, MAX_PATH, L"%ls\\apply_update.cmd", work_dir);
        if (n1 <= 0 || n1 >= MAX_PATH || n2 <= 0 || n2 >= MAX_PATH ||
            n3 <= 0 || n3 >= MAX_PATH || n4 <= 0 || n4 >= MAX_PATH) {
            win32_set_err(err, err_cap, "Temporary update path is too long.");
            break;
        }
        if (!CreateDirectoryW(ext_w, NULL)) {
            win32_set_err(err, err_cap, "Could not create extraction directory.");
            break;
        }

        char zip_u8[1024] = "", sums_u8[1024] = "", ext_u8[1024] = "";
        if (WideCharToMultiByte(CP_UTF8, 0, zip_w, -1, zip_u8, (int)sizeof zip_u8, NULL, NULL) <= 0 ||
            WideCharToMultiByte(CP_UTF8, 0, sums_w, -1, sums_u8, (int)sizeof sums_u8, NULL, NULL) <= 0 ||
            WideCharToMultiByte(CP_UTF8, 0, ext_w, -1, ext_u8, (int)sizeof ext_u8, NULL, NULL) <= 0) {
            win32_set_err(err, err_cap, "Temporary path error.");
            break;
        }

        char asset_name[256], url[1024], sums_url[1024];
        snprintf(asset_name, sizeof asset_name, "%s-%s-windows-%s.zip", slash + 1, tag, arch);
        snprintf(url, sizeof url, "https://github.com/%s/releases/download/%s/%s", repo, tag, asset_name);
        snprintf(sums_url, sizeof sums_url, "https://github.com/%s/releases/download/%s/SHA256SUMS.txt", repo, tag);
        if (!app_http_download_file(url, zip_u8, 256u * 1024u * 1024u, should_abort, abort_user)) {
            win32_set_err(err, err_cap, "Could not download the Windows release archive.");
            break;
        }

        char zip_b64[1600], ext_b64[1600];
        if (!win32_b64_encode(zip_u8, zip_b64, sizeof zip_b64) ||
            !win32_b64_encode(ext_u8, ext_b64, sizeof ext_b64)) {
            win32_set_err(err, err_cap, "Temporary path encoding error.");
            break;
        }

        if (!app_http_download_file(sums_url, sums_u8, 256u * 1024u, should_abort, abort_user)) {
            win32_set_err(err, err_cap,
                          (should_abort && should_abort(abort_user))
                              ? "Update cancelled."
                              : "Could not download release SHA256SUMS.txt for verification.");
            break;
        }
        char expected_hex[65] = "";
        if (!win32_extract_expected_sha256(sums_w, asset_name, expected_hex)) {
            win32_set_err(err, err_cap, "Release SHA256SUMS.txt did not contain this archive.");
            break;
        }
        char verify_u8[2200];
        snprintf(verify_u8, sizeof verify_u8,
                 "powershell.exe -NoProfile -NonInteractive -Command "
                 "\"$p=[Text.Encoding]::UTF8.GetString([Convert]::FromBase64String('%s'));"
                 "$h=(Get-FileHash -Algorithm SHA256 -LiteralPath $p).Hash.ToLowerInvariant();"
                 "if($h -ne '%s'){exit 1}\"", zip_b64, expected_hex);
        wchar_t verify_w[2200];
        if (MultiByteToWideChar(CP_UTF8, 0, verify_u8, -1, verify_w, 2200) <= 0 ||
            !win32_run_hidden(ps_exe, verify_w, should_abort, abort_user)) {
            win32_set_err(err, err_cap, "Downloaded update failed SHA-256 checksum verification.");
            break;
        }

        char extract_u8[3800];
        snprintf(extract_u8, sizeof extract_u8,
                 "powershell.exe -NoProfile -NonInteractive -Command "
                 "\"$z=[Text.Encoding]::UTF8.GetString([Convert]::FromBase64String('%s'));"
                 "$d=[Text.Encoding]::UTF8.GetString([Convert]::FromBase64String('%s'));"
                 "Expand-Archive -Force -LiteralPath $z -DestinationPath $d\"",
                 zip_b64, ext_b64);
        wchar_t extract_cmd[3800];
        if (MultiByteToWideChar(CP_UTF8, 0, extract_u8, -1, extract_cmd, 3800) <= 0 ||
            !win32_run_hidden(ps_exe, extract_cmd, should_abort, abort_user)) {
            win32_set_err(err, err_cap, "Could not extract the Windows update archive.");
            break;
        }

        /* Locate extracted .exe (skipping directories) */
        wchar_t search[MAX_PATH] = { 0 }, new_exe[MAX_PATH] = L"";
        int sn = swprintf(search, MAX_PATH, L"%ls\\*.exe", ext_w);
        if (sn <= 0 || sn >= MAX_PATH) {
            win32_set_err(err, err_cap, "Extraction path is too long.");
            break;
        }
        WIN32_FIND_DATAW fd;
        HANDLE fh = FindFirstFileW(search, &fd);
        if (fh != INVALID_HANDLE_VALUE) {
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                int en = swprintf(new_exe, MAX_PATH, L"%ls\\%ls", ext_w, fd.cFileName);
                if (en <= 0 || en >= MAX_PATH) new_exe[0] = L'\0';
                break;
            } while (FindNextFileW(fh, &fd));
            FindClose(fh);
        }
        if (!new_exe[0]) {
            win32_set_err(err, err_cap, "Downloaded archive does not contain an executable.");
            break;
        }

        FILE *sf = _wfopen(script_w, L"wb");
        if (!sf) {
            win32_set_err(err, err_cap, "Could not stage update script.");
            break;
        }
        char cur_u8[1024] = "", new_u8[1024] = "", work_u8[1024] = "";
        char cur_esc[2048] = "", new_esc[2048] = "", work_esc[2048] = "";
        if (WideCharToMultiByte(CP_UTF8, 0, cur_exe, -1, cur_u8, (int)sizeof cur_u8, NULL, NULL) <= 0 ||
            WideCharToMultiByte(CP_UTF8, 0, new_exe, -1, new_u8, (int)sizeof new_u8, NULL, NULL) <= 0 ||
            WideCharToMultiByte(CP_UTF8, 0, work_dir, -1, work_u8, (int)sizeof work_u8, NULL, NULL) <= 0 ||
            !win32_escape_cmd_percent(cur_u8, cur_esc, sizeof cur_esc) ||
            !win32_escape_cmd_percent(new_u8, new_esc, sizeof new_esc) ||
            !win32_escape_cmd_percent(work_u8, work_esc, sizeof work_esc)) {
            fclose(sf);
            win32_set_err(err, err_cap, "Update path is too long.");
            break;
        }
        fprintf(sf,
                "@echo off\r\n"
                "chcp 65001 >NUL\r\n"
                "setlocal\r\n"
                "for /L %%%%i in (1,1,60) do (\r\n"
                "  tasklist /FI \"PID eq %lu\" 2>NUL | find \"%lu\" >NUL\r\n"
                "  if errorlevel 1 goto :swap\r\n"
                "  timeout /t 1 /nobreak >NUL\r\n"
                ")\r\n"
                ":swap\r\n"
                "move /Y \"%s\" \"%s\" >NUL\r\n"
                "if errorlevel 1 exit /b 1\r\n"
                "start \"\" \"%s\"\r\n"
                "rd /S /Q \"%s\" >NUL 2>&1\r\n",
                (unsigned long)pid, (unsigned long)pid, new_esc, cur_esc, cur_esc, work_esc);
        fclose(sf);

        if (relaunch_path && relaunch_cap > 0) {
            if (WideCharToMultiByte(CP_UTF8, 0, script_w, -1, relaunch_path, (int)relaunch_cap, NULL, NULL) <= 0) {
                relaunch_path[0] = '\0';
                win32_set_err(err, err_cap, "Update relaunch path is too long.");
                break;
            }
        }
        ok = true;
    } while (0);

    if (!ok) win32_remove_tree_w(work_dir, 0);
    return ok;
}

static void win32_cleanup_pattern_w(const wchar_t *dir, const wchar_t *pattern) {
    wchar_t search[MAX_PATH] = { 0 };
    int sn = swprintf(search, MAX_PATH, L"%ls\\%ls", dir, pattern);
    if (sn <= 0 || sn >= MAX_PATH) return;
    WIN32_FIND_DATAW fd;
    HANDLE fh = FindFirstFileW(search, &fd);
    if (fh == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        wchar_t full[MAX_PATH] = { 0 };
        int fn = swprintf(full, MAX_PATH, L"%ls\\%ls", dir, fd.cFileName);
        if (fn > 0 && fn < MAX_PATH) {
            (void)DeleteFileW(full);
        }
    } while (FindNextFileW(fh, &fd));
    FindClose(fh);
}

/* Windows allows renaming a running .exe within the same directory, so swap the
 * new binary into place before exiting to avoid losing the update if a helper
 * process is terminated during shutdown. */
static bool win32_swap_running_exe(const wchar_t *new_exe, const wchar_t *cur_exe,
                                   const wchar_t *cur_dir, DWORD pid,
                                   wchar_t *backup_out, size_t backup_cap) {
    if (backup_out && backup_cap > 0) backup_out[0] = L'\0';
    if (!new_exe || !new_exe[0] || !cur_exe || !cur_exe[0] || !cur_dir || !cur_dir[0]) {
        return false;
    }

    const wchar_t *exe_name = wcsrchr(cur_exe, L'\\');
    if (exe_name && exe_name[1]) {
        wchar_t pat_old[MAX_PATH] = { 0 }, pat_new[MAX_PATH] = { 0 };
        int po = swprintf(pat_old, MAX_PATH, L"%ls.old.*", exe_name + 1);
        int pn = swprintf(pat_new, MAX_PATH, L"%ls.new.*", exe_name + 1);
        if (po > 0 && po < MAX_PATH) win32_cleanup_pattern_w(cur_dir, pat_old);
        if (pn > 0 && pn < MAX_PATH) win32_cleanup_pattern_w(cur_dir, pat_new);
    }

    wchar_t staged[MAX_PATH] = { 0 }, backup[MAX_PATH] = { 0 };
    int n1 = swprintf(staged, MAX_PATH, L"%ls.new.%lu", cur_exe, (unsigned long)pid);
    int n2 = swprintf(backup, MAX_PATH, L"%ls.old.%lu", cur_exe, (unsigned long)pid);
    if (n1 <= 0 || n1 >= MAX_PATH || n2 <= 0 || n2 >= MAX_PATH) {
        return false;
    }

    (void)DeleteFileW(staged);
    (void)DeleteFileW(backup);
    if (!CopyFileW(new_exe, staged, FALSE)) {
        return false;
    }
    if (!MoveFileExW(cur_exe, backup, MOVEFILE_REPLACE_EXISTING)) {
        (void)DeleteFileW(staged);
        return false;
    }
    if (!MoveFileExW(staged, cur_exe, MOVEFILE_REPLACE_EXISTING)) {
        (void)MoveFileExW(backup, cur_exe, MOVEFILE_REPLACE_EXISTING);
        (void)DeleteFileW(staged);
        return false;
    }
    if (backup_out && backup_cap > 0) {
        wcsncpy(backup_out, backup, backup_cap - 1);
        backup_out[backup_cap - 1] = L'\0';
    }
    return true;
}

static bool win32_deadline_abort(void *user) {
    ULONGLONG deadline = *(const ULONGLONG *)user;
    return GetTickCount64() >= deadline;
}

static bool win32_write_relaunch_ps1(const wchar_t *ps1_w, DWORD pid, const char *dat_b64,
                                     int wait_task_iters, bool unregister_helper_task) {
    char script[4096];
    if (!app_win32_build_relaunch_ps1((unsigned long)pid, dat_b64, wait_task_iters,
                                      unregister_helper_task, script, sizeof script)) {
        return false;
    }
    FILE *pf = _wfopen(ps1_w, L"wb");
    if (!pf) return false;
    size_t len = strlen(script);
    bool ok = (fwrite(script, 1, len, pf) == len);
    if (fclose(pf) != 0) ok = false;
    return ok;
}

static bool win32_spawn_relaunch_ps(const wchar_t *ps_exe, const char *ps1_b64, DWORD flags) {
    char cmd_u8[4096];
    if (!app_win32_build_relaunch_run_cmd(ps1_b64, cmd_u8, sizeof cmd_u8)) return false;
    wchar_t wcmd[4096];
    if (MultiByteToWideChar(CP_UTF8, 0, cmd_u8, -1, wcmd, 4096) <= 0) return false;

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof si);
    ZeroMemory(&pi, sizeof pi);
    si.cb = sizeof si;
    if (!CreateProcessW(ps_exe, wcmd, NULL, NULL, FALSE, flags, NULL, NULL, &si, &pi)) {
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

static bool win32_start_relaunch_task(const wchar_t *ps_exe, const char *ps1_b64) {
    char ps_u8[1024] = "", ps_b64[1600] = "";
    if (WideCharToMultiByte(CP_UTF8, 0, ps_exe, -1, ps_u8, (int)sizeof ps_u8, NULL, NULL) <= 0 ||
        !win32_b64_encode(ps_u8, ps_b64, sizeof ps_b64)) {
        return false;
    }
    char cmd_u8[4096];
    if (!app_win32_build_relaunch_task_cmd(ps_b64, ps1_b64, cmd_u8, sizeof cmd_u8)) {
        return false;
    }
    wchar_t wcmd[4096];
    if (MultiByteToWideChar(CP_UTF8, 0, cmd_u8, -1, wcmd, 4096) <= 0) return false;
    ULONGLONG deadline = GetTickCount64() + 15000ULL;
    return win32_run_hidden(ps_exe, wcmd, win32_deadline_abort, &deadline);
}

bool app_updater_win32_relaunch_argv(const char *relaunch_path, const char *quoted_args) {
    if (!relaunch_path || !relaunch_path[0]) return false;

    wchar_t work_dir[MAX_PATH] = { 0 };
    if (MultiByteToWideChar(CP_UTF8, 0, relaunch_path, -1, work_dir, MAX_PATH) <= 0) return false;
    wchar_t *sep = wcsrchr(work_dir, L'\\');
    wchar_t *fsep = wcsrchr(work_dir, L'/');
    if (fsep && (!sep || fsep > sep)) sep = fsep;
    if (!sep || sep == work_dir) return false;
    *sep = L'\0';

    wchar_t search[MAX_PATH] = { 0 }, new_exe[MAX_PATH] = L"";
    int sn = swprintf(search, MAX_PATH, L"%ls\\extract\\*.exe", work_dir);
    if (sn <= 0 || sn >= MAX_PATH) return false;
    WIN32_FIND_DATAW fd;
    HANDLE fh = FindFirstFileW(search, &fd);
    if (fh != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            int en = swprintf(new_exe, MAX_PATH, L"%ls\\extract\\%ls", work_dir, fd.cFileName);
            if (en <= 0 || en >= MAX_PATH) new_exe[0] = L'\0';
            break;
        } while (FindNextFileW(fh, &fd));
        FindClose(fh);
    }
    if (!new_exe[0]) return false;

    wchar_t cur_exe[MAX_PATH] = { 0 }, cur_dir[MAX_PATH] = { 0 }, ps_exe[MAX_PATH] = { 0 };
    if (!win32_exe_paths(cur_exe, MAX_PATH, cur_dir, MAX_PATH) ||
        !win32_powershell_exe(ps_exe, MAX_PATH)) {
        return false;
    }

    DWORD pid = GetCurrentProcessId();
    wchar_t backup_exe[MAX_PATH] = { 0 };
    bool swapped = win32_swap_running_exe(new_exe, cur_exe, cur_dir, pid, backup_exe, MAX_PATH);

    wchar_t dat_w[MAX_PATH] = { 0 }, ps1_w[MAX_PATH] = { 0 };
    int dn = swprintf(dat_w, MAX_PATH, L"%ls\\relaunch.dat", work_dir);
    int pn = swprintf(ps1_w, MAX_PATH, L"%ls\\relaunch.ps1", work_dir);
    if (dn <= 0 || dn >= MAX_PATH || pn <= 0 || pn >= MAX_PATH) return false;

    char new_u8[1024] = "", cur_u8[1024] = "", work_u8[1024] = "", dat_u8[1024] = "";
    char ps1_u8[1024] = "", backup_u8[1024] = "";
    char new_b64[1600] = "", cur_b64[1600] = "", work_b64[1600] = "", dat_b64[1600] = "";
    char ps1_b64[1600] = "", backup_b64[1600] = "";
    if ((!swapped &&
         (WideCharToMultiByte(CP_UTF8, 0, new_exe, -1, new_u8, (int)sizeof new_u8, NULL, NULL) <= 0 ||
          !win32_b64_encode(new_u8, new_b64, sizeof new_b64))) ||
        WideCharToMultiByte(CP_UTF8, 0, cur_exe, -1, cur_u8, (int)sizeof cur_u8, NULL, NULL) <= 0 ||
        WideCharToMultiByte(CP_UTF8, 0, work_dir, -1, work_u8, (int)sizeof work_u8, NULL, NULL) <= 0 ||
        WideCharToMultiByte(CP_UTF8, 0, dat_w, -1, dat_u8, (int)sizeof dat_u8, NULL, NULL) <= 0 ||
        WideCharToMultiByte(CP_UTF8, 0, ps1_w, -1, ps1_u8, (int)sizeof ps1_u8, NULL, NULL) <= 0 ||
        !win32_b64_encode(cur_u8, cur_b64, sizeof cur_b64) ||
        !win32_b64_encode(work_u8, work_b64, sizeof work_b64) ||
        !win32_b64_encode(dat_u8, dat_b64, sizeof dat_b64) ||
        !win32_b64_encode(ps1_u8, ps1_b64, sizeof ps1_b64)) {
        return false;
    }
    if (swapped && backup_exe[0] &&
        WideCharToMultiByte(CP_UTF8, 0, backup_exe, -1, backup_u8, (int)sizeof backup_u8, NULL, NULL) > 0) {
        (void)win32_b64_encode(backup_u8, backup_b64, sizeof backup_b64);
    }

    const char *args_str = quoted_args ? quoted_args : "";
    size_t args_len = strlen(args_str);
    size_t args_b64_cap = ((args_len + 2) / 3) * 4 + 1;
    char *args_b64 = (char *)malloc(args_b64_cap);
    if (!args_b64) return false;
    bool b64_ok = win32_b64_encode(args_str, args_b64, args_b64_cap);

    FILE *df = b64_ok ? _wfopen(dat_w, L"wb") : NULL;
    bool wrote = false;
    if (df) {
        wrote = fprintf(df, "%s\n%s\n%s\n%s\n%s\n",
                        new_b64, cur_b64, work_b64, args_b64, backup_b64) > 0;
        if (fclose(df) != 0) wrote = false;
    }
    free(args_b64);
    if (!wrote) return false;

    BOOL in_job = TRUE;
    if (!IsProcessInJob(GetCurrentProcess(), NULL, &in_job)) {
        in_job = TRUE;
    }

    const DWORD base_flags = CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP;
    if (!in_job) {
        if (!win32_write_relaunch_ps1(ps1_w, pid, dat_b64, 40, false)) return false;
        return win32_spawn_relaunch_ps(ps_exe, ps1_b64, base_flags);
    }

    /* Inside a Job Object (e.g. McodeWorker Scheduled Task), escape the job first so
     * Task Scheduler does not kill the helper or keep McodeWorker in 'Running' state. */
    if (win32_write_relaunch_ps1(ps1_w, pid, dat_b64, 40, false) &&
        win32_spawn_relaunch_ps(ps_exe, ps1_b64, base_flags | CREATE_BREAKAWAY_FROM_JOB)) {
        return true;
    }
    if (win32_write_relaunch_ps1(ps1_w, pid, dat_b64, 40, true) &&
        win32_start_relaunch_task(ps_exe, ps1_b64)) {
        return true;
    }
    if (!win32_write_relaunch_ps1(ps1_w, pid, dat_b64, 8, false)) return false;
    return win32_spawn_relaunch_ps(ps_exe, ps1_b64, base_flags);
}

struct app_fs_watch {
    HANDLE dir_handle;
    HANDLE stop_event;
    HANDLE thread;
    app_fs_watch_cb on_change;
    void *user;
    volatile LONG stopped;
};

static DWORD WINAPI win32_fs_watch_thread(LPVOID arg) {
    app_fs_watch *w = (app_fs_watch *)arg;
    HANDLE io_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!io_ev) return 0;

    DWORD *buf = (DWORD *)malloc(65536);
    if (!buf) {
        CloseHandle(io_ev);
        return 0;
    }

    const DWORD filter = FILE_NOTIFY_CHANGE_FILE_NAME |
                         FILE_NOTIFY_CHANGE_DIR_NAME |
                         FILE_NOTIFY_CHANGE_LAST_WRITE |
                         FILE_NOTIFY_CHANGE_SIZE;

    while (!InterlockedCompareExchange(&w->stopped, 0, 0)) {
        ResetEvent(io_ev);
        OVERLAPPED ov;
        ZeroMemory(&ov, sizeof ov);
        ov.hEvent = io_ev;

        BOOL started = ReadDirectoryChangesW(
            w->dir_handle, buf, 65536, TRUE, filter, NULL, &ov, NULL);
        if (!started) break;

        HANDLE waits[2] = { io_ev, w->stop_event };
        DWORD wr = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
        if (wr != WAIT_OBJECT_0) {
            CancelIoEx(w->dir_handle, &ov);
            DWORD dummy = 0;
            (void)GetOverlappedResult(w->dir_handle, &ov, &dummy, TRUE);
            break;
        }

        DWORD bytes = 0;
        if (!GetOverlappedResult(w->dir_handle, &ov, &bytes, FALSE)) {
            DWORD err = GetLastError();
            if (err == ERROR_OPERATION_ABORTED) break;
            if (err == ERROR_NOTIFY_ENUM_DIR && !InterlockedCompareExchange(&w->stopped, 0, 0) && w->on_change) {
                w->on_change(w->user);
            }
            continue;
        }

        if (InterlockedCompareExchange(&w->stopped, 0, 0)) break;

        bool relevant = (bytes == 0);
        if (bytes > 0) {
            const BYTE *ptr = (const BYTE *)buf;
            for (;;) {
                const FILE_NOTIFY_INFORMATION *fni = (const FILE_NOTIFY_INFORMATION *)ptr;
                int wchars = (int)(fni->FileNameLength / sizeof(WCHAR));
                char rel[1024];
                int u8 = WideCharToMultiByte(CP_UTF8, 0, fni->FileName, wchars,
                                             rel, (int)sizeof rel - 1, NULL, NULL);
                if (u8 > 0) {
                    rel[u8] = '\0';
                    if (app_fs_watch_path_is_relevant(rel)) {
                        relevant = true;
                        break;
                    }
                }
                if (fni->NextEntryOffset == 0) break;
                if ((size_t)(ptr - (const BYTE *)buf) + fni->NextEntryOffset >= bytes) break;
                ptr += fni->NextEntryOffset;
            }
        }
        if (relevant && !InterlockedCompareExchange(&w->stopped, 0, 0) && w->on_change) {
            w->on_change(w->user);
        }
    }

    free(buf);
    CloseHandle(io_ev);
    return 0;
}

app_fs_watch *app_fs_watch_start(const char *root_path, app_fs_watch_cb on_change, void *user) {
    if (!root_path || !root_path[0] || !on_change) return NULL;
    wchar_t wroot[4096];
    if (MultiByteToWideChar(CP_UTF8, 0, root_path, -1, wroot, 4096) <= 0) return NULL;

    HANDLE dir = CreateFileW(
        wroot, FILE_LIST_DIRECTORY,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, NULL);
    if (dir == INVALID_HANDLE_VALUE) return NULL;

    app_fs_watch *w = (app_fs_watch *)calloc(1, sizeof *w);
    if (!w) {
        CloseHandle(dir);
        return NULL;
    }
    w->dir_handle = dir;
    w->on_change = on_change;
    w->user = user;
    w->stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!w->stop_event) {
        CloseHandle(dir);
        free(w);
        return NULL;
    }
    w->thread = CreateThread(NULL, 0, win32_fs_watch_thread, w, 0, NULL);
    if (!w->thread) {
        CloseHandle(w->stop_event);
        CloseHandle(dir);
        free(w);
        return NULL;
    }
    return w;
}

void app_fs_watch_stop(app_fs_watch *watch) {
    if (!watch) return;
    InterlockedExchange(&watch->stopped, 1);
    if (watch->stop_event) SetEvent(watch->stop_event);
    if (watch->dir_handle && watch->dir_handle != INVALID_HANDLE_VALUE) {
        CancelIoEx(watch->dir_handle, NULL);
    }
    if (watch->thread) {
        WaitForSingleObject(watch->thread, INFINITE);
        CloseHandle(watch->thread);
    }
    if (watch->stop_event) CloseHandle(watch->stop_event);
    if (watch->dir_handle && watch->dir_handle != INVALID_HANDLE_VALUE) {
        CloseHandle(watch->dir_handle);
    }
    free(watch);
}

bool app_window_wake_event_loop(void *native_window, const char *backend) {
    if (!native_window || !backend || strcmp(backend, "win32") != 0) return false;
    PostMessageW((HWND)native_window, WM_NULL, 0, 0);
    return true;
}

bool app_quick_preview_supported(void) { return false; }
bool app_quick_preview_is_visible(void) { return false; }
bool app_quick_preview_toggle(void *native_window, const char *backend,
                              const char *const *paths, int count, int start_index,
                              float src_x, float src_y, float src_w, float src_h) {
    (void)native_window; (void)backend; (void)paths; (void)count; (void)start_index;
    (void)src_x; (void)src_y; (void)src_w; (void)src_h;
    return false;
}
void app_quick_preview_update(void *native_window, const char *backend,
                              const char *const *paths, int count, int start_index,
                              float src_x, float src_y, float src_w, float src_h) {
    (void)native_window; (void)backend; (void)paths; (void)count; (void)start_index;
    (void)src_x; (void)src_y; (void)src_w; (void)src_h;
}
void app_quick_preview_close(void *native_window, const char *backend) {
    (void)native_window; (void)backend;
}
bool app_quick_preview_step(int delta) {
    (void)delta;
    return false;
}
