#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif

#include "app_config.h"
#include "fs_watch_filter.h"
#include "net_safety.h"
#include "platform.h"
#include <cui/cui_app.h>
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/inotify.h>
#endif

#if defined(__has_include)
#if __has_include(<X11/Xlib.h>) && __has_include(<X11/Xatom.h>) && __has_include(<X11/Xutil.h>)
#define APP_HAVE_X11 1
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#endif
#endif

static bool linux_run_process(char *const argv[], char *out, size_t out_cap,
                              app_updater_abort_fn should_abort, void *abort_user,
                              const char *cancel_msg, const char *fail_msg,
                              char *err, size_t err_cap);

static int linux_probe_kde_dark(void) {
    const char *home = getenv("HOME");
    if (!home || !home[0]) return -1;
    char path[PATH_MAX];
    int n = snprintf(path, sizeof path, "%s/.config/kdeglobals", home);
    if (n <= 0 || (size_t)n >= sizeof path) return -1;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    char line[256];
    int result = -1;
    while (fgets(line, sizeof line, f)) {
        if (strncasecmp(line, "ColorScheme=", 12) == 0) {
            for (const char *p = line + 12; *p; ++p) {
                if (tolower((unsigned char)p[0]) == 'd' &&
                    tolower((unsigned char)p[1]) == 'a' &&
                    tolower((unsigned char)p[2]) == 'r' &&
                    tolower((unsigned char)p[3]) == 'k') {
                    result = 1;
                    break;
                }
            }
            if (result < 0) result = 0;
            break;
        }
    }
    fclose(f);
    return result;
}

int app_system_dark(void) {
    const char *gtk = getenv("GTK_THEME");
    if (gtk && gtk[0]) {
        for (const char *p = gtk; *p; ++p) {
            if (tolower((unsigned char)p[0]) == 'd' &&
                tolower((unsigned char)p[1]) == 'a' &&
                tolower((unsigned char)p[2]) == 'r' &&
                tolower((unsigned char)p[3]) == 'k')
                return 1;
        }
        return 0;
    }

    static int cached = -2;
    static time_t cached_at = 0;
    time_t now = time(NULL);
    if (cached != -2 && now >= cached_at && (now - cached_at) < 2) {
        return cached;
    }
    cached_at = now;

    /* Check GNOME / freedesktop gsettings color-scheme */
    char out[128] = "";
    char *argv[] = { "gsettings", "get", "org.gnome.desktop.interface", "color-scheme", NULL };
    if (linux_run_process(argv, out, sizeof out, NULL, NULL, NULL, NULL, NULL, 0) && out[0]) {
        if (strstr(out, "prefer-dark")) { cached = 1; return 1; }
        if (strstr(out, "prefer-light") || strstr(out, "default")) { cached = 0; return 0; }
    }

    int kde = linux_probe_kde_dark();
    if (kde >= 0) { cached = kde; return kde; }

    cached = -1;
    return -1;
}

bool app_os_info(char *out, size_t capacity) {
    if (!out || capacity == 0) return false;
    struct utsname u;
    if (uname(&u) == 0) {
        int n = snprintf(out, capacity, "%s %s (%s)", u.sysname, u.release, u.machine);
        return n > 0 && (size_t)n < capacity;
    }
    int n = snprintf(out, capacity, "Linux");
    return n > 0 && (size_t)n < capacity;
}

#ifdef APP_HAVE_X11
static Display *g_x11_dpy = NULL;
static bool g_x11_tried = false;
static int (*g_x11_prev_err_handler)(Display *, XErrorEvent *) = NULL;
static volatile sig_atomic_t g_x11_last_err = 0;

static int x11_nonfatal_error_handler(Display *dpy, XErrorEvent *ev) {
    if (dpy == g_x11_dpy && ev) {
        g_x11_last_err = ev->error_code;
        return 0;
    }
    if (g_x11_prev_err_handler) return g_x11_prev_err_handler(dpy, ev);
    return 0;
}

static Display *x11_display(void) {
    if (!g_x11_tried) {
        g_x11_tried = true;
        g_x11_dpy = XOpenDisplay(NULL);
        if (g_x11_dpy) {
            int fd = ConnectionNumber(g_x11_dpy);
            if (fd >= 0) (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
            g_x11_prev_err_handler = XSetErrorHandler(x11_nonfatal_error_handler);
        }
    }
    g_x11_last_err = 0;
    return g_x11_dpy;
}

static void x11_frame_extents(Display *dpy, Window win, int *left, int *top) {
    *left = 0;
    *top = 0;
    Atom prop = XInternAtom(dpy, "_NET_FRAME_EXTENTS", True);
    if (!prop) return;
    Atom actual_type = 0;
    int actual_format = 0;
    unsigned long nitems = 0, bytes_after = 0;
    unsigned char *data = NULL;
    if (XGetWindowProperty(dpy, win, prop, 0, 4, False, XA_CARDINAL,
                           &actual_type, &actual_format, &nitems, &bytes_after, &data) == Success && data) {
        if (actual_format == 32 && nitems >= 4) {
            long *extents = (long *)data;
            *left = (int)extents[0];
            *top = (int)extents[2];
        }
        XFree(data);
    }
}

static bool x11_window_has_abnormal_state(Display *dpy, Window win) {
    Atom prop = XInternAtom(dpy, "_NET_WM_STATE", True);
    if (!prop) return false;
    Atom hidden = XInternAtom(dpy, "_NET_WM_STATE_HIDDEN", True);
    Atom max_h = XInternAtom(dpy, "_NET_WM_STATE_MAXIMIZED_HORZ", True);
    Atom max_v = XInternAtom(dpy, "_NET_WM_STATE_MAXIMIZED_VERT", True);
    Atom actual_type = 0;
    int actual_format = 0;
    unsigned long nitems = 0, bytes_after = 0;
    unsigned char *data = NULL;
    bool abnormal = false;
    if (XGetWindowProperty(dpy, win, prop, 0, 64, False, XA_ATOM,
                           &actual_type, &actual_format, &nitems, &bytes_after, &data) == Success && data) {
        if (actual_type == XA_ATOM && actual_format == 32) {
            Atom *atoms = (Atom *)data;
            for (unsigned long i = 0; i < nitems; ++i) {
                if ((hidden && atoms[i] == hidden) ||
                    (max_h && atoms[i] == max_h) ||
                    (max_v && atoms[i] == max_v)) {
                    abnormal = true;
                    break;
                }
            }
        }
        XFree(data);
    }
    return abnormal;
}
#endif

bool app_window_is_normal(void *native_window, const char *backend) {
    if (!native_window || !backend) return true;
#ifdef APP_HAVE_X11
    if (strcmp(backend, "x11") == 0) {
        Display *dpy = x11_display();
        if (!dpy) return true;
        Window win = (Window)(uintptr_t)native_window;
        XWindowAttributes attr;
        if (!XGetWindowAttributes(dpy, win, &attr) || attr.map_state != IsViewable) return false;
        return !x11_window_has_abnormal_state(dpy, win);
    }
#endif
    return true;
}

bool app_window_get_pos(void *native_window, const char *backend, int *x, int *y) {
    if (!native_window || !backend || !x || !y) return false;
#ifdef APP_HAVE_X11
    if (strcmp(backend, "x11") == 0) {
        Display *dpy = x11_display();
        if (!dpy) return false;
        Window win = (Window)(uintptr_t)native_window;
        XWindowAttributes attr;
        Window child = 0;
        int rx = 0, ry = 0;
        if (!XGetWindowAttributes(dpy, win, &attr) || !attr.root || attr.map_state != IsViewable)
            return false;
        if (x11_window_has_abnormal_state(dpy, win)) return false;
        if (!XTranslateCoordinates(dpy, win, attr.root, 0, 0, &rx, &ry, &child)) return false;
        int left = 0, top = 0;
        x11_frame_extents(dpy, win, &left, &top);
        *x = rx - left;
        *y = ry - top;
        return true;
    }
#endif
    return false;
}

bool app_window_get_bounds(void *native_window, const char *backend,
                           bool *fullscreen, bool *normal,
                           int *width, int *height,
                           bool *has_pos, int *x, int *y) {
    (void)native_window;
    (void)backend;
    (void)fullscreen;
    (void)normal;
    (void)width;
    (void)height;
    (void)has_pos;
    (void)x;
    (void)y;
    return false;
}

bool app_window_set_pos(void *native_window, const char *backend, int x, int y) {
    if (!native_window || !backend) return false;
    if (x < APP_WINDOW_POS_MIN || x > APP_WINDOW_POS_MAX ||
        y < APP_WINDOW_POS_MIN || y > APP_WINDOW_POS_MAX)
        return false;
#ifdef APP_HAVE_X11
    if (strcmp(backend, "x11") == 0) {
        Display *dpy = x11_display();
        if (!dpy) return false;
        Window win = (Window)(uintptr_t)native_window;
        XWindowAttributes attr;
        if (!XGetWindowAttributes(dpy, win, &attr)) return false;
        int scr = DefaultScreen(dpy);
        int sw = DisplayWidth(dpy, scr);
        int sh = DisplayHeight(dpy, scr);
        if (x + attr.width < 64 || x > sw - 64 || y < 0 || y > sh - 48) return false;
        XMoveWindow(dpy, win, x, y);
        XFlush(dpy);
        return true;
    }
#endif
    return false;
}

void app_window_center(void *native_window, const char *backend, int width, int height) {
    if (!native_window || !backend) return;
#ifdef APP_HAVE_X11
    if (strcmp(backend, "x11") == 0) {
        Display *dpy = x11_display();
        if (!dpy) return;
        Window win = (Window)(uintptr_t)native_window;
        int win_w = 0, win_h = 0;
        if (width > 0 && height > 0) {
            cui_ctx *ui = cui_app_ui(NULL);
            float scale = ui ? cui_dpi_scale(ui) : 1.0f;
            if (scale <= 0.0f) scale = 1.0f;
            win_w = (int)((float)width * scale + 0.5f);
            win_h = (int)((float)height * scale + 0.5f);
        } else {
            XWindowAttributes attr;
            if (!XGetWindowAttributes(dpy, win, &attr)) return;
            win_w = attr.width;
            win_h = attr.height;
        }
        int scr = DefaultScreen(dpy);
        int cx = (DisplayWidth(dpy, scr) - win_w) / 2;
        int cy = (DisplayHeight(dpy, scr) - win_h) / 2;
        XMoveWindow(dpy, win, cx > 0 ? cx : 0, cy > 0 ? cy : 0);
        XFlush(dpy);
    }
#else
    (void)width;
    (void)height;
#endif
}

void app_window_apply_metadata(void *native_window, const char *backend) {
    if (!native_window || !backend) return;
#ifdef APP_HAVE_X11
    if (strcmp(backend, "x11") == 0 && APP_BUNDLE_ID[0] != '\0') {
        Display *dpy = x11_display();
        if (!dpy) return;
        Window win = (Window)(uintptr_t)native_window;
        XClassHint *hint = XAllocClassHint();
        if (!hint) return;
        char wm_class[256];
        snprintf(wm_class, sizeof wm_class, "%s", APP_BUNDLE_ID);
        hint->res_name = wm_class;
        hint->res_class = wm_class;
        XSetClassHint(dpy, win, hint);
        XFree(hint);
        XFlush(dpy);
    }
#endif
}

static app_window_hooks g_x11_hooks = { 0 };
static bool g_x11_has_hooks = false;
static bool g_x11_last_focused = true;
static bool g_x11_has_pos = false;
static int g_x11_last_x = 0;
static int g_x11_last_y = 0;
static int g_x11_last_dark = -2;
static struct timespec g_x11_last_poll = { 0, 0 };

bool app_window_is_focused(void *native_window, const char *backend) {
    if (!native_window || !backend) return true;
#ifdef APP_HAVE_X11
    if (strcmp(backend, "x11") == 0) {
        Display *dpy = x11_display();
        if (!dpy) return true;
        Window target = (Window)(uintptr_t)native_window;
        Window focused = None;
        int revert = 0;
        XGetInputFocus(dpy, &focused, &revert);
        if (focused == None || focused == PointerRoot) return false;
        if (focused == target) return true;
        /* Walk up parent chain to handle reparenting WMs */
        Window cur = focused;
        for (int depth = 0; depth < 8 && cur != None; ++depth) {
            Window root = None, parent = None;
            Window *children = NULL;
            unsigned int nchildren = 0;
            if (!XQueryTree(dpy, cur, &root, &parent, &children, &nchildren)) break;
            if (children) XFree(children);
            if (parent == target) return true;
            if (parent == root || parent == None) break;
            cur = parent;
        }
        return false;
    }
#endif
    return true;
}

void app_window_set_hooks(void *native_window, const char *backend, const app_window_hooks *hooks) {
    (void)native_window;
    (void)backend;
    if (!hooks) {
        memset(&g_x11_hooks, 0, sizeof g_x11_hooks);
        g_x11_has_hooks = false;
        return;
    }
    /* shortcut: X11 WM_DELETE_WINDOW is consumed inside pinned CUI's event loop, so only
     * Ctrl+Q and File->Quit invoke on_close_request on Linux; upgrade if CUI adds a close-veto hook. */
    g_x11_hooks = *hooks;
    g_x11_has_hooks = true;
    g_x11_last_focused = app_window_is_focused(native_window, backend);
    g_x11_last_dark = app_system_dark();
    g_x11_has_pos = app_window_get_pos(native_window, backend, &g_x11_last_x, &g_x11_last_y);
    clock_gettime(CLOCK_MONOTONIC, &g_x11_last_poll);
}

void app_window_poll_hooks(void *native_window, const char *backend) {
    if (!g_x11_has_hooks || !native_window || !backend) return;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    double elapsed = (double)(now.tv_sec - g_x11_last_poll.tv_sec) +
                     (double)(now.tv_nsec - g_x11_last_poll.tv_nsec) * 1e-9;
    if (elapsed < 0.25) return;
    g_x11_last_poll = now;

    bool focused = app_window_is_focused(native_window, backend);
    if (focused && !g_x11_last_focused && g_x11_hooks.on_focused) {
        g_x11_hooks.on_focused(g_x11_hooks.user);
    }
    g_x11_last_focused = focused;

    int x = 0, y = 0;
    if (app_window_get_pos(native_window, backend, &x, &y)) {
        if (g_x11_has_pos && (x != g_x11_last_x || y != g_x11_last_y) && g_x11_hooks.on_moved) {
            g_x11_hooks.on_moved(g_x11_hooks.user);
        }
        g_x11_last_x = x;
        g_x11_last_y = y;
        g_x11_has_pos = true;
    }

    int dark = app_system_dark();
    if (g_x11_last_dark != -2 && dark != g_x11_last_dark && g_x11_hooks.on_theme_changed) {
        g_x11_hooks.on_theme_changed(g_x11_hooks.user);
    }
    g_x11_last_dark = dark;
}

void app_window_set_dark(void *native_window, const char *backend, bool dark) {
    if (!native_window || !backend) return;
#ifdef APP_HAVE_X11
    if (strcmp(backend, "x11") == 0) {
        static Window last_win = 0;
        static int last_dark = -1;
        Window win = (Window)(uintptr_t)native_window;
        if (win == last_win && (int)dark == last_dark) return;
        Display *dpy = x11_display();
        if (!dpy) return;
        Atom variant = XInternAtom(dpy, "_GTK_THEME_VARIANT", False);
        Atom utf8 = XInternAtom(dpy, "UTF8_STRING", False);
        if (variant && utf8) {
            const char *val = dark ? "dark" : "light";
            XChangeProperty(dpy, win, variant, utf8, 8, PropModeReplace,
                            (const unsigned char *)val, (int)strlen(val));
            XFlush(dpy);
            last_win = win;
            last_dark = (int)dark;
        }
    }
#else
    (void)dark;
#endif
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
    if (g_x11_has_hooks && g_x11_hooks.on_closing) {
        void (*cb)(void *) = g_x11_hooks.on_closing;
        void *user = g_x11_hooks.user;
        g_x11_hooks.on_closing = NULL;
        cb(user);
    }
#ifdef APP_HAVE_X11
    if (g_x11_dpy) XFlush(g_x11_dpy);
#endif
}

static bool g_keep_awake_active = false;
static pid_t g_inhibit_pid = -1;
static int g_inhibit_fd = -1;

/* shortcut: uses systemd-inhibit/elogind-inhibit/gnome-session-inhibit via stdin pipe;
 * upgrade to D-Bus portal Inhibit when libdbus/portal bindings are added. */
void app_platform_set_keep_awake(bool active, const char *reason) {
    if (active == g_keep_awake_active) return;
    if (!active) {
        if (g_inhibit_fd >= 0) {
            close(g_inhibit_fd);
            g_inhibit_fd = -1;
        }
        if (g_inhibit_pid > 0) {
            bool reaped = false;
            for (int i = 0; i < 6; ++i) {
                int st = 0;
                pid_t w = waitpid(g_inhibit_pid, &st, WNOHANG);
                if (w == g_inhibit_pid || (w < 0 && errno != EINTR)) {
                    reaped = true;
                    break;
                }
                if (i == 2) (void)kill(g_inhibit_pid, SIGTERM);
                struct timespec ts = { 0, 10000000L };
                (void)nanosleep(&ts, NULL);
            }
            if (!reaped) {
                (void)kill(g_inhibit_pid, SIGKILL);
                int st = 0;
                while (waitpid(g_inhibit_pid, &st, 0) < 0 && errno == EINTR) {}
            }
            g_inhibit_pid = -1;
        }
        g_keep_awake_active = false;
        return;
    }

    int pipefd[2] = { -1, -1 };
    int errfd[2] = { -1, -1 };
    if (pipe(pipefd) != 0) return;
    if (pipe(errfd) != 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return;
    }
    (void)fcntl(pipefd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pipefd[1], F_SETFD, FD_CLOEXEC);
    (void)fcntl(errfd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(errfd[1], F_SETFD, FD_CLOEXEC);

    char clean_reason[144];
    snprintf(clean_reason, sizeof clean_reason, "%s",
             (reason && reason[0]) ? reason : "Agent running");
    for (char *p = clean_reason; *p; ++p) {
        if (*p == '\r' || *p == '\n') *p = ' ';
    }
    char why_arg[160];
    snprintf(why_arg, sizeof why_arg, "--why=%s", clean_reason);

    long limit = sysconf(_SC_OPEN_MAX);
    int max_fd = limit < STDERR_FILENO + 1 ? 256 : (limit > 4096 ? 4096 : (int)limit);

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        close(errfd[0]);
        close(errfd[1]);
        return;
    }
    if (pid == 0) {
        close(pipefd[1]);
        close(errfd[0]);
        if (pipefd[0] != STDIN_FILENO) {
            (void)dup2(pipefd[0], STDIN_FILENO);
            close(pipefd[0]);
        } else {
            (void)fcntl(STDIN_FILENO, F_SETFD, 0);
        }
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            (void)dup2(devnull, STDOUT_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        for (int fd = STDERR_FILENO + 1; fd < max_fd; ++fd) {
            if (fd != errfd[1]) close(fd);
        }
        char *argv_systemd[] = {
            "systemd-inhibit", "--what=idle:sleep", "--who=" APP_NAME,
            why_arg, "--mode=block", "cat", NULL
        };
        char *argv_elogind[] = {
            "elogind-inhibit", "--what=idle:sleep", "--who=" APP_NAME,
            why_arg, "--mode=block", "cat", NULL
        };
        char *argv_gnome[] = {
            "gnome-session-inhibit", "--inhibit", "idle:suspend",
            "--reason", clean_reason, "cat", NULL
        };
        execvp(argv_systemd[0], argv_systemd);
        execvp(argv_elogind[0], argv_elogind);
        execvp(argv_gnome[0], argv_gnome);
        int e = errno ? errno : ENOENT;
        (void)write(errfd[1], &e, sizeof e);
        close(errfd[1]);
        _exit(127);
    }

    close(pipefd[0]);
    close(errfd[1]);
    int child_err = 0;
    ssize_t nread = 0;
    do {
        nread = read(errfd[0], &child_err, sizeof child_err);
    } while (nread < 0 && errno == EINTR);
    close(errfd[0]);

    if (nread > 0) {
        close(pipefd[1]);
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        return;
    }

    g_inhibit_fd = pipefd[1];
    g_inhibit_pid = pid;
    g_keep_awake_active = true;
}

bool app_platform_is_keep_awake_active(void) {
    return g_keep_awake_active;
}

void app_platform_shutdown(void) {
    app_platform_set_keep_awake(false, NULL);
    memset(&g_x11_hooks, 0, sizeof g_x11_hooks);
    g_x11_has_hooks = false;
#ifdef APP_HAVE_X11
    if (g_x11_dpy) {
        XCloseDisplay(g_x11_dpy);
        g_x11_dpy = NULL;
    }
    g_x11_tried = false;
#endif
}

static void linux_set_err(char *err, size_t err_cap, const char *msg) {
    if (!err || err_cap == 0) return;
    snprintf(err, err_cap, "%s", msg ? msg : "Unknown error.");
}

static const char *linux_release_arch(void) {
#if defined(__aarch64__) || defined(__arm64__)
    return "arm64";
#elif defined(__x86_64__)
    return "x64";
#else
    return NULL;
#endif
}

static bool linux_run_process(char *const argv[], char *out, size_t out_cap,
                              app_updater_abort_fn should_abort, void *abort_user,
                              const char *cancel_msg, const char *fail_msg,
                              char *err, size_t err_cap) {
    if (out && out_cap > 0) out[0] = '\0';
    if (should_abort && should_abort(abort_user)) {
        linux_set_err(err, err_cap, cancel_msg);
        return false;
    }
    int pipefd[2] = { -1, -1 };
    if (out && out_cap > 0 && pipe(pipefd) != 0) {
        linux_set_err(err, err_cap, fail_msg);
        return false;
    }

    long limit = sysconf(_SC_OPEN_MAX);
    int max_fd = limit < STDERR_FILENO + 1 ? 256 : (limit > 4096 ? 4096 : (int)limit);
    pid_t pid = fork();
    if (pid < 0) {
        if (pipefd[0] >= 0) close(pipefd[0]);
        if (pipefd[1] >= 0) close(pipefd[1]);
        linux_set_err(err, err_cap, fail_msg);
        return false;
    }
    if (pid == 0) {
        if (pipefd[1] >= 0) {
            if (pipefd[1] != STDOUT_FILENO) {
                (void)dup2(pipefd[1], STDOUT_FILENO);
                close(pipefd[1]);
            }
            if (pipefd[0] >= 0 && pipefd[0] != STDOUT_FILENO && pipefd[0] != pipefd[1]) {
                close(pipefd[0]);
            }
        }
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            if (pipefd[1] < 0) (void)dup2(devnull, STDOUT_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        for (int fd = STDERR_FILENO + 1; fd < max_fd; ++fd) {
            close(fd);
        }
        execvp(argv[0], argv);
        _exit(127);
    }

    if (pipefd[1] >= 0) close(pipefd[1]);
    bool truncated = false;
    bool aborted = false;
    bool reaped = false;
    int status = 0;

    if (pipefd[0] >= 0) {
        size_t len = 0;
        for (;;) {
            if (should_abort && should_abort(abort_user)) {
                aborted = true;
                (void)kill(pid, SIGTERM);
                break;
            }
            struct pollfd pfd = { .fd = pipefd[0], .events = POLLIN };
            int pr = poll(&pfd, 1, 50);
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pr == 0) continue;
            if (pfd.revents & (POLLIN | POLLHUP | POLLERR)) {
                char chunk[256];
                ssize_t r = read(pipefd[0], chunk, sizeof chunk);
                if (r < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (r == 0) break;
                if (len + (size_t)r < out_cap) {
                    memcpy(out + len, chunk, (size_t)r);
                    len += (size_t)r;
                } else {
                    truncated = true;
                }
            }
        }
        close(pipefd[0]);
        out[len] = '\0';
        while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r')) {
            out[--len] = '\0';
        }
    }

    int abort_waits = 0;
    for (;;) {
        pid_t w = waitpid(pid, &status, should_abort ? WNOHANG : 0);
        if (w == pid) {
            reaped = true;
            break;
        }
        if (w < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (!aborted && should_abort && should_abort(abort_user)) {
            aborted = true;
            (void)kill(pid, SIGTERM);
        } else if (aborted && ++abort_waits >= 20) {
            (void)kill(pid, SIGKILL);
        }
        struct timespec ts = { 0, 25000000L };
        (void)nanosleep(&ts, NULL);
    }

    bool cancelled = aborted || (should_abort && should_abort(abort_user));
    bool ok = reaped && !cancelled && !truncated &&
              WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
              (!out || out_cap == 0 || out[0] != '\0');
    if (!ok) linux_set_err(err, err_cap, cancelled ? cancel_msg : fail_msg);
    return ok;
}

static bool linux_exe_paths(char *exe_path, size_t exe_cap,
                            char *parent_dir, size_t parent_cap,
                            const char **exe_name) {
    if (!exe_path || exe_cap < 2 || !parent_dir || parent_cap < 2) return false;
    ssize_t n = readlink("/proc/self/exe", exe_path, exe_cap - 1);
    if (n <= 0 || (size_t)n >= exe_cap - 1) return false;
    exe_path[n] = '\0';
    if (strstr(exe_path, " (deleted)")) return false;
    const char *slash = strrchr(exe_path, '/');
    if (!slash || !slash[1]) return false;
    size_t plen = (size_t)(slash - exe_path);
    if (plen == 0) {
        snprintf(parent_dir, parent_cap, "/");
    } else if (plen < parent_cap) {
        memcpy(parent_dir, exe_path, plen);
        parent_dir[plen] = '\0';
    } else {
        return false;
    }
    if (exe_name) *exe_name = slash + 1;
    return true;
}

static void linux_remove_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (!S_ISDIR(st.st_mode)) {
        (void)unlink(path);
        return;
    }
    DIR *dir = opendir(path);
    if (dir) {
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
            char child[PATH_MAX];
            int n = snprintf(child, sizeof child, "%s/%s", path, ent->d_name);
            if (n > 0 && (size_t)n < sizeof child) linux_remove_tree(child);
        }
        closedir(dir);
    }
    (void)rmdir(path);
}

static bool linux_copy_executable(const char *src, const char *dst) {
    int in_fd = open(src, O_RDONLY);
    if (in_fd < 0) return false;
    int out_fd = open(dst, O_WRONLY | O_CREAT | O_EXCL, 0755);
    if (out_fd < 0) {
        close(in_fd);
        return false;
    }

    bool ok = true;
    char buf[16384];
    for (;;) {
        ssize_t r = read(in_fd, buf, sizeof buf);
        if (r < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        if (r == 0) break;
        ssize_t written = 0;
        while (written < r) {
            ssize_t w = write(out_fd, buf + written, (size_t)(r - written));
            if (w < 0) {
                if (errno == EINTR) continue;
                ok = false;
                break;
            }
            written += w;
        }
        if (!ok) break;
    }
    if (ok && fchmod(out_fd, 0755) != 0) ok = false;
    if (ok && fsync(out_fd) != 0) ok = false;
    close(in_fd);
    if (close(out_fd) != 0) ok = false;
    if (!ok) (void)unlink(dst);
    return ok;
}

bool app_http_resolve_redirect(const char *url, char *final_url, size_t capacity,
                               app_updater_abort_fn should_abort, void *abort_user,
                               char *err, size_t err_cap) {
    if (!url || !final_url || capacity == 0) {
        linux_set_err(err, err_cap, "Invalid update check request.");
        return false;
    }
    char *argv[] = {
        "curl", "-fsSLI", "--proto", "=https", "--proto-redir", "=https", "--tlsv1.2",
        "--max-time", "15", "-o", "/dev/null", "-w", "%{url_effective}",
        "--", (char *)url, NULL
    };
    return linux_run_process(argv, final_url, capacity, should_abort, abort_user,
                             "Update check cancelled.",
                             "Could not reach GitHub (check network connection and curl).",
                             err, err_cap);
}

bool app_http_download_file(const char *url, const char *dest_path, size_t max_bytes,
                            app_updater_abort_fn should_abort, void *abort_user) {
    if (!url || !dest_path || !dest_path[0]) return false;
    bool orig_https = (strncasecmp(url, "https://", 8) == 0);
    if (!orig_https && strncasecmp(url, "http://", 7) != 0) return false;

    char cur_url[2048];
    if (snprintf(cur_url, sizeof cur_url, "%s", url) >= (int)sizeof cur_url) return false;
    char max_fs[32];
    snprintf(max_fs, sizeof max_fs, "%zu", max_bytes > 0 ? max_bytes : (size_t)(20 * 1024 * 1024));

    for (int hop = 0; hop < 6; ++hop) {
        if (!app_url_is_public_http(cur_url)) {
            (void)unlink(dest_path);
            return false;
        }
        if (orig_https && strncasecmp(cur_url, "https://", 8) != 0) {
            (void)unlink(dest_path);
            return false;
        }
        char meta[2200] = "";
        char *argv[] = {
            "curl", "-sS", "--proto", orig_https ? "=https" : "=http,https",
            "--max-time", "20", "--max-filesize", max_fs,
            "-H", "Accept: image/png,image/jpeg,image/webp,image/*;q=0.8,*/*;q=0.1",
            "-o", (char *)dest_path, "-w", "%{http_code} %{redirect_url}",
            "--", cur_url, NULL
        };
        if (!linux_run_process(argv, meta, sizeof meta, should_abort, abort_user,
                               NULL, NULL, NULL, 0)) {
            (void)unlink(dest_path);
            return false;
        }
        int code = atoi(meta);
        if (code == 301 || code == 302 || code == 303 || code == 307 || code == 308) {
            const char *sp = strchr(meta, ' ');
            if (!sp || !sp[1]) {
                (void)unlink(dest_path);
                return false;
            }
            if (snprintf(cur_url, sizeof cur_url, "%s", sp + 1) >= (int)sizeof cur_url) {
                (void)unlink(dest_path);
                return false;
            }
            continue;
        }
        if (code < 200 || code >= 300) {
            (void)unlink(dest_path);
            return false;
        }
        struct stat st;
        if (stat(dest_path, &st) != 0 || st.st_size <= 0 ||
            (max_bytes > 0 && (size_t)st.st_size > max_bytes)) {
            (void)unlink(dest_path);
            return false;
        }
        return true;
    }
    (void)unlink(dest_path);
    return false;
}

static bool linux_write_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        off += (size_t)w;
    }
    return true;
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
        !url || strncasecmp(url, "https://", 8) != 0) {
        linux_set_err(out->error, sizeof out->error, "Invalid HTTPS request.");
        return false;
    }
    if (!app_url_is_public_http(url)) {
        linux_set_err(out->error, sizeof out->error, "Refused request to a private or local network address.");
        return false;
    }
    if ((bearer_token && bearer_token[0] && !app_http_token_safe(bearer_token)) ||
        !app_http_header_value_safe(accept_header) ||
        !app_http_header_value_safe(content_type) ||
        req_body_len > 4 * 1024 * 1024) {
        linux_set_err(out->error, sizeof out->error, "Invalid HTTP request parameters.");
        return false;
    }
    if (should_abort && should_abort(abort_user)) {
        linux_set_err(out->error, sizeof out->error, "Request cancelled.");
        return false;
    }
    if (max_response_bytes == 0) max_response_bytes = 4 * 1024 * 1024;

    const char *tmp = getenv("TMPDIR");
    if (!tmp || !tmp[0]) tmp = "/tmp";
    char cfg_path[PATH_MAX] = "";
    char body_path[PATH_MAX] = "";
    char req_path[PATH_MAX] = "";
    bool has_cfg = false, has_body = false, has_req = false;

    int bfd = -1;
    if (snprintf(body_path, sizeof body_path, "%s/mcode-http-body-XXXXXX", tmp) >= (int)sizeof body_path ||
        (bfd = mkstemp(body_path)) < 0) {
        linux_set_err(out->error, sizeof out->error, "Could not create temporary file.");
        return false;
    }
    close(bfd);
    has_body = true;

    if (bearer_token && bearer_token[0]) {
        int cfd = -1;
        if (snprintf(cfg_path, sizeof cfg_path, "%s/mcode-http-cfg-XXXXXX", tmp) >= (int)sizeof cfg_path ||
            (cfd = mkstemp(cfg_path)) < 0) {
            (void)unlink(body_path);
            linux_set_err(out->error, sizeof out->error, "Could not create temporary config file.");
            return false;
        }
        has_cfg = true;
        char cfg_line[1024];
        int n = snprintf(cfg_line, sizeof cfg_line, "header = \"Authorization: Bearer %s\"\n", bearer_token);
        bool wrote = (n > 0 && (size_t)n < sizeof cfg_line && linux_write_all(cfd, cfg_line, (size_t)n));
        memset(cfg_line, 0, sizeof cfg_line);
        close(cfd);
        if (!wrote) {
            (void)unlink(cfg_path);
            (void)unlink(body_path);
            linux_set_err(out->error, sizeof out->error, "Could not write HTTP auth config.");
            return false;
        }
    }

    if (req_body && req_body_len > 0) {
        int rfd = -1;
        if (snprintf(req_path, sizeof req_path, "%s/mcode-http-req-XXXXXX", tmp) >= (int)sizeof req_path ||
            (rfd = mkstemp(req_path)) < 0) {
            if (has_cfg) (void)unlink(cfg_path);
            (void)unlink(body_path);
            linux_set_err(out->error, sizeof out->error, "Could not create temporary request file.");
            return false;
        }
        has_req = true;
        bool wrote = linux_write_all(rfd, req_body, req_body_len);
        close(rfd);
        if (!wrote) {
            (void)unlink(req_path);
            if (has_cfg) (void)unlink(cfg_path);
            (void)unlink(body_path);
            linux_set_err(out->error, sizeof out->error, "Could not write HTTP request body.");
            return false;
        }
    }

    char ua[128], max_fs[32], h_accept[256], h_ctype[256], data_arg[PATH_MAX + 2];
    snprintf(ua, sizeof ua, "%s/%s", APP_NAME, APP_VERSION);
    snprintf(max_fs, sizeof max_fs, "%zu", max_response_bytes);

    char *argv[40];
    int argc = 0;
    argv[argc++] = "curl";
    argv[argc++] = "-sS";
    argv[argc++] = "-L";
    argv[argc++] = "--max-redirs";
    argv[argc++] = "5";
    argv[argc++] = "--proto";
    argv[argc++] = "=https";
    argv[argc++] = "--proto-redir";
    argv[argc++] = "=https";
    argv[argc++] = "--tlsv1.2";
    argv[argc++] = "--connect-timeout";
    argv[argc++] = "10";
    argv[argc++] = "--max-time";
    argv[argc++] = "25";
    argv[argc++] = "--max-filesize";
    argv[argc++] = max_fs;
    argv[argc++] = "-X";
    argv[argc++] = (char *)method;
    argv[argc++] = "-A";
    argv[argc++] = ua;
    if (has_cfg) {
        argv[argc++] = "-K";
        argv[argc++] = cfg_path;
    }
    if (accept_header && accept_header[0]) {
        snprintf(h_accept, sizeof h_accept, "Accept: %s", accept_header);
        argv[argc++] = "-H";
        argv[argc++] = h_accept;
    }
    if (content_type && content_type[0]) {
        snprintf(h_ctype, sizeof h_ctype, "Content-Type: %s", content_type);
        argv[argc++] = "-H";
        argv[argc++] = h_ctype;
    }
    if (strncasecmp(url, "https://api.github.com/", 23) == 0) {
        argv[argc++] = "-H";
        argv[argc++] = "X-GitHub-Api-Version: 2022-11-28";
    }
    if (has_req) {
        snprintf(data_arg, sizeof data_arg, "@%s", req_path);
        argv[argc++] = "--data-binary";
        argv[argc++] = data_arg;
    }
    argv[argc++] = "-o";
    argv[argc++] = body_path;
    argv[argc++] = "-w";
    argv[argc++] = "%{http_code}";
    argv[argc++] = "--";
    argv[argc++] = (char *)url;
    argv[argc] = NULL;

    char code_buf[32] = "";
    bool ran = linux_run_process(argv, code_buf, sizeof code_buf, should_abort, abort_user,
                                 "Request cancelled.",
                                 "Could not connect to server (check network connection and curl).",
                                 out->error, sizeof out->error);
    if (has_cfg) (void)unlink(cfg_path);
    if (has_req) (void)unlink(req_path);

    bool ok = false;
    if (ran) {
        int code = atoi(code_buf);
        if (code >= 100 && code <= 599) {
            struct stat st;
            if (stat(body_path, &st) == 0 && st.st_size >= 0 &&
                (size_t)st.st_size <= max_response_bytes) {
                size_t blen = (size_t)st.st_size;
                char *buf = (char *)malloc(blen + 1);
                FILE *f = buf ? fopen(body_path, "rb") : NULL;
                size_t got = (f && blen > 0) ? fread(buf, 1, blen, f) : 0;
                if (f) fclose(f);
                if (buf && got == blen) {
                    buf[blen] = '\0';
                    out->status_code = code;
                    out->body = buf;
                    out->body_len = blen;
                    out->error[0] = '\0';
                    ok = true;
                } else {
                    free(buf);
                    linux_set_err(out->error, sizeof out->error, "Could not read HTTP response.");
                }
            } else {
                linux_set_err(out->error, sizeof out->error, "Response exceeded maximum allowed size.");
            }
        } else {
            linux_set_err(out->error, sizeof out->error, "No HTTP response received.");
        }
    }
    if (has_body) (void)unlink(body_path);
    return ok;
}

typedef struct {
    bool initialized;
    bool available;
    void *(*get_file_info)(const char *filename, int *width, int *height);
    void *(*new_from_file_at_scale)(const char *filename, int width, int height,
                                    int preserve_aspect_ratio, void **error);
    void *(*new_from_file)(const char *filename, void **error);
    int (*get_width)(const void *pixbuf);
    int (*get_height)(const void *pixbuf);
    int (*get_rowstride)(const void *pixbuf);
    int (*get_n_channels)(const void *pixbuf);
    int (*get_has_alpha)(const void *pixbuf);
    unsigned char *(*get_pixels)(const void *pixbuf);
    void (*object_unref)(void *object);
    void (*error_free)(void *err);
} linux_gdkpixbuf_api;

static linux_gdkpixbuf_api g_pixbuf = { 0 };

static bool linux_load_gdkpixbuf(void) {
    if (g_pixbuf.initialized) return g_pixbuf.available;
    g_pixbuf.initialized = true;
    void *lib = dlopen("libgdk_pixbuf-2.0.so.0", RTLD_LAZY);
    if (!lib) lib = dlopen("libgdk_pixbuf-2.0.so", RTLD_LAZY);
    if (!lib) return false;
    *(void **)&g_pixbuf.get_file_info = dlsym(lib, "gdk_pixbuf_get_file_info");
    *(void **)&g_pixbuf.new_from_file_at_scale = dlsym(lib, "gdk_pixbuf_new_from_file_at_scale");
    *(void **)&g_pixbuf.new_from_file = dlsym(lib, "gdk_pixbuf_new_from_file");
    *(void **)&g_pixbuf.get_width = dlsym(lib, "gdk_pixbuf_get_width");
    *(void **)&g_pixbuf.get_height = dlsym(lib, "gdk_pixbuf_get_height");
    *(void **)&g_pixbuf.get_rowstride = dlsym(lib, "gdk_pixbuf_get_rowstride");
    *(void **)&g_pixbuf.get_n_channels = dlsym(lib, "gdk_pixbuf_get_n_channels");
    *(void **)&g_pixbuf.get_has_alpha = dlsym(lib, "gdk_pixbuf_get_has_alpha");
    *(void **)&g_pixbuf.get_pixels = dlsym(lib, "gdk_pixbuf_get_pixels");
    *(void **)&g_pixbuf.object_unref = dlsym(lib, "g_object_unref");
    *(void **)&g_pixbuf.error_free = dlsym(lib, "g_error_free");
    g_pixbuf.available = (g_pixbuf.new_from_file && g_pixbuf.get_width &&
                          g_pixbuf.get_height && g_pixbuf.get_rowstride &&
                          g_pixbuf.get_n_channels && g_pixbuf.get_pixels &&
                          g_pixbuf.object_unref);
    return g_pixbuf.available;
}

bool app_image_decode_file_rgba(const char *path, int max_dim,
                                unsigned char **out_rgba, int *out_w, int *out_h) {
    if (out_rgba) *out_rgba = NULL;
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (!path || !path[0] || !out_rgba || !out_w || !out_h) return false;

    if (linux_load_gdkpixbuf()) {
        void *err = NULL;
        int limit = max_dim > 0 ? max_dim : 4096;
        bool need_downscale = false;
        if (g_pixbuf.get_file_info) {
            int orig_w = 0, orig_h = 0;
            if (g_pixbuf.get_file_info(path, &orig_w, &orig_h) &&
                (orig_w > limit || orig_h > limit)) {
                need_downscale = true;
            }
        }
        void *pb = (need_downscale && g_pixbuf.new_from_file_at_scale)
            ? g_pixbuf.new_from_file_at_scale(path, limit, limit, 1, &err)
            : g_pixbuf.new_from_file(path, &err);
        if (err && g_pixbuf.error_free) g_pixbuf.error_free(err);
        if (pb) {
            int w = g_pixbuf.get_width(pb);
            int h = g_pixbuf.get_height(pb);
            int stride = g_pixbuf.get_rowstride(pb);
            int ch = g_pixbuf.get_n_channels(pb);
            unsigned char *src = g_pixbuf.get_pixels(pb);
            if (w > 0 && h > 0 && w <= 8192 && h <= 8192 &&
                (uint64_t)w * (uint64_t)h <= 33554432u && src && (ch == 3 || ch == 4)) {
                unsigned char *rgba = malloc((size_t)w * (size_t)h * 4u);
                if (rgba) {
                    for (int y = 0; y < h; ++y) {
                        const unsigned char *row = src + (size_t)y * (size_t)stride;
                        unsigned char *dst = rgba + (size_t)y * (size_t)w * 4u;
                        if (ch == 4) {
                            memcpy(dst, row, (size_t)w * 4u);
                        } else {
                            for (int x = 0; x < w; ++x) {
                                dst[x * 4 + 0] = row[x * 3 + 0];
                                dst[x * 4 + 1] = row[x * 3 + 1];
                                dst[x * 4 + 2] = row[x * 3 + 2];
                                dst[x * 4 + 3] = 255;
                            }
                        }
                    }
                    g_pixbuf.object_unref(pb);
                    *out_rgba = rgba;
                    *out_w = w;
                    *out_h = h;
                    return true;
                }
            }
            g_pixbuf.object_unref(pb);
        }
    }
    return false;
}

bool app_updater_can_self_update(void) {
    char exe_path[PATH_MAX], parent_dir[PATH_MAX];
    return linux_release_arch() &&
           linux_exe_paths(exe_path, sizeof exe_path, parent_dir, sizeof parent_dir, NULL) &&
           access(parent_dir, W_OK) == 0;
}

static bool linux_verify_sha256_sums(const char *sums_path, const char *asset_name,
                                     const char *archive_path,
                                     app_updater_abort_fn should_abort, void *abort_user) {
    FILE *f = fopen(sums_path, "rb");
    if (!f) return false;
    char expected[65] = "";
    char line[1024];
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
            for (int i = 0; i < 64; ++i) expected[i] = (char)tolower((unsigned char)p[i]);
            expected[64] = '\0';
            break;
        }
    }
    fclose(f);
    if (!expected[0]) return false;

    char out[256] = "";
    char *argv[] = { "sha256sum", (char *)archive_path, NULL };
    if (!linux_run_process(argv, out, sizeof out, should_abort, abort_user, NULL, NULL, NULL, 0)) {
        return false;
    }
    if (strlen(out) < 64) return false;
    for (int i = 0; i < 64; ++i) {
        if (tolower((unsigned char)out[i]) != expected[i]) return false;
    }
    return true;
}

bool app_updater_install_release(const char *repo, const char *tag,
                                 char *relaunch_path, size_t relaunch_cap,
                                 app_updater_abort_fn should_abort, void *abort_user,
                                 char *err, size_t err_cap) {
    if (!repo || !tag || !app_updater_can_self_update()) {
        linux_set_err(err, err_cap, "In-place update is unavailable for this installation.");
        return false;
    }
    const char *slash = strchr(repo, '/');
    const char *arch = linux_release_arch();
    if (!slash || !slash[1] || !arch) {
        linux_set_err(err, err_cap, "Invalid repository or architecture.");
        return false;
    }

    char exe_path[PATH_MAX], parent_dir[PATH_MAX];
    const char *exe_name = NULL;
    if (!linux_exe_paths(exe_path, sizeof exe_path, parent_dir, sizeof parent_dir, &exe_name)) {
        linux_set_err(err, err_cap, "Could not locate current executable.");
        return false;
    }

    char asset_name[256], url[1024], sums_url[1024];
    snprintf(asset_name, sizeof asset_name, "%s-%s-linux-%s.tar.gz", slash + 1, tag, arch);
    int un = snprintf(url, sizeof url,
                      "https://github.com/%s/releases/download/%s/%s",
                      repo, tag, asset_name);
    snprintf(sums_url, sizeof sums_url,
             "https://github.com/%s/releases/download/%s/SHA256SUMS.txt", repo, tag);
    if (un < 0 || (size_t)un >= sizeof url) {
        linux_set_err(err, err_cap, "Release download URL is too long.");
        return false;
    }

    const char *tmp_base = getenv("TMPDIR");
    if (!tmp_base || !tmp_base[0]) tmp_base = "/tmp";
    char tmp_dir[PATH_MAX];
    int tn = snprintf(tmp_dir, sizeof tmp_dir, "%s/app-update.XXXXXX", tmp_base);
    if (tn < 0 || (size_t)tn >= sizeof tmp_dir || !mkdtemp(tmp_dir)) {
        linux_set_err(err, err_cap, "Could not create a temporary directory.");
        return false;
    }

    char archive_path[PATH_MAX], sums_path[PATH_MAX], extract_dir[PATH_MAX], staged_path[PATH_MAX] = "";
    bool ok = false;

    do {
        if (snprintf(archive_path, sizeof archive_path, "%s/update.tar.gz", tmp_dir) >= (int)sizeof archive_path ||
            snprintf(sums_path, sizeof sums_path, "%s/SHA256SUMS.txt", tmp_dir) >= (int)sizeof sums_path ||
            snprintf(extract_dir, sizeof extract_dir, "%s/extract", tmp_dir) >= (int)sizeof extract_dir) {
            linux_set_err(err, err_cap, "Temporary path is too long.");
            break;
        }

        char *curl_argv[] = {
            "curl", "-fsSL", "--proto", "=https", "--proto-redir", "=https", "--tlsv1.2",
            "--max-time", "180", "-o", archive_path, "--", url, NULL
        };
        if (!linux_run_process(curl_argv, NULL, 0, should_abort, abort_user,
                               "Update cancelled.",
                               "Could not download the Linux release archive.",
                               err, err_cap))
            break;

        char *sums_argv[] = {
            "curl", "-fsSL", "--proto", "=https", "--proto-redir", "=https", "--tlsv1.2",
            "--max-time", "20", "-o", sums_path, "--", sums_url, NULL
        };
        if (!linux_run_process(sums_argv, NULL, 0, should_abort, abort_user,
                               "Update cancelled.",
                               "Could not download release SHA256SUMS.txt for verification.",
                               err, err_cap)) {
            break;
        }
        if (!linux_verify_sha256_sums(sums_path, asset_name, archive_path,
                                      should_abort, abort_user)) {
            linux_set_err(err, err_cap, "Downloaded update failed SHA-256 checksum verification.");
            break;
        }
        if (mkdir(extract_dir, 0700) != 0) {
            linux_set_err(err, err_cap, "Could not create extraction directory.");
            break;
        }

        char *tar_argv[] = { "tar", "-xzf", archive_path, "-C", extract_dir, NULL };
        if (!linux_run_process(tar_argv, NULL, 0, should_abort, abort_user,
                               "Update cancelled.",
                               "Could not extract update archive.",
                               err, err_cap))
            break;

        char src_bin[PATH_MAX] = "";
        DIR *dir = opendir(extract_dir);
        if (dir) {
            struct dirent *ent;
            while ((ent = readdir(dir)) != NULL) {
                if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
                char candidate[PATH_MAX];
                int cn = snprintf(candidate, sizeof candidate, "%s/%s", extract_dir, ent->d_name);
                if (cn <= 0 || (size_t)cn >= sizeof candidate) continue;
                struct stat st;
                if (stat(candidate, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111)) {
                    if (strcmp(ent->d_name, exe_name) == 0) {
                        snprintf(src_bin, sizeof src_bin, "%s", candidate);
                        break;
                    }
                    if (!src_bin[0]) snprintf(src_bin, sizeof src_bin, "%s", candidate);
                }
            }
            closedir(dir);
        }
        if (!src_bin[0]) {
            linux_set_err(err, err_cap, "Downloaded archive does not contain an executable.");
            break;
        }

        if (snprintf(staged_path, sizeof staged_path, "%s/.%s.updating.%ld",
                     parent_dir, exe_name, (long)getpid()) >= (int)sizeof staged_path) {
            staged_path[0] = '\0';
            linux_set_err(err, err_cap, "Destination path is too long.");
            break;
        }
        (void)unlink(staged_path);
        if (!linux_copy_executable(src_bin, staged_path)) {
            staged_path[0] = '\0';
            linux_set_err(err, err_cap, "Could not stage updated executable.");
            break;
        }
        if (should_abort && should_abort(abort_user)) {
            linux_set_err(err, err_cap, "Update cancelled.");
            break;
        }
        if (rename(staged_path, exe_path) != 0) {
            linux_set_err(err, err_cap, "Could not replace the installed executable.");
            break;
        }
        staged_path[0] = '\0';
        if (relaunch_path && relaunch_cap > 0) {
            snprintf(relaunch_path, relaunch_cap, "%s", exe_path);
        }
        ok = true;
    } while (0);

    if (staged_path[0]) (void)unlink(staged_path);
    linux_remove_tree(tmp_dir);
    return ok;
}

bool app_updater_resolve_relaunch_exe(const char *relaunch_path, char *exe_path, size_t cap) {
    if (!relaunch_path || !relaunch_path[0] || !exe_path || cap == 0) return false;
    int n = snprintf(exe_path, cap, "%s", relaunch_path);
    if (n <= 0 || (size_t)n >= cap) {
        exe_path[0] = '\0';
        return false;
    }
    struct stat st;
    if (stat(exe_path, &st) != 0 || !S_ISREG(st.st_mode) || access(exe_path, X_OK) != 0) {
        exe_path[0] = '\0';
        return false;
    }
    return true;
}

const char *app_reveal_in_file_manager_label(void) {
    return "Show in File Manager";
}

const char *app_open_folder_label(void) {
    return "Open Folder in File Manager";
}

static bool linux_file_has_png_sig(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    unsigned char sig[8];
    size_t n = fread(sig, 1, sizeof sig, f);
    fclose(f);
    static const unsigned char k_png[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
    return n == 8 && memcmp(sig, k_png, 8) == 0;
}

static int64_t linux_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static bool linux_deadline_expired(void *user) {
    int64_t deadline = *(const int64_t *)user;
    return linux_now_ms() >= deadline;
}

/* Avoid deadlocking X11 when Mcode's own blocked UI window owns CLIPBOARD. */
static bool linux_x11_clipboard_is_self_or_empty(void) {
#ifdef APP_HAVE_X11
    Display *dpy = x11_display();
    if (!dpy) return false;
    Atom clip = XInternAtom(dpy, "CLIPBOARD", False);
    Window owner = clip ? XGetSelectionOwner(dpy, clip) : None;
    if (owner == None) return true;
    void *self_win = cui_app_native_window(NULL);
    if (self_win && owner == (Window)(uintptr_t)self_win) return true;
#endif
    return false;
}

static bool linux_capture_to_file(char *const argv[], const char *dest_path, int timeout_ms) {
    int out_fd = open(dest_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (out_fd < 0) return false;
    pid_t pid = fork();
    if (pid < 0) {
        close(out_fd);
        unlink(dest_path);
        return false;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        dup2(out_fd, STDOUT_FILENO);
        if (out_fd > STDERR_FILENO) close(out_fd);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(out_fd);
    int status = 0;
    int64_t deadline = linux_now_ms() + (timeout_ms > 0 ? timeout_ms : 500);
    bool reaped = false, killed = false;
    for (;;) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) { reaped = true; break; }
        if (w < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (!killed && linux_now_ms() >= deadline) {
            killed = true;
            (void)kill(pid, SIGKILL);
        }
        struct timespec ts = { 0, 10000000L };
        (void)nanosleep(&ts, NULL);
    }
    bool ok = reaped && !killed && WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
              linux_file_has_png_sig(dest_path);
    if (!ok) unlink(dest_path);
    return ok;
}

static int linux_hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static int linux_parse_uri_list(const char *data, char (*out_paths)[4096], int max_paths) {
    int count = 0;
    for (const char *p = data, *eol; p && *p && count < max_paths; p = eol ? eol + 1 : p + strlen(p)) {
        eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ' || p[len - 1] == '\t')) --len;
        if (len > 7 && strncmp(p, "file://", 7) == 0) {
            const char *s = p + 7;
            size_t rem = len - 7;
            if (rem >= 9 && strncmp(s, "localhost/", 10) == 0) { s += 9; rem -= 9; }
            char decoded[4096];
            size_t w = 0;
            for (size_t i = 0; i < rem && w + 1 < sizeof decoded; ++i) {
                if (s[i] == '%' && i + 2 < rem) {
                    int hi = linux_hex_nibble(s[i + 1]), lo = linux_hex_nibble(s[i + 2]);
                    if (hi >= 0 && lo >= 0) { decoded[w++] = (char)((hi << 4) | lo); i += 2; continue; }
                }
                decoded[w++] = s[i];
            }
            decoded[w] = '\0';
            if (decoded[0] == '/' && access(decoded, R_OK) == 0) {
                memcpy(out_paths[count++], decoded, w + 1);
            }
        }
        if (!eol) break;
    }
    return count;
}

int app_clipboard_get_file_paths(char (*out_paths)[4096], int max_paths) {
    if (!out_paths || max_paths <= 0) return 0;
    char buf[16384];
    const char *wayland = getenv("WAYLAND_DISPLAY");
    if (wayland && wayland[0]) {
        int64_t dl = linux_now_ms() + 500;
        char *argv[] = { "wl-paste", "--no-newline", "--type", "text/uri-list", NULL };
        if (linux_run_process(argv, buf, sizeof buf, linux_deadline_expired, &dl, NULL, NULL, NULL, 0)) {
            int n = linux_parse_uri_list(buf, out_paths, max_paths);
            if (n > 0) return n;
        }
    }
    if (linux_x11_clipboard_is_self_or_empty()) return 0;
    int64_t dl = linux_now_ms() + 500;
    char *xclip_argv[] = { "xclip", "-selection", "clipboard", "-t", "text/uri-list", "-o", NULL };
    return linux_run_process(xclip_argv, buf, sizeof buf, linux_deadline_expired, &dl, NULL, NULL, NULL, 0)
        ? linux_parse_uri_list(buf, out_paths, max_paths) : 0;
}

bool app_clipboard_save_image(const char *dest_png_path) {
    if (!dest_png_path || !dest_png_path[0]) return false;
    const char *wayland = getenv("WAYLAND_DISPLAY");
    if (wayland && wayland[0]) {
        char *argv[] = { "wl-paste", "--no-newline", "--type", "image/png", NULL };
        if (linux_capture_to_file(argv, dest_png_path, 500)) return true;
    }
    if (linux_x11_clipboard_is_self_or_empty()) return false;
    char *xclip_argv[] = { "xclip", "-selection", "clipboard", "-t", "image/png", "-o", NULL };
    if (linux_capture_to_file(xclip_argv, dest_png_path, 500)) return true;
    return false;
}

static void linux_spawn_detached(char *const argv[]) {
    pid_t pid = fork();
    if (pid < 0) return;
    if (pid == 0) {
        (void)setsid();
        pid_t grand = fork();
        if (grand != 0) _exit(0);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
}

void app_notify_os(const char *title, const char *body, bool play_sound) {
    if ((title && title[0]) || (body && body[0])) {
        char *argv[] = {
            "notify-send", "-a", APP_NAME, "--",
            (char *)((title && title[0]) ? title : APP_NAME),
            (char *)((body && body[0]) ? body : ""),
            NULL,
        };
        linux_spawn_detached(argv);
    }
    if (play_sound) {
        char *snd[] = { "canberra-gtk-play", "-i", "complete", NULL };
        linux_spawn_detached(snd);
    }
}

static bool linux_file_uri_encode(const char *path, char *out, size_t cap) {
    static const char hex[] = "0123456789ABCDEF";
    if (!path || !path[0] || !out || cap < 10) return false;
    size_t o = (size_t)snprintf(out, cap, "file://");
    if (o >= cap) return false;
    for (const unsigned char *p = (const unsigned char *)path; *p; ++p) {
        unsigned char c = *p;
        bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '/' || c == '-' ||
                    c == '_' || c == '.' || c == '~';
        if (safe) {
            if (o + 1 >= cap) return false;
            out[o++] = (char)c;
        } else {
            if (o + 3 >= cap) return false;
            out[o++] = '%';
            out[o++] = hex[c >> 4];
            out[o++] = hex[c & 0x0F];
        }
    }
    out[o] = '\0';
    return true;
}

bool app_reveal_in_file_manager(const char *path) {
    if (!path || !path[0]) return false;
    struct stat st;
    if (lstat(path, &st) != 0) return false;

    char resolved[PATH_MAX];
    const char *abs_path = realpath(path, resolved) ? resolved : path;

    char uri[PATH_MAX * 3 + 16];
    char arg_uri[PATH_MAX * 3 + 32];
    if (linux_file_uri_encode(abs_path, uri, sizeof uri) &&
        snprintf(arg_uri, sizeof arg_uri, "array:string:%s", uri) < (int)sizeof arg_uri) {
        char *argv[] = {
            "dbus-send", "--session", "--print-reply", "--reply-timeout=800",
            "--dest=org.freedesktop.FileManager1",
            "/org/freedesktop/FileManager1",
            "org.freedesktop.FileManager1.ShowItems",
            arg_uri, "string:", NULL
        };
        if (linux_run_process(argv, NULL, 0, NULL, NULL, NULL, NULL, NULL, 0)) {
            return true;
        }
    }

    if (S_ISDIR(st.st_mode)) {
        return cui_app_open_url(abs_path);
    }
    const char *slash = strrchr(abs_path, '/');
    if (slash && slash > abs_path) {
        char parent[PATH_MAX];
        size_t plen = (size_t)(slash - abs_path);
        if (plen < sizeof parent) {
            memcpy(parent, abs_path, plen);
            parent[plen] = '\0';
            return cui_app_open_url(parent);
        }
    }
    return cui_app_open_url("/");
}

static bool linux_have_exe(const char *name) {
    const char *path = getenv("PATH");
    if (!name || !name[0] || !path || !path[0]) return false;
    const char *p = path;
    while (*p) {
        const char *sep = strchr(p, ':');
        size_t len = sep ? (size_t)(sep - p) : strlen(p);
        if (len > 0 && len + strlen(name) + 2 < PATH_MAX) {
            char probe[PATH_MAX];
            memcpy(probe, p, len);
            probe[len] = '/';
            snprintf(probe + len + 1, sizeof probe - len - 1, "%s", name);
            if (access(probe, X_OK) == 0) return true;
        }
        p = sep ? sep + 1 : p + len;
    }
    return false;
}

bool app_file_dialog(bool save, const char *title, const char *default_dir,
                     const char *default_name, const char *filter_name,
                     const char *filter, char *out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = '\0';

    char initial[PATH_MAX] = "";
    bool has_dir = false;
    if (default_dir && default_dir[0]) {
        struct stat st;
        if (stat(default_dir, &st) == 0 && S_ISDIR(st.st_mode)) {
            has_dir = true;
            size_t dlen = strlen(default_dir);
            while (dlen > 1 && default_dir[dlen - 1] == '/') dlen--;
            if (save && default_name && default_name[0]) {
                snprintf(initial, sizeof initial, "%.*s/%s", (int)dlen, default_dir, default_name);
            } else {
                snprintf(initial, sizeof initial, "%.*s/", (int)dlen, default_dir);
            }
        }
    }
    if (!has_dir && save && default_name && default_name[0]) {
        snprintf(initial, sizeof initial, "%s", default_name);
    }

    const char *eff_title = (title && title[0]) ? title : (save ? "Save" : "Open");

    if (linux_have_exe("zenity")) {
        char arg_title[320];
        char arg_file[PATH_MAX + 16] = "";
        char arg_filter[448] = "";
        snprintf(arg_title, sizeof arg_title, "--title=%s", eff_title);
        if (initial[0]) snprintf(arg_file, sizeof arg_file, "--filename=%s", initial);

        char *argv[12];
        int argc = 0;
        argv[argc++] = "zenity";
        argv[argc++] = "--file-selection";
        argv[argc++] = arg_title;
        if (save) {
            argv[argc++] = "--save";
            argv[argc++] = "--confirm-overwrite";
        }
        if (arg_file[0]) argv[argc++] = arg_file;
        if (filter && filter[0]) {
            char spec[384] = "";
            size_t pos = (size_t)snprintf(spec, sizeof spec, "%s |",
                                          (filter_name && filter_name[0]) ? filter_name : "Files");
            bool fit = pos < sizeof spec;
            for (const char *p = filter; fit && *p;) {
                const char *e = strchr(p, ';');
                size_t l = e ? (size_t)(e - p) : strlen(p);
                if (l > 0) {
                    int w = snprintf(spec + pos, sizeof spec - pos, " *.%.*s", (int)l, p);
                    if (w < 0 || (size_t)w >= sizeof spec - pos) { fit = false; break; }
                    pos += (size_t)w;
                }
                p = e ? e + 1 : p + l;
            }
            if (fit) {
                snprintf(arg_filter, sizeof arg_filter, "--file-filter=%s", spec);
                argv[argc++] = arg_filter;
                argv[argc++] = "--file-filter=All files | *";
            }
        }
        argv[argc] = NULL;
        if (!linux_run_process(argv, out, cap, NULL, NULL, NULL, NULL, NULL, 0)) {
            out[0] = '\0';
            return false;
        }
        return out[0] != '\0';
    }

    if (linux_have_exe("kdialog")) {
        char kfilter[448] = "";
        if (filter && filter[0]) {
            char spec[320] = "";
            size_t pos = 0;
            bool fit = true;
            for (const char *p = filter; *p;) {
                const char *e = strchr(p, ';');
                size_t l = e ? (size_t)(e - p) : strlen(p);
                if (l > 0) {
                    int w = snprintf(spec + pos, sizeof spec - pos, "%s*.%.*s",
                                     pos ? " " : "", (int)l, p);
                    if (w < 0 || (size_t)w >= sizeof spec - pos) { fit = false; break; }
                    pos += (size_t)w;
                }
                p = e ? e + 1 : p + l;
            }
            if (fit && pos > 0) {
                snprintf(kfilter, sizeof kfilter, "%s|%s\n*|All files",
                         spec, (filter_name && filter_name[0]) ? filter_name : "Files");
            }
        }
        char *argv[10];
        int argc = 0;
        argv[argc++] = "kdialog";
        argv[argc++] = save ? "--getsavefilename" : "--getopenfilename";
        argv[argc++] = "--title";
        argv[argc++] = (char *)eff_title;
        argv[argc++] = "--";
        argv[argc++] = initial[0] ? initial : ".";
        if (kfilter[0]) argv[argc++] = kfilter;
        argv[argc] = NULL;
        if (!linux_run_process(argv, out, cap, NULL, NULL, NULL, NULL, NULL, 0)) {
            out[0] = '\0';
            return false;
        }
        return out[0] != '\0';
    }

    return false;
}

bool app_window_wake_event_loop(void *native_window, const char *backend) {
    (void)native_window;
    (void)backend;
    return false;
}

#ifdef __linux__
enum {
    LINUX_FS_WATCH_MAX_DIRS = 2048,
};

typedef struct {
    int wd;
    char rel[512];
} linux_wd_entry;

struct app_fs_watch {
    int ifd;
    int stop_pipe[2];
    pthread_t thread;
    app_fs_watch_cb on_change;
    void *user;
    char root[PATH_MAX];
    linux_wd_entry *entries;
    int count;
    int cap;
    atomic_bool stopped;
};

static const uint32_t k_inotify_mask =
    IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_FROM | IN_MOVED_TO |
    IN_CREATE | IN_DELETE | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF;

static bool linux_watch_dir_wanted(const char *rel) {
    if (!rel || !rel[0]) return true;
    if (strcmp(rel, ".git") == 0 || strcmp(rel, ".git/refs") == 0 ||
        strncmp(rel, ".git/refs/", 10) == 0 || strcmp(rel, ".git/worktrees") == 0 ||
        strncmp(rel, ".git/worktrees/", 15) == 0) {
        return true;
    }
    if (strncmp(rel, ".git/", 5) == 0) return false;
    return app_fs_watch_path_is_relevant(rel);
}

static void linux_watch_add_dir(app_fs_watch *w, const char *rel, int depth) {
    if (!w || depth > 10 || w->count >= LINUX_FS_WATCH_MAX_DIRS) return;
    if (!linux_watch_dir_wanted(rel)) return;

    char full[PATH_MAX + 520];
    if (rel && rel[0]) snprintf(full, sizeof full, "%s/%s", w->root, rel);
    else snprintf(full, sizeof full, "%s", w->root);

    int wd = inotify_add_watch(w->ifd, full, k_inotify_mask);
    if (wd < 0) return;

    bool found = false;
    for (int i = 0; i < w->count; ++i) {
        if (w->entries[i].wd == wd) {
            snprintf(w->entries[i].rel, sizeof w->entries[i].rel, "%s", rel ? rel : "");
            found = true;
            break;
        }
    }
    if (!found) {
        if (w->count >= w->cap) {
            int ncap = w->cap ? w->cap * 2 : 64;
            if (ncap > LINUX_FS_WATCH_MAX_DIRS) ncap = LINUX_FS_WATCH_MAX_DIRS;
            linux_wd_entry *grown = realloc(w->entries, (size_t)ncap * sizeof *grown);
            if (!grown) return;
            w->entries = grown;
            w->cap = ncap;
        }
        w->entries[w->count].wd = wd;
        snprintf(w->entries[w->count].rel, sizeof w->entries[w->count].rel, "%s", rel ? rel : "");
        w->count++;
    }

    DIR *d = opendir(full);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && w->count < LINUX_FS_WATCH_MAX_DIRS) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char child_rel[512];
        int rn = (rel && rel[0])
            ? snprintf(child_rel, sizeof child_rel, "%s/%s", rel, de->d_name)
            : snprintf(child_rel, sizeof child_rel, "%s", de->d_name);
        if (rn <= 0 || (size_t)rn >= sizeof child_rel) continue;
        if (!linux_watch_dir_wanted(child_rel)) continue;
        char child_full[PATH_MAX + 520];
        snprintf(child_full, sizeof child_full, "%s/%s", w->root, child_rel);
        struct stat st;
        if (lstat(child_full, &st) == 0 && S_ISDIR(st.st_mode)) {
            linux_watch_add_dir(w, child_rel, depth + 1);
        }
    }
    closedir(d);
}

static const char *linux_watch_rel_for_wd(const app_fs_watch *w, int wd) {
    for (int i = 0; i < w->count; ++i) {
        if (w->entries[i].wd == wd) return w->entries[i].rel;
    }
    return NULL;
}

static void *linux_fs_watch_thread(void *arg) {
    app_fs_watch *w = (app_fs_watch *)arg;
    char buf[16384] __attribute__((aligned(__alignof__(struct inotify_event))));

    while (!atomic_load(&w->stopped)) {
        struct pollfd fds[2] = {
            { .fd = w->ifd, .events = POLLIN },
            { .fd = w->stop_pipe[0], .events = POLLIN },
        };
        int pr = poll(fds, 2, -1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) break;
        if (!(fds[0].revents & POLLIN)) continue;

        bool relevant = false;
        for (;;) {
            ssize_t len = read(w->ifd, buf, sizeof buf);
            if (len <= 0) {
                if (len < 0 && errno == EINTR) continue;
                break;
            }
            const char *ptr = buf;
            while (ptr < buf + len) {
                const struct inotify_event *ev = (const struct inotify_event *)ptr;
                if (ev->mask & IN_Q_OVERFLOW) {
                    relevant = true;
                } else {
                    const char *dir_rel = linux_watch_rel_for_wd(w, ev->wd);
                    char full_rel[768];
                    if (dir_rel && dir_rel[0] && ev->len > 0 && ev->name[0]) {
                        snprintf(full_rel, sizeof full_rel, "%s/%s", dir_rel, ev->name);
                    } else if (ev->len > 0 && ev->name[0]) {
                        snprintf(full_rel, sizeof full_rel, "%s", ev->name);
                    } else {
                        snprintf(full_rel, sizeof full_rel, "%s", dir_rel ? dir_rel : "");
                    }
                    if ((ev->mask & (IN_CREATE | IN_MOVED_TO)) && (ev->mask & IN_ISDIR) &&
                        full_rel[0]) {
                        linux_watch_add_dir(w, full_rel, 1);
                    }
                    if (app_fs_watch_path_is_relevant(full_rel)) {
                        relevant = true;
                    }
                }
                ptr += sizeof(struct inotify_event) + ev->len;
            }
        }
        if (relevant && !atomic_load(&w->stopped) && w->on_change) {
            w->on_change(w->user);
        }
    }
    return NULL;
}

app_fs_watch *app_fs_watch_start(const char *root_path, app_fs_watch_cb on_change, void *user) {
    if (!root_path || !root_path[0] || !on_change) return NULL;
    struct stat st;
    if (stat(root_path, &st) != 0 || !S_ISDIR(st.st_mode)) return NULL;

    int ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ifd < 0) return NULL;
    int sp[2] = { -1, -1 };
    if (pipe(sp) != 0) {
        close(ifd);
        return NULL;
    }
    (void)fcntl(sp[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(sp[1], F_SETFD, FD_CLOEXEC);

    app_fs_watch *w = calloc(1, sizeof *w);
    if (!w) {
        close(ifd);
        close(sp[0]);
        close(sp[1]);
        return NULL;
    }
    w->ifd = ifd;
    w->stop_pipe[0] = sp[0];
    w->stop_pipe[1] = sp[1];
    w->on_change = on_change;
    w->user = user;
    atomic_init(&w->stopped, false);
    if (!realpath(root_path, w->root)) {
        snprintf(w->root, sizeof w->root, "%s", root_path);
    }
    size_t rlen = strlen(w->root);
    while (rlen > 1 && w->root[rlen - 1] == '/') w->root[--rlen] = '\0';

    linux_watch_add_dir(w, "", 0);
    if (w->count == 0 || pthread_create(&w->thread, NULL, linux_fs_watch_thread, w) != 0) {
        free(w->entries);
        close(w->ifd);
        close(w->stop_pipe[0]);
        close(w->stop_pipe[1]);
        free(w);
        return NULL;
    }
    return w;
}

void app_fs_watch_stop(app_fs_watch *watch) {
    if (!watch) return;
    atomic_store(&watch->stopped, true);
    char b = 1;
    ssize_t wr = write(watch->stop_pipe[1], &b, 1);
    (void)wr;
    pthread_join(watch->thread, NULL);
    free(watch->entries);
    close(watch->ifd);
    close(watch->stop_pipe[0]);
    close(watch->stop_pipe[1]);
    free(watch);
}
#else
app_fs_watch *app_fs_watch_start(const char *root_path, app_fs_watch_cb on_change, void *user) {
    (void)root_path; (void)on_change; (void)user;
    return NULL;
}
void app_fs_watch_stop(app_fs_watch *watch) { (void)watch; }
#endif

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
