#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mcode_proc.h"
#include "mcode_thread.h"
#include "mcode_types.h"
#include "app_log.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32

#include <wchar.h>

struct mcode_proc {
    HANDLE process;
    HANDLE job;
    HANDLE stdin_wr;
    HANDLE stdout_rd;
    HANDLE stderr_rd;
    mcode_proc_bytes_fn on_bytes;
    mcode_proc_exit_fn on_exit;
    void *user;

    mcode_thread_handle out_thread;
    bool out_thread_started;
    mcode_thread_handle err_thread;
    bool err_thread_started;
    mcode_thread_handle wait_thread;
    bool wait_thread_started;

    mcode_mutex mu;
    mcode_cond done_cond;
    mcode_mutex write_mu;
    bool running;
    bool stop_requested;
    bool abort_io;
};

static wchar_t *win32_utf8_to_wide(const char *s) {
    if (!s) return NULL;
    int need = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (need <= 0) return NULL;
    wchar_t *w = (wchar_t *)malloc((size_t)need * sizeof(wchar_t));
    if (!w) return NULL;
    if (MultiByteToWideChar(CP_UTF8, 0, s, -1, w, need) <= 0) {
        free(w);
        return NULL;
    }
    return w;
}

static bool win32_wide_to_utf8(const wchar_t *w, char *out, size_t cap) {
    if (!w || !out || cap == 0) return false;
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL);
    return n > 0 && (size_t)n <= cap;
}

static bool win32_is_file(const wchar_t *path) {
    if (!path || !path[0]) return false;
    DWORD attr = GetFileAttributesW(path);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

static bool win32_probe_with_exts(const wchar_t *base, char *out, size_t cap) {
    static const wchar_t *const exts[] = { L"", L".exe", L".cmd", L".bat", L".com" };
    for (size_t i = 0; i < sizeof exts / sizeof exts[0]; ++i) {
        wchar_t cand[4096];
        int n = swprintf(cand, sizeof cand / sizeof cand[0], L"%ls%ls", base, exts[i]);
        if (n > 0 && (size_t)n < sizeof cand / sizeof cand[0] && win32_is_file(cand)) {
            return win32_wide_to_utf8(cand, out, cap);
        }
    }
    return false;
}

bool mcode_find_executable(const char *name_or_path, char *out, size_t cap) {
    if (out && cap > 0) out[0] = '\0';
    if (!name_or_path || !name_or_path[0]) return false;

    char expanded[MCODE_PATH_MAX];
    const char *target = name_or_path;
    if (name_or_path[0] == '~' && (name_or_path[1] == '/' || name_or_path[1] == '\\')) {
        const char *home = getenv("USERPROFILE");
        if (!home || !home[0]) home = getenv("HOME");
        if (home && home[0]) {
            snprintf(expanded, sizeof expanded, "%s%s", home, name_or_path + 1);
            target = expanded;
        }
    }

    wchar_t *wtarget = win32_utf8_to_wide(target);
    if (!wtarget) return false;
    for (wchar_t *p = wtarget; *p; ++p) {
        if (*p == L'/') *p = L'\\';
    }

    if (wcschr(wtarget, L'\\') || wcschr(wtarget, L':')) {
        bool ok = win32_probe_with_exts(wtarget, out, cap);
        free(wtarget);
        return ok;
    }

    /* SearchPathW checks PATH and applies PATHEXT automatically if extension omitted */
    static const wchar_t *const search_exts[] = { NULL, L".exe", L".cmd", L".bat", L".com" };
    for (size_t i = 0; i < sizeof search_exts / sizeof search_exts[0]; ++i) {
        wchar_t found[4096];
        DWORD n = SearchPathW(NULL, wtarget, search_exts[i],
                              (DWORD)(sizeof found / sizeof found[0]), found, NULL);
        if (n > 0 && n < sizeof found / sizeof found[0]) {
            bool ok = win32_wide_to_utf8(found, out, cap);
            free(wtarget);
            return ok;
        }
    }

    /* Check common Windows user install directories */
    static const struct { const char *env; const char *suffix; } k_win_dirs[] = {
        { "USERPROFILE",  "\\.local\\bin" },
        { "USERPROFILE",  "\\.cargo\\bin" },
        { "USERPROFILE",  "\\.gemini\\bin" },
        { "USERPROFILE",  "\\.antigravity\\bin" },
        { "USERPROFILE",  "\\bin" },
        { "APPDATA",      "\\npm" },
        { "LOCALAPPDATA", "\\Programs\\Git\\cmd" },
        { "LOCALAPPDATA", "\\pnpm" },
    };
    for (size_t i = 0; i < sizeof k_win_dirs / sizeof k_win_dirs[0]; ++i) {
        const char *root = getenv(k_win_dirs[i].env);
        if (!root || !root[0]) continue;
        char cand_u8[MCODE_PATH_MAX];
        snprintf(cand_u8, sizeof cand_u8, "%s%s\\%s", root, k_win_dirs[i].suffix, name_or_path);
        wchar_t *wc = win32_utf8_to_wide(cand_u8);
        if (wc) {
            bool ok = win32_probe_with_exts(wc, out, cap);
            free(wc);
            if (ok) { free(wtarget); return true; }
        }
    }

    free(wtarget);
    return false;
}

static void win32_append_quoted_arg(mcode_str *cmd, const char *arg) {
    if (cmd->len > 0) mcode_str_append_cstr(cmd, " ");
    if (!arg || !arg[0]) {
        mcode_str_append_cstr(cmd, "\"\"");
        return;
    }
    bool need_quotes = false;
    for (const char *p = arg; *p; ++p) {
        if (*p == ' ' || *p == '\t' || *p == '"' || *p == '\n' || *p == '\v') {
            need_quotes = true;
            break;
        }
    }
    if (!need_quotes) {
        mcode_str_append_cstr(cmd, arg);
        return;
    }
    mcode_str_append(cmd, "\"", 1);
    size_t backslashes = 0;
    for (const char *p = arg; *p; ++p) {
        if (*p == '\\') {
            ++backslashes;
        } else if (*p == '"') {
            for (size_t i = 0; i < backslashes * 2 + 1; ++i) mcode_str_append(cmd, "\\", 1);
            mcode_str_append(cmd, "\"", 1);
            backslashes = 0;
        } else {
            for (size_t i = 0; i < backslashes; ++i) mcode_str_append(cmd, "\\", 1);
            backslashes = 0;
            mcode_str_append(cmd, p, 1);
        }
    }
    for (size_t i = 0; i < backslashes * 2; ++i) mcode_str_append(cmd, "\\", 1);
    mcode_str_append(cmd, "\"", 1);
}

static bool win32_env_append(wchar_t **block, size_t *used, size_t *cap, const wchar_t *entry) {
    size_t len = wcslen(entry) + 1;
    if (len > SIZE_MAX / sizeof(wchar_t) - 2 || *used > SIZE_MAX / sizeof(wchar_t) - len - 2) {
        return false;
    }
    size_t need = *used + len + 2;
    if (need >= *cap) {
        size_t ncap = *cap ? *cap : 4096;
        while (need >= ncap) {
            if (ncap > (SIZE_MAX / sizeof(wchar_t)) / 2) {
                ncap = need + 1;
                break;
            }
            ncap *= 2;
        }
        wchar_t *grown = (wchar_t *)realloc(*block, ncap * sizeof(wchar_t));
        if (!grown) return false;
        *block = grown;
        *cap = ncap;
    }
    memcpy(*block + *used, entry, len * sizeof(wchar_t));
    *used += len;
    return true;
}

static wchar_t *win32_build_env_block(const char *const *overrides) {
    if (!overrides || !overrides[0]) return NULL;
    wchar_t *cur = GetEnvironmentStringsW();
    if (!cur) return NULL;

    size_t ov_count = 0;
    while (overrides[ov_count]) ++ov_count;
    wchar_t **wov = (wchar_t **)calloc(ov_count, sizeof(wchar_t *));
    size_t cap = 4096, used = 0;
    wchar_t *block = wov ? (wchar_t *)malloc(cap * sizeof(wchar_t)) : NULL;
    if (!block) {
        free(wov);
        FreeEnvironmentStringsW(cur);
        return NULL;
    }
    bool ok = true;
    for (size_t i = 0; i < ov_count; ++i) {
        wov[i] = win32_utf8_to_wide(overrides[i]);
        if (!wov[i]) { ok = false; break; }
    }

    for (const wchar_t *p = cur; ok && *p; p += wcslen(p) + 1) {
        const wchar_t *eq = wcschr(p, L'=');
        bool replaced = false;
        if (eq && eq > p) {
            size_t klen = (size_t)(eq - p);
            for (size_t i = 0; i < ov_count && !replaced; ++i) {
                const wchar_t *oeq = wov[i] ? wcschr(wov[i], L'=') : NULL;
                if (oeq && (size_t)(oeq - wov[i]) == klen && _wcsnicmp(p, wov[i], klen) == 0) {
                    replaced = true;
                }
            }
        }
        if (!replaced && !win32_env_append(&block, &used, &cap, p)) ok = false;
    }
    FreeEnvironmentStringsW(cur);

    for (size_t i = 0; i < ov_count; ++i) {
        if (ok && wov[i]) {
            const wchar_t *oeq = wcschr(wov[i], L'=');
            bool shadowed = false;
            if (oeq && oeq > wov[i]) {
                size_t klen = (size_t)(oeq - wov[i]);
                for (size_t j = i + 1; j < ov_count; ++j) {
                    const wchar_t *jeq = wov[j] ? wcschr(wov[j], L'=') : NULL;
                    if (jeq && (size_t)(jeq - wov[j]) == klen && _wcsnicmp(wov[i], wov[j], klen) == 0) {
                        shadowed = true;
                        break;
                    }
                }
            }
            if (oeq && !shadowed && !win32_env_append(&block, &used, &cap, wov[i])) ok = false;
        }
        free(wov[i]);
    }
    free(wov);
    if (!ok) {
        free(block);
        return NULL;
    }
    if (used == 0) {
        block[0] = L'\0';
        block[1] = L'\0';
    } else {
        block[used] = L'\0';
    }
    return block;
}

typedef struct {
    mcode_proc *proc;
    HANDLE pipe;
    bool is_stderr;
} win32_pipe_reader;

static void *win32_reader_main(void *arg) {
    win32_pipe_reader *r = (win32_pipe_reader *)arg;
    mcode_proc *proc = r->proc;
    HANDLE pipe = r->pipe;
    bool is_stderr = r->is_stderr;
    free(r);

    char buf[4096];
    for (;;) {
        mcode_mutex_lock(&proc->mu);
        bool aborted = proc->abort_io;
        mcode_mutex_unlock(&proc->mu);
        if (aborted) break;

        DWORD got = 0;
        BOOL ok = ReadFile(pipe, buf, sizeof buf, &got, NULL);
        if (!ok || got == 0) break;

        mcode_mutex_lock(&proc->mu);
        aborted = proc->abort_io;
        mcode_mutex_unlock(&proc->mu);
        if (aborted) break;

        if (proc->on_bytes) proc->on_bytes(buf, (size_t)got, is_stderr, proc->user);
    }
    CloseHandle(pipe);
    return NULL;
}

static void *win32_waiter_main(void *arg) {
    mcode_proc *proc = (mcode_proc *)arg;
    WaitForSingleObject(proc->process, INFINITE);

    if (proc->out_thread_started) {
        mcode_thread_join(proc->out_thread);
        proc->out_thread_started = false;
    }
    if (proc->err_thread_started) {
        mcode_thread_join(proc->err_thread);
        proc->err_thread_started = false;
    }

    DWORD code = (DWORD)-1;
    GetExitCodeProcess(proc->process, &code);

    mcode_mutex_lock(&proc->mu);
    bool killed = proc->stop_requested || proc->abort_io;
    proc->running = false;
    mcode_cond_broadcast(&proc->done_cond);
    mcode_mutex_unlock(&proc->mu);

    if (proc->on_exit) proc->on_exit((int)code, killed, proc->user);
    return NULL;
}

static bool win32_resolve_npm_cmd_shim(const char *cmd_path,
                                       char *node_out, size_t node_cap,
                                       char *js_out, size_t js_cap) {
    wchar_t *wpath = win32_utf8_to_wide(cmd_path);
    if (!wpath) return false;
    FILE *f = _wfopen(wpath, L"rb");
    free(wpath);
    if (!f) return false;
    char buf[4096];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = '\0';

    const char *dp = strstr(buf, "%dp0%\\");
    if (!dp) dp = strstr(buf, "%~dp0\\");
    if (!dp) return false;
    const char *rel = strchr(dp, '\\');
    if (!rel) return false;
    rel++;
    const char *end = rel;
    while (*end && *end != '"' && *end != '\r' && *end != '\n' && *end != ' ') ++end;
    size_t rlen = (size_t)(end - rel);
    if (rlen < 4 || (_strnicmp(end - 3, ".js", 3) != 0 && _strnicmp(end - 4, ".mjs", 4) != 0 &&
                     _strnicmp(end - 4, ".cjs", 4) != 0)) {
        return false;
    }

    const char *last_sep = strrchr(cmd_path, '\\');
    const char *last_fwd = strrchr(cmd_path, '/');
    if (last_fwd && (!last_sep || last_fwd > last_sep)) last_sep = last_fwd;
    if (!last_sep) return false;
    size_t dlen = (size_t)(last_sep - cmd_path);
    if (dlen + 1 + rlen >= js_cap) return false;
    memcpy(js_out, cmd_path, dlen);
    js_out[dlen] = '\\';
    memcpy(js_out + dlen + 1, rel, rlen);
    js_out[dlen + 1 + rlen] = '\0';

    wchar_t *wjs = win32_utf8_to_wide(js_out);
    bool js_ok = wjs && win32_is_file(wjs);
    free(wjs);
    if (!js_ok) return false;

    char sibling_node[MCODE_PATH_MAX];
    if (dlen + 10 < sizeof sibling_node) {
        memcpy(sibling_node, cmd_path, dlen);
        memcpy(sibling_node + dlen, "\\node.exe", 10);
        wchar_t *wn = win32_utf8_to_wide(sibling_node);
        bool sn_ok = wn && win32_is_file(wn);
        free(wn);
        if (sn_ok) {
            snprintf(node_out, node_cap, "%s", sibling_node);
            return true;
        }
    }
    return mcode_find_executable("node.exe", node_out, node_cap);
}

static bool win32_append_cmd_arg(mcode_str *cmd, const char *arg) {
    if (cmd->len > 0) mcode_str_append_cstr(cmd, " ");
    if (!arg || !arg[0]) {
        mcode_str_append_cstr(cmd, "\"\"");
        return true;
    }
    /* cmd.exe cannot safely quote newlines, embedded quotes, or %/! variable expansion. */
    for (const char *p = arg; *p; ++p) {
        if (*p == '\r' || *p == '\n' || *p == '"' || *p == '%' || *p == '!') return false;
    }
    /* Inside double quotes, cmd.exe treats &|<>()^ as literal without caret prefixes. */
    mcode_str_append(cmd, "\"", 1);
    size_t backslashes = 0;
    for (const char *p = arg; *p; ++p) {
        if (*p == '\\') {
            ++backslashes;
        } else {
            for (size_t i = 0; i < backslashes; ++i) mcode_str_append(cmd, "\\", 1);
            backslashes = 0;
            mcode_str_append(cmd, p, 1);
        }
    }
    for (size_t i = 0; i < backslashes * 2; ++i) mcode_str_append(cmd, "\\", 1);
    mcode_str_append(cmd, "\"", 1);
    return true;
}

static wchar_t *win32_build_cmdline(const char *exe, const char *const *argv,
                                    bool *out_is_batch, bool *out_bypass_cmd) {
    size_t elen = strlen(exe);
    bool is_batch = (elen >= 4 &&
                     (_stricmp(exe + elen - 4, ".cmd") == 0 ||
                      _stricmp(exe + elen - 4, ".bat") == 0));
    char shim_node[MCODE_PATH_MAX] = "";
    char shim_js[MCODE_PATH_MAX] = "";
    bool bypass_cmd = is_batch && win32_resolve_npm_cmd_shim(exe, shim_node, sizeof shim_node,
                                                             shim_js, sizeof shim_js);
    if (out_is_batch) *out_is_batch = is_batch;
    if (out_bypass_cmd) *out_bypass_cmd = bypass_cmd;

    mcode_str cmdline;
    mcode_str_init(&cmdline);
    if (bypass_cmd) {
        win32_append_quoted_arg(&cmdline, shim_node);
        win32_append_quoted_arg(&cmdline, shim_js);
        for (size_t i = 1; argv[i]; ++i) win32_append_quoted_arg(&cmdline, argv[i]);
    } else if (is_batch) {
        mcode_str_append_cstr(&cmdline, "cmd.exe /d /s /c \"");
        bool args_ok = win32_append_cmd_arg(&cmdline, exe);
        for (size_t i = 1; args_ok && argv[i]; ++i) {
            args_ok = win32_append_cmd_arg(&cmdline, argv[i]);
        }
        mcode_str_append_cstr(&cmdline, "\"");
        if (!args_ok) {
            mcode_str_free(&cmdline);
            return NULL;
        }
    } else {
        win32_append_quoted_arg(&cmdline, exe);
        for (size_t i = 1; argv[i]; ++i) win32_append_quoted_arg(&cmdline, argv[i]);
    }
    wchar_t *wcmd = win32_utf8_to_wide(mcode_str_cstr(&cmdline));
    mcode_str_free(&cmdline);
    return wcmd;
}

static bool win32_start_reader(mcode_proc *proc, HANDLE *pipe_slot, bool is_stderr,
                               mcode_thread_handle *thread_slot, bool *started_slot) {
    if (!*pipe_slot) return true;
    win32_pipe_reader *r = (win32_pipe_reader *)malloc(sizeof *r);
    if (!r) return false;
    *r = (win32_pipe_reader){ .proc = proc, .pipe = *pipe_slot, .is_stderr = is_stderr };
    if (mcode_thread_create(thread_slot, win32_reader_main, r)) {
        *started_slot = true;
        *pipe_slot = NULL;
        return true;
    }
    free(r);
    return false;
}

mcode_proc *mcode_proc_spawn(const mcode_proc_desc *desc) {
    if (!desc || !desc->argv || !desc->argv[0] || !desc->argv[0][0]) return NULL;

    /* Resolve executable if needed (important for .cmd/.bat shims like npm-installed CLIs). */
    char resolved[MCODE_PATH_MAX] = "";
    const char *exe = desc->argv[0];
    if (mcode_find_executable(exe, resolved, sizeof resolved) && resolved[0]) exe = resolved;

    wchar_t *wcmd = win32_build_cmdline(exe, desc->argv, NULL, NULL);
    if (!wcmd) return NULL;

    wchar_t *wcwd = (desc->cwd && desc->cwd[0]) ? win32_utf8_to_wide(desc->cwd) : NULL;
    if (desc->cwd && desc->cwd[0] && !wcwd) {
        free(wcmd);
        return NULL;
    }
    wchar_t *wenv = win32_build_env_block(desc->env);
    if (desc->env && desc->env[0] && !wenv) {
        free(wcmd);
        free(wcwd);
        return NULL;
    }

    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE in_rd = NULL, in_wr = NULL;
    HANDLE out_rd = NULL, out_wr = NULL;
    HANDLE err_rd = NULL, err_wr = NULL;

    bool ok = true;
    if (desc->open_stdin) {
        if (!CreatePipe(&in_rd, &in_wr, &sa, 0) ||
            !SetHandleInformation(in_wr, HANDLE_FLAG_INHERIT, 0)) {
            ok = false;
        }
    } else {
        in_rd = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (in_rd == INVALID_HANDLE_VALUE) {
            in_rd = NULL;
            ok = false;
        }
    }
    if (ok && (!CreatePipe(&out_rd, &out_wr, &sa, 0) ||
               !SetHandleInformation(out_rd, HANDLE_FLAG_INHERIT, 0))) {
        ok = false;
    }
    if (ok && !desc->merge_stderr) {
        if (!CreatePipe(&err_rd, &err_wr, &sa, 0) ||
            !SetHandleInformation(err_rd, HANDLE_FLAG_INHERIT, 0)) {
            ok = false;
        }
    }
    if (!ok) {
        if (in_rd) CloseHandle(in_rd);
        if (in_wr) CloseHandle(in_wr);
        if (out_rd) CloseHandle(out_rd);
        if (out_wr) CloseHandle(out_wr);
        if (err_rd) CloseHandle(err_rd);
        if (err_wr) CloseHandle(err_wr);
        free(wcmd); free(wcwd); free(wenv);
        return NULL;
    }

    STARTUPINFOW si;
    ZeroMemory(&si, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in_rd;
    si.hStdOutput = out_wr;
    si.hStdError = desc->merge_stderr ? out_wr : err_wr;

    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof pi);
    DWORD flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED;
    BOOL created = CreateProcessW(NULL, wcmd, NULL, NULL, TRUE, flags, wenv, wcwd, &si, &pi);
    free(wcmd); free(wcwd); free(wenv);

    CloseHandle(in_rd);
    CloseHandle(out_wr);
    if (err_wr) CloseHandle(err_wr);

    if (!created) {
        if (in_wr) CloseHandle(in_wr);
        CloseHandle(out_rd);
        if (err_rd) CloseHandle(err_rd);
        return NULL;
    }

    HANDLE job = CreateJobObjectW(NULL, NULL);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli;
        ZeroMemory(&jeli, sizeof jeli);
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof jeli);
        if (!AssignProcessToJobObject(job, pi.hProcess)) {
            CloseHandle(job);
            job = NULL;
        }
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    mcode_proc *proc = (mcode_proc *)calloc(1, sizeof *proc);
    if (!proc) {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hProcess);
        if (job) CloseHandle(job);
        if (in_wr) CloseHandle(in_wr);
        CloseHandle(out_rd);
        if (err_rd) CloseHandle(err_rd);
        return NULL;
    }
    proc->process = pi.hProcess;
    proc->job = job;
    proc->stdin_wr = in_wr;
    proc->stdout_rd = out_rd;
    proc->stderr_rd = err_rd;
    proc->on_bytes = desc->on_bytes;
    proc->on_exit = desc->on_exit;
    proc->user = desc->user;
    proc->running = true;
    mcode_mutex_init(&proc->mu);
    mcode_cond_init(&proc->done_cond);
    mcode_mutex_init(&proc->write_mu);

    bool readers_ok = win32_start_reader(proc, &proc->stdout_rd, false, &proc->out_thread, &proc->out_thread_started) &&
                      win32_start_reader(proc, &proc->stderr_rd, true, &proc->err_thread, &proc->err_thread_started);
    if (!readers_ok || !mcode_thread_create(&proc->wait_thread, win32_waiter_main, proc)) {
        mcode_proc_kill(proc);
        if (proc->out_thread_started) mcode_thread_join(proc->out_thread);
        if (proc->err_thread_started) mcode_thread_join(proc->err_thread);
        if (proc->stdout_rd) CloseHandle(proc->stdout_rd);
        if (proc->stderr_rd) CloseHandle(proc->stderr_rd);
        if (proc->stdin_wr) CloseHandle(proc->stdin_wr);
        if (proc->job) CloseHandle(proc->job);
        CloseHandle(proc->process);
        mcode_mutex_destroy(&proc->write_mu);
        mcode_cond_destroy(&proc->done_cond);
        mcode_mutex_destroy(&proc->mu);
        free(proc);
        return NULL;
    }
    proc->wait_thread_started = true;
    return proc;
}

bool mcode_proc_write(mcode_proc *proc, const char *data, size_t len) {
    if (!proc || !data || len == 0) return false;
    mcode_mutex_lock(&proc->write_mu);
    HANDLE h = proc->stdin_wr;
    if (!h) {
        mcode_mutex_unlock(&proc->write_mu);
        return false;
    }
    const char *p = data;
    size_t rem = len;
    bool ok = true;
    while (rem > 0) {
        mcode_mutex_lock(&proc->mu);
        bool aborted = proc->abort_io;
        mcode_mutex_unlock(&proc->mu);
        if (aborted) {
            ok = false;
            break;
        }
        DWORD chunk = rem > 65536 ? 65536 : (DWORD)rem;
        DWORD written = 0;
        if (!WriteFile(h, p, chunk, &written, NULL) || written == 0) {
            ok = false;
            break;
        }
        p += written;
        rem -= written;
    }
    mcode_mutex_unlock(&proc->write_mu);
    return ok;
}

void mcode_proc_close_stdin(mcode_proc *proc) {
    if (!proc) return;
    mcode_mutex_lock(&proc->write_mu);
    if (proc->stdin_wr) {
        CloseHandle(proc->stdin_wr);
        proc->stdin_wr = NULL;
    }
    mcode_mutex_unlock(&proc->write_mu);
}

static void win32_terminate_proc(mcode_proc *proc, bool abort_io) {
    if (!proc) return;
    mcode_mutex_lock(&proc->mu);
    bool running = proc->running;
    proc->stop_requested = true;
    if (abort_io) proc->abort_io = true;
    mcode_mutex_unlock(&proc->mu);
    if (running) {
        if (proc->job) TerminateJobObject(proc->job, 1);
        else if (proc->process) TerminateProcess(proc->process, 1);
    }
    if (abort_io) mcode_proc_close_stdin(proc);
}

void mcode_proc_stop(mcode_proc *proc) { win32_terminate_proc(proc, false); }
void mcode_proc_kill(mcode_proc *proc) { win32_terminate_proc(proc, true); }

bool mcode_proc_is_running(const mcode_proc *proc) {
    if (!proc) return false;
    mcode_proc *mp = (mcode_proc *)proc;
    mcode_mutex_lock(&mp->mu);
    bool r = mp->running;
    mcode_mutex_unlock(&mp->mu);
    return r;
}

void mcode_proc_destroy_timeout(mcode_proc *proc, int grace_ms) {
    if (!proc) return;
    mcode_mutex_lock(&proc->mu);
    bool running = proc->running;
    bool already_killing = proc->abort_io;
    mcode_mutex_unlock(&proc->mu);
    if (running && !already_killing) {
        if (grace_ms > 0) {
            mcode_proc_stop(proc);
            mcode_mutex_lock(&proc->mu);
            if (proc->running) {
                (void)mcode_cond_timedwait_ms(&proc->done_cond, &proc->mu, grace_ms);
            }
            mcode_mutex_unlock(&proc->mu);
        }
        if (mcode_proc_is_running(proc)) {
            mcode_proc_kill(proc);
        }
    }
    if (proc->wait_thread_started) {
        mcode_thread_join(proc->wait_thread);
        proc->wait_thread_started = false;
    }
    mcode_proc_close_stdin(proc);
    if (proc->stdout_rd) CloseHandle(proc->stdout_rd);
    if (proc->stderr_rd) CloseHandle(proc->stderr_rd);
    if (proc->job) CloseHandle(proc->job);
    if (proc->process) CloseHandle(proc->process);
    mcode_mutex_destroy(&proc->write_mu);
    mcode_cond_destroy(&proc->done_cond);
    mcode_mutex_destroy(&proc->mu);
    free(proc);
}

void mcode_proc_destroy(mcode_proc *proc) {
    mcode_proc_destroy_timeout(proc, 150);
}

bool mcode_proc_launch_detached(const char *const *argv, const char *cwd,
                                char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!argv || !argv[0] || !argv[0][0]) {
        if (err && err_cap > 0) snprintf(err, err_cap, "No command specified.");
        return false;
    }

    char resolved[MCODE_PATH_MAX] = "";
    if (!mcode_find_executable(argv[0], resolved, sizeof resolved) || !resolved[0]) {
        if (err && err_cap > 0) snprintf(err, err_cap, "Could not find '%s'.", argv[0]);
        return false;
    }

    bool is_batch = false, bypass_cmd = false;
    wchar_t *wcmd = win32_build_cmdline(resolved, argv, &is_batch, &bypass_cmd);
    if (!wcmd) {
        if (err && err_cap > 0) snprintf(err, err_cap, "Invalid argument or command line for '%s'.", argv[0]);
        return false;
    }

    wchar_t *wcwd = (cwd && cwd[0]) ? win32_utf8_to_wide(cwd) : NULL;
    STARTUPINFOW si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof pi);

    DWORD flags = CREATE_NEW_PROCESS_GROUP | ((is_batch || bypass_cmd) ? CREATE_NO_WINDOW : 0);
    BOOL created = CreateProcessW(NULL, wcmd, NULL, NULL, FALSE, flags, NULL, wcwd, &si, &pi);
    DWORD last_err = created ? 0 : GetLastError();
    free(wcmd);
    free(wcwd);

    if (!created) {
        if (err && err_cap > 0) {
            snprintf(err, err_cap, "Failed to launch '%s' (error %lu).",
                     argv[0], (unsigned long)last_err);
        }
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

#else

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static pthread_once_t g_sigpipe_once = PTHREAD_ONCE_INIT;
static void ignore_sigpipe_once(void) {
    (void)signal(SIGPIPE, SIG_IGN);
}

struct mcode_proc {
    pid_t pid;
    int stdin_fd;
    int stdout_fd;
    int stderr_fd;
    int wake_pipe[2];
    mcode_proc_bytes_fn on_bytes;
    mcode_proc_exit_fn on_exit;
    void *user;

    mcode_thread_handle thread;
    bool thread_started;
    mcode_mutex mu;
    mcode_cond done_cond;
    mcode_mutex write_mu;
    bool running;
    bool stop_requested;
    bool abort_io;
    bool detached;
};

static bool is_executable_file(const char *path) {
    if (!path || !path[0]) return false;
    struct stat st;
    if (stat(path, &st) != 0) return false;
    if (!S_ISREG(st.st_mode)) return false;
    return access(path, X_OK) == 0;
}

bool mcode_find_executable(const char *name_or_path, char *out, size_t cap) {
    if (out && cap > 0) out[0] = '\0';
    if (!name_or_path || !name_or_path[0]) return false;

    /* Explicit path (contains '/') or ~ expansion */
    if (name_or_path[0] == '~' && (name_or_path[1] == '/' || name_or_path[1] == '\\')) {
        const char *home = getenv("HOME");
#ifdef _WIN32
        if (!home || !home[0]) home = getenv("USERPROFILE");
#endif
        if (home && home[0]) {
            char expanded[1024];
            int n = snprintf(expanded, sizeof expanded, "%s%s", home, name_or_path + 1);
            if (n > 0 && (size_t)n < sizeof expanded && is_executable_file(expanded)) {
                if (out && cap > 0) snprintf(out, cap, "%s", expanded);
                return true;
            }
        }
        return false;
    }
    if (strchr(name_or_path, '/')) {
        if (is_executable_file(name_or_path)) {
            if (out && cap > 0) snprintf(out, cap, "%s", name_or_path);
            return true;
        }
        return false;
    }

    /* Search PATH */
    const char *path_env = getenv("PATH");
    if (path_env && path_env[0]) {
        const char *p = path_env;
        while (*p) {
            const char *colon = strchr(p, ':');
            size_t dir_len = colon ? (size_t)(colon - p) : strlen(p);
            if (dir_len > 0 && dir_len < 900) {
                char candidate[1024];
                snprintf(candidate, sizeof candidate, "%.*s/%s", (int)dir_len, p, name_or_path);
                if (is_executable_file(candidate)) {
                    if (out && cap > 0) snprintf(out, cap, "%s", candidate);
                    return true;
                }
            }
            if (!colon) break;
            p = colon + 1;
        }
    }

    /* Check common macOS/Unix user & Homebrew install locations (important when launched from .app bundle) */
    const char *home = getenv("HOME");
    static const char *const extra_dirs[] = {
        "/opt/homebrew/bin",
        "/usr/local/bin",
        "/usr/bin",
        "/bin",
    };
    if (home && home[0]) {
        static const char *const home_suffixes[] = {
            "/.local/bin",
            "/.cargo/bin",
            "/.npm-global/bin",
            "/bin",
            "/.gemini/bin",
            "/.antigravity/bin",
        };
        for (size_t i = 0; i < sizeof home_suffixes / sizeof home_suffixes[0]; ++i) {
            char candidate[1024];
            snprintf(candidate, sizeof candidate, "%s%s/%s", home, home_suffixes[i], name_or_path);
            if (is_executable_file(candidate)) {
                if (out && cap > 0) snprintf(out, cap, "%s", candidate);
                return true;
            }
        }
    }
    for (size_t i = 0; i < sizeof extra_dirs / sizeof extra_dirs[0]; ++i) {
        char candidate[1024];
        snprintf(candidate, sizeof candidate, "%s/%s", extra_dirs[i], name_or_path);
        if (is_executable_file(candidate)) {
            if (out && cap > 0) snprintf(out, cap, "%s", candidate);
            return true;
        }
    }
    return false;
}

static void posix_free_strv(char **vec) {
    if (!vec) return;
    for (size_t i = 0; vec[i]; ++i) free(vec[i]);
    free(vec);
}

static bool posix_env_set(char ***vec, size_t *len, size_t *cap, const char *kv) {
    const char *eq = strchr(kv, '=');
    if (!eq || eq == kv) return true;
    size_t klen = (size_t)(eq - kv);
    char *copy = strdup(kv);
    if (!copy) return false;
    for (size_t i = 0; i < *len; ++i) {
        if (strncmp((*vec)[i], kv, klen) == 0 && (*vec)[i][klen] == '=') {
            free((*vec)[i]);
            (*vec)[i] = copy;
            return true;
        }
    }
    if (*len + 2 > *cap) {
        size_t ncap = (*cap == 0) ? 32 : (*cap * 2);
        char **grown = realloc(*vec, ncap * sizeof(char *));
        if (!grown) {
            free(copy);
            return false;
        }
        *vec = grown;
        *cap = ncap;
    }
    (*vec)[(*len)++] = copy;
    (*vec)[*len] = NULL;
    return true;
}

static char **posix_build_child_envp(const char *const *overrides,
                                     char *out_path_env, size_t out_path_cap) {
    char **vec = NULL;
    size_t len = 0, cap = 0;
    bool has_term = false;
    if (environ) {
        for (size_t i = 0; environ[i]; ++i) {
            if (strncmp(environ[i], "TERM=", 5) == 0) has_term = true;
            if (!posix_env_set(&vec, &len, &cap, environ[i])) {
                posix_free_strv(vec);
                return NULL;
            }
        }
    }

    const char *cur = getenv("PATH");
    const char *home = getenv("HOME");
    char next_path[4096];
    if (home && home[0]) {
        snprintf(next_path, sizeof next_path,
                 "PATH=%s/.local/bin:%s/.gemini/bin:/opt/homebrew/bin:/usr/local/bin:%s",
                 home, home, (cur && cur[0]) ? cur : "/usr/bin:/bin");
    } else {
        snprintf(next_path, sizeof next_path,
                 "PATH=/opt/homebrew/bin:/usr/local/bin:%s",
                 (cur && cur[0]) ? cur : "/usr/bin:/bin");
    }
    if (!posix_env_set(&vec, &len, &cap, next_path)) {
        posix_free_strv(vec);
        return NULL;
    }
    if (!has_term && !posix_env_set(&vec, &len, &cap, "TERM=xterm-256color")) {
        posix_free_strv(vec);
        return NULL;
    }
    if (overrides) {
        for (size_t i = 0; overrides[i]; ++i) {
            if (!posix_env_set(&vec, &len, &cap, overrides[i])) {
                posix_free_strv(vec);
                return NULL;
            }
        }
    }
    if (out_path_env && out_path_cap > 0) {
        out_path_env[0] = '\0';
        for (size_t i = 0; i < len; ++i) {
            if (strncmp(vec[i], "PATH=", 5) == 0) {
                snprintf(out_path_env, out_path_cap, "%s", vec[i] + 5);
                break;
            }
        }
    }
    if (!vec) {
        vec = calloc(1, sizeof(char *));
    }
    return vec;
}

static bool posix_resolve_exe_in_path(const char *exe, const char *path_env,
                                      char *out, size_t cap) {
    if (!exe || !exe[0] || !out || cap == 0) return false;
    out[0] = '\0';
    if (strchr(exe, '/')) {
        snprintf(out, cap, "%s", exe);
        return true;
    }
    if (path_env && path_env[0]) {
        const char *p = path_env;
        while (*p) {
            const char *colon = strchr(p, ':');
            size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
            if (dlen > 0 && dlen < 900) {
                char cand[1024];
                int n = snprintf(cand, sizeof cand, "%.*s/%s", (int)dlen, p, exe);
                if (n > 0 && (size_t)n < sizeof cand && is_executable_file(cand)) {
                    snprintf(out, cap, "%s", cand);
                    return true;
                }
            }
            if (!colon) break;
            p = colon + 1;
        }
    }
    return mcode_find_executable(exe, out, cap);
}

static void set_cloexec(int fd) {
    if (fd < 0) return;
    int flags = fcntl(fd, F_GETFD);
    if (flags >= 0) (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

static void clear_cloexec(int fd) {
    if (fd < 0) return;
    int flags = fcntl(fd, F_GETFD);
    if (flags >= 0 && (flags & FD_CLOEXEC)) (void)fcntl(fd, F_SETFD, flags & ~FD_CLOEXEC);
}

static void set_nonblock(int fd) {
    if (fd < 0) return;
    int flags = fcntl(fd, F_GETFL);
    if (flags >= 0) (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static void proc_wake(mcode_proc *proc) {
    if (!proc || proc->wake_pipe[1] < 0) return;
    char b = 1;
    ssize_t ignored = write(proc->wake_pipe[1], &b, 1);
    (void)ignored;
}

static void proc_drain_fd(mcode_proc *proc, int *fd_p, bool is_stderr) {
    char buf[4096];
    while (*fd_p >= 0) {
        mcode_mutex_lock(&proc->mu);
        bool aborted = proc->abort_io;
        mcode_mutex_unlock(&proc->mu);
        if (aborted) return;

        ssize_t n = read(*fd_p, buf, sizeof buf);
        if (n > 0) {
            if (proc->on_bytes) proc->on_bytes(buf, (size_t)n, is_stderr, proc->user);
        } else if (n == 0) {
            close(*fd_p);
            *fd_p = -1;
            return;
        } else {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            close(*fd_p);
            *fd_p = -1;
            return;
        }
    }
}

static void *proc_reader_main(void *arg) {
    mcode_proc *proc = (mcode_proc *)arg;
    int fd_out = proc->stdout_fd;
    int fd_err = proc->stderr_fd;
    int fd_wake = proc->wake_pipe[0];
    int status = 0;
    bool reaped = false;
    bool have_status = false;

    while (fd_out >= 0 || fd_err >= 0) {
        mcode_mutex_lock(&proc->mu);
        bool aborted = proc->abort_io;
        mcode_mutex_unlock(&proc->mu);
        if (aborted) break;

        struct pollfd pfds[3];
        nfds_t nfds = 0;
        int idx_wake = -1, idx_out = -1, idx_err = -1;
        if (fd_wake >= 0) {
            idx_wake = (int)nfds;
            pfds[nfds++] = (struct pollfd){ .fd = fd_wake, .events = POLLIN, .revents = 0 };
        }
        if (fd_out >= 0) {
            idx_out = (int)nfds;
            pfds[nfds++] = (struct pollfd){ .fd = fd_out, .events = POLLIN, .revents = 0 };
        }
        if (fd_err >= 0) {
            idx_err = (int)nfds;
            pfds[nfds++] = (struct pollfd){ .fd = fd_err, .events = POLLIN, .revents = 0 };
        }

        int ready = poll(pfds, nfds, 100);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (idx_wake >= 0 && (pfds[idx_wake].revents & (POLLIN | POLLHUP | POLLERR))) {
            char discard[64];
            while (read(fd_wake, discard, sizeof discard) > 0) {}
            mcode_mutex_lock(&proc->mu);
            aborted = proc->abort_io;
            mcode_mutex_unlock(&proc->mu);
            if (aborted) break;
        }
        if (ready == 0) {
            if (!reaped && proc->pid > 0) {
                pid_t w = waitpid(proc->pid, &status, WNOHANG);
                if (w == proc->pid) {
                    reaped = true;
                    have_status = true;
                    if (fd_out >= 0) proc_drain_fd(proc, &fd_out, false);
                    if (fd_err >= 0) proc_drain_fd(proc, &fd_err, true);
                    break;
                } else if (w < 0 && errno == ECHILD) {
                    reaped = true;
                    break;
                }
            }
            continue;
        }

        if (idx_out >= 0 && (pfds[idx_out].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
            if (pfds[idx_out].revents & POLLNVAL) {
                close(fd_out);
                fd_out = -1;
            } else {
                proc_drain_fd(proc, &fd_out, false);
                if (fd_out >= 0 && (pfds[idx_out].revents & POLLERR)) {
                    close(fd_out);
                    fd_out = -1;
                }
            }
        }
        if (idx_err >= 0 && (pfds[idx_err].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
            if (pfds[idx_err].revents & POLLNVAL) {
                close(fd_err);
                fd_err = -1;
            } else {
                proc_drain_fd(proc, &fd_err, true);
                if (fd_err >= 0 && (pfds[idx_err].revents & POLLERR)) {
                    close(fd_err);
                    fd_err = -1;
                }
            }
        }
    }

    if (fd_out >= 0) close(fd_out);
    if (fd_err >= 0) close(fd_err);
    proc->stdout_fd = -1;
    proc->stderr_fd = -1;

    while (!reaped && proc->pid > 0) {
        mcode_mutex_lock(&proc->mu);
        bool is_detached = proc->detached;
        mcode_mutex_unlock(&proc->mu);
        if (is_detached) return NULL;

        pid_t w = waitpid(proc->pid, &status, WNOHANG);
        if (w == proc->pid) {
            reaped = true;
            have_status = true;
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else if (w < 0) {
            break;
        } else if (fd_wake >= 0) {
            struct pollfd wp = { .fd = fd_wake, .events = POLLIN, .revents = 0 };
            if (poll(&wp, 1, 20) > 0) {
                char discard[64];
                while (read(fd_wake, discard, sizeof discard) > 0) {}
            }
        } else {
            (void)poll(NULL, 0, 10);
        }
    }

    mcode_mutex_lock(&proc->mu);
    if (proc->detached) {
        mcode_mutex_unlock(&proc->mu);
        return NULL;
    }
    mcode_mutex_unlock(&proc->mu);

    int exit_code = -1;
    bool killed = false;
    if (have_status) {
        if (WIFEXITED(status)) {
            exit_code = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
            exit_code = 128 + WTERMSIG(status);
            killed = true;
        }
    }

    mcode_mutex_lock(&proc->mu);
    if (proc->stop_requested || proc->abort_io) killed = true;
    proc->pid = -1;
    proc->running = false;
    mcode_cond_broadcast(&proc->done_cond);
    mcode_mutex_unlock(&proc->mu);

    if (proc->on_exit) proc->on_exit(exit_code, killed, proc->user);
    return NULL;
}

mcode_proc *mcode_proc_spawn(const mcode_proc_desc *desc) {
    if (!desc || !desc->argv || !desc->argv[0] || !desc->argv[0][0]) return NULL;
    pthread_once(&g_sigpipe_once, ignore_sigpipe_once);

    int in_pipe[2] = { -1, -1 };
    int out_pipe[2] = { -1, -1 };
    int err_pipe[2] = { -1, -1 };
    int wake_pipe[2] = { -1, -1 };
    if (desc->open_stdin) {
        if (pipe(in_pipe) != 0) return NULL;
    }
    if (pipe(out_pipe) != 0) {
        if (in_pipe[0] >= 0) { close(in_pipe[0]); close(in_pipe[1]); }
        return NULL;
    }
    if (!desc->merge_stderr) {
        if (pipe(err_pipe) != 0) {
            if (in_pipe[0] >= 0) { close(in_pipe[0]); close(in_pipe[1]); }
            close(out_pipe[0]);
            close(out_pipe[1]);
            return NULL;
        }
    }
    if (pipe(wake_pipe) != 0) {
        if (in_pipe[0] >= 0) { close(in_pipe[0]); close(in_pipe[1]); }
        close(out_pipe[0]);
        close(out_pipe[1]);
        if (err_pipe[0] >= 0) { close(err_pipe[0]); close(err_pipe[1]); }
        return NULL;
    }

    if (in_pipe[0] >= 0) set_cloexec(in_pipe[0]);
    if (in_pipe[1] >= 0) {
        set_cloexec(in_pipe[1]);
        set_nonblock(in_pipe[1]);
#ifdef F_SETNOSIGPIPE
        (void)fcntl(in_pipe[1], F_SETNOSIGPIPE, 1);
#endif
    }
    set_cloexec(out_pipe[0]);
    set_cloexec(out_pipe[1]);
    set_nonblock(out_pipe[0]);
    if (err_pipe[0] >= 0) {
        set_cloexec(err_pipe[0]);
        set_nonblock(err_pipe[0]);
    }
    if (err_pipe[1] >= 0) set_cloexec(err_pipe[1]);
    set_cloexec(wake_pipe[0]);
    set_cloexec(wake_pipe[1]);
    set_nonblock(wake_pipe[0]);
    set_nonblock(wake_pipe[1]);

    size_t argc = 0;
    while (desc->argv[argc]) ++argc;
    char **child_argv = calloc(argc + 1, sizeof(char *));
    if (!child_argv) {
        if (in_pipe[0] >= 0) { close(in_pipe[0]); close(in_pipe[1]); }
        close(out_pipe[0]); close(out_pipe[1]);
        if (err_pipe[0] >= 0) { close(err_pipe[0]); close(err_pipe[1]); }
        close(wake_pipe[0]); close(wake_pipe[1]);
        return NULL;
    }
    for (size_t i = 0; i < argc; ++i) {
        child_argv[i] = strdup(desc->argv[i]);
    }
    char path_env[4096] = "";
    char **child_envp = posix_build_child_envp(desc->env, path_env, sizeof path_env);
    char resolved_exe[1024] = "";
    bool have_exe = posix_resolve_exe_in_path(child_argv[0], path_env, resolved_exe, sizeof resolved_exe);
    char *child_cwd = (desc->cwd && desc->cwd[0]) ? strdup(desc->cwd) : NULL;

    if (!child_envp) {
        posix_free_strv(child_argv);
        free(child_cwd);
        if (in_pipe[0] >= 0) { close(in_pipe[0]); close(in_pipe[1]); }
        close(out_pipe[0]); close(out_pipe[1]);
        if (err_pipe[0] >= 0) { close(err_pipe[0]); close(err_pipe[1]); }
        close(wake_pipe[0]); close(wake_pipe[1]);
        return NULL;
    }

    pid_t pid = fork();
    if (pid < 0) {
        posix_free_strv(child_argv);
        posix_free_strv(child_envp);
        free(child_cwd);
        if (in_pipe[0] >= 0) { close(in_pipe[0]); close(in_pipe[1]); }
        close(out_pipe[0]); close(out_pipe[1]);
        if (err_pipe[0] >= 0) { close(err_pipe[0]); close(err_pipe[1]); }
        close(wake_pipe[0]); close(wake_pipe[1]);
        return NULL;
    }

    if (pid == 0) {
        (void)signal(SIGPIPE, SIG_DFL);
        setpgid(0, 0);
        if (in_pipe[0] >= 0) {
            if (in_pipe[0] != STDIN_FILENO) dup2(in_pipe[0], STDIN_FILENO);
            clear_cloexec(STDIN_FILENO);
            if (in_pipe[0] > STDERR_FILENO) close(in_pipe[0]);
            if (in_pipe[1] > STDERR_FILENO) close(in_pipe[1]);
        } else {
            int devnull = open("/dev/null", O_RDONLY);
            if (devnull >= 0) {
                dup2(devnull, STDIN_FILENO);
                if (devnull > STDERR_FILENO) close(devnull);
            }
        }
        if (out_pipe[1] != STDOUT_FILENO) dup2(out_pipe[1], STDOUT_FILENO);
        clear_cloexec(STDOUT_FILENO);
        if (desc->merge_stderr) {
            dup2(out_pipe[1], STDERR_FILENO);
        } else {
            if (err_pipe[1] != STDERR_FILENO) dup2(err_pipe[1], STDERR_FILENO);
        }
        clear_cloexec(STDERR_FILENO);
        if (out_pipe[0] > STDERR_FILENO) close(out_pipe[0]);
        if (out_pipe[1] > STDERR_FILENO) close(out_pipe[1]);
        if (err_pipe[0] > STDERR_FILENO) close(err_pipe[0]);
        if (err_pipe[1] > STDERR_FILENO) close(err_pipe[1]);
        if (wake_pipe[0] > STDERR_FILENO) close(wake_pipe[0]);
        if (wake_pipe[1] > STDERR_FILENO) close(wake_pipe[1]);

        if (child_cwd && chdir(child_cwd) != 0) {
            _exit(126);
        }
        if (have_exe && resolved_exe[0]) {
            execve(resolved_exe, child_argv, child_envp);
        }
        _exit(127);
    }

    (void)setpgid(pid, pid);
    posix_free_strv(child_argv);
    posix_free_strv(child_envp);
    free(child_cwd);

    if (in_pipe[0] >= 0) close(in_pipe[0]);
    close(out_pipe[1]);
    if (err_pipe[1] >= 0) close(err_pipe[1]);

    mcode_proc *proc = calloc(1, sizeof *proc);
    if (!proc) {
        if (in_pipe[1] >= 0) close(in_pipe[1]);
        close(out_pipe[0]);
        if (err_pipe[0] >= 0) close(err_pipe[0]);
        close(wake_pipe[0]);
        close(wake_pipe[1]);
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        return NULL;
    }
    proc->pid = pid;
    proc->stdin_fd = in_pipe[1];
    proc->stdout_fd = out_pipe[0];
    proc->stderr_fd = err_pipe[0];
    proc->wake_pipe[0] = wake_pipe[0];
    proc->wake_pipe[1] = wake_pipe[1];
    proc->on_bytes = desc->on_bytes;
    proc->on_exit = desc->on_exit;
    proc->user = desc->user;
    proc->running = true;
    mcode_mutex_init(&proc->mu);
    mcode_cond_init(&proc->done_cond);
    mcode_mutex_init(&proc->write_mu);

    if (!mcode_thread_create(&proc->thread, proc_reader_main, proc)) {
        if (proc->stdin_fd >= 0) close(proc->stdin_fd);
        close(proc->stdout_fd);
        if (proc->stderr_fd >= 0) close(proc->stderr_fd);
        close(proc->wake_pipe[0]);
        close(proc->wake_pipe[1]);
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        mcode_mutex_destroy(&proc->write_mu);
        mcode_cond_destroy(&proc->done_cond);
        mcode_mutex_destroy(&proc->mu);
        free(proc);
        return NULL;
    }
    proc->thread_started = true;
    return proc;
}

bool mcode_proc_write(mcode_proc *proc, const char *data, size_t len) {
    if (!proc || !data || len == 0) return false;
    mcode_mutex_lock(&proc->write_mu);
    int fd = proc->stdin_fd;
    if (fd < 0) {
        mcode_mutex_unlock(&proc->write_mu);
        return false;
    }
    const char *p = data;
    size_t rem = len;
    bool ok = true;
    while (rem > 0) {
        mcode_mutex_lock(&proc->mu);
        bool aborted = proc->abort_io;
        mcode_mutex_unlock(&proc->mu);
        if (aborted) {
            ok = false;
            break;
        }
        ssize_t n = write(fd, p, rem);
        if (n > 0) {
            p += (size_t)n;
            rem -= (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
            int pr = poll(&pfd, 1, 25);
            if (pr < 0 && errno != EINTR) {
                ok = false;
                break;
            }
            if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                ok = false;
                break;
            }
        } else {
            ok = false;
            break;
        }
    }
    mcode_mutex_unlock(&proc->write_mu);
    return ok;
}

void mcode_proc_close_stdin(mcode_proc *proc) {
    if (!proc) return;
    mcode_mutex_lock(&proc->write_mu);
    if (proc->stdin_fd >= 0) {
        close(proc->stdin_fd);
        proc->stdin_fd = -1;
    }
    mcode_mutex_unlock(&proc->write_mu);
}

void mcode_proc_stop(mcode_proc *proc) {
    if (!proc) return;
    mcode_mutex_lock(&proc->mu);
    bool running = proc->running;
    proc->stop_requested = true;
    pid_t pid = proc->pid;
    mcode_mutex_unlock(&proc->mu);
    /* Never block on write_mu here; SIGTERM alone requests shutdown. */
    if (running && pid > 0) {
        kill(-pid, SIGTERM);
        kill(pid, SIGTERM);
    }
}

void mcode_proc_kill(mcode_proc *proc) {
    if (!proc) return;
    mcode_mutex_lock(&proc->mu);
    bool running = proc->running;
    proc->stop_requested = true;
    proc->abort_io = true;
    pid_t pid = proc->pid;
    mcode_mutex_unlock(&proc->mu);
    if (running && pid > 0) {
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
    }
    proc_wake(proc);
    mcode_proc_close_stdin(proc);
}

bool mcode_proc_is_running(const mcode_proc *proc) {
    if (!proc) return false;
    mcode_proc *mp = (mcode_proc *)proc;
    mcode_mutex_lock(&mp->mu);
    bool r = mp->running;
    mcode_mutex_unlock(&mp->mu);
    return r;
}

static void proc_wait_exit(mcode_proc *proc, int timeout_ms) {
    if (!proc || timeout_ms <= 0) return;
    mcode_mutex_lock(&proc->mu);
    if (proc->running) {
        (void)mcode_cond_timedwait_ms(&proc->done_cond, &proc->mu, timeout_ms);
    }
    mcode_mutex_unlock(&proc->mu);
}

static void proc_free_resources(mcode_proc *proc) {
    if (!proc) return;
    mcode_proc_close_stdin(proc);
    if (proc->wake_pipe[0] >= 0) close(proc->wake_pipe[0]);
    if (proc->wake_pipe[1] >= 0) close(proc->wake_pipe[1]);
    mcode_mutex_destroy(&proc->write_mu);
    mcode_cond_destroy(&proc->done_cond);
    mcode_mutex_destroy(&proc->mu);
    free(proc);
}

void mcode_proc_destroy_timeout(mcode_proc *proc, int grace_ms) {
    if (!proc) return;
    mcode_mutex_lock(&proc->mu);
    bool running = proc->running;
    bool already_killing = proc->abort_io;
    mcode_mutex_unlock(&proc->mu);
    if (running && !already_killing) {
        if (grace_ms > 0) {
            mcode_proc_stop(proc);
            proc_wait_exit(proc, grace_ms);
        }
        if (mcode_proc_is_running(proc)) {
            mcode_proc_kill(proc);
        }
    }
    if (proc->thread_started) {
        mcode_thread_join(proc->thread);
        proc->thread_started = false;
    }
    proc_free_resources(proc);
}

void mcode_proc_destroy(mcode_proc *proc) {
    mcode_proc_destroy_timeout(proc, 150);
}

int64_t mcode_proc_detach(mcode_proc *proc) {
    if (!proc) return 0;
    mcode_mutex_lock(&proc->mu);
    pid_t pid = proc->running ? proc->pid : -1;
    proc->abort_io = true;
    proc->detached = true;
    mcode_mutex_unlock(&proc->mu);
    proc_wake(proc);
    mcode_proc_close_stdin(proc);
    if (proc->thread_started) {
        mcode_thread_join(proc->thread);
        proc->thread_started = false;
    }
    proc_free_resources(proc);
    return pid > 0 ? (int64_t)pid : 0;
}

bool mcode_proc_launch_detached(const char *const *argv, const char *cwd,
                                char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!argv || !argv[0] || !argv[0][0]) {
        if (err && err_cap > 0) snprintf(err, err_cap, "No command specified.");
        return false;
    }

    char path_env[4096] = "";
    char **envp = posix_build_child_envp(NULL, path_env, sizeof path_env);
    if (!envp) {
        if (err && err_cap > 0) snprintf(err, err_cap, "Out of memory.");
        return false;
    }

    char resolved[MCODE_PATH_MAX] = "";
    if (!posix_resolve_exe_in_path(argv[0], path_env, resolved, sizeof resolved) ||
        !is_executable_file(resolved)) {
        posix_free_strv(envp);
        if (err && err_cap > 0) snprintf(err, err_cap, "Could not find '%s'.", argv[0]);
        return false;
    }

    int err_pipe[2] = { -1, -1 };
    if (pipe(err_pipe) != 0) {
        posix_free_strv(envp);
        if (err && err_cap > 0) snprintf(err, err_cap, "Could not create pipe.");
        return false;
    }
    set_cloexec(err_pipe[0]);
    set_cloexec(err_pipe[1]);

    pid_t pid1 = fork();
    if (pid1 < 0) {
        int e = errno;
        close(err_pipe[0]);
        close(err_pipe[1]);
        posix_free_strv(envp);
        if (err && err_cap > 0) snprintf(err, err_cap, "Could not launch '%s': %s", argv[0], strerror(e));
        return false;
    }
    if (pid1 == 0) {
        close(err_pipe[0]);
        (void)setsid();
        pid_t pid2 = fork();
        if (pid2 < 0) {
            int e = errno;
            ssize_t ignored = write(err_pipe[1], &e, sizeof e);
            (void)ignored;
            _exit(127);
        }
        if (pid2 > 0) {
            _exit(0);
        }
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            (void)dup2(devnull, STDOUT_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        signal(SIGPIPE, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        if (cwd && cwd[0]) {
            (void)chdir(cwd);
        }
        execve(resolved, (char *const *)argv, envp);
        int e = errno;
        ssize_t ignored = write(err_pipe[1], &e, sizeof e);
        (void)ignored;
        _exit(127);
    }

    close(err_pipe[1]);
    int st = 0;
    while (waitpid(pid1, &st, 0) < 0 && errno == EINTR) {}

    int child_err = 0;
    ssize_t n = 0;
    do {
        n = read(err_pipe[0], &child_err, sizeof child_err);
    } while (n < 0 && errno == EINTR);
    close(err_pipe[0]);
    posix_free_strv(envp);

    if (n == (ssize_t)sizeof child_err && child_err != 0) {
        if (err && err_cap > 0) {
            snprintf(err, err_cap, "Failed to launch '%s': %s", argv[0], strerror(child_err));
        }
        return false;
    }
    return true;
}

#endif

#define MCODE_PROC_CAPTURE_DEFAULT_MAX (32u * 1024u * 1024u)

typedef struct {
    mcode_str buf;
    mcode_mutex mu;
    mcode_cond cond;
    bool merge_stderr;
    size_t max_bytes;
    bool done;
    int exit_code;
} capture_ctx;

static void capture_bytes(const char *data, size_t len, bool is_stderr, void *user) {
    capture_ctx *ctx = (capture_ctx *)user;
    if (is_stderr && !ctx->merge_stderr) return;
    mcode_mutex_lock(&ctx->mu);
    if (ctx->max_bytes == 0 || ctx->buf.len < ctx->max_bytes) {
        size_t take = len;
        if (ctx->max_bytes > 0 && take > ctx->max_bytes - ctx->buf.len) {
            take = ctx->max_bytes - ctx->buf.len;
        }
        if (take > 0) mcode_str_append(&ctx->buf, data, take);
    }
    mcode_mutex_unlock(&ctx->mu);
}

static void capture_exit(int exit_code, bool killed, void *user) {
    (void)killed;
    capture_ctx *ctx = (capture_ctx *)user;
    mcode_mutex_lock(&ctx->mu);
    ctx->exit_code = exit_code;
    ctx->done = true;
    mcode_cond_broadcast(&ctx->cond);
    mcode_mutex_unlock(&ctx->mu);
}

static bool proc_run_capture_internal(const char *const *argv, const char *cwd,
                                      const char *const *env,
                                      const void *stdin_data, size_t stdin_len,
                                      bool merge_stderr, size_t max_bytes,
                                      int timeout_ms,
                                      int *out_exit, bool *out_timed_out,
                                      char **out_buf, size_t *out_len) {
    if (out_exit) *out_exit = -1;
    if (out_timed_out) *out_timed_out = false;
    if (out_buf) *out_buf = NULL;
    if (out_len) *out_len = 0;

    capture_ctx ctx;
    mcode_str_init(&ctx.buf);
    mcode_mutex_init(&ctx.mu);
    mcode_cond_init(&ctx.cond);
    ctx.merge_stderr = merge_stderr;
    ctx.max_bytes = max_bytes > 0 ? max_bytes : MCODE_PROC_CAPTURE_DEFAULT_MAX;
    ctx.done = false;
    ctx.exit_code = -1;

    bool use_stdin = (stdin_data != NULL);
    mcode_proc *proc = mcode_proc_spawn(&(mcode_proc_desc){
        .argv = argv,
        .cwd = cwd,
        .env = env,
        .merge_stderr = merge_stderr,
        .open_stdin = use_stdin,
        .on_bytes = capture_bytes,
        .on_exit = capture_exit,
        .user = &ctx,
    });
    if (!proc) {
        mcode_cond_destroy(&ctx.cond);
        mcode_mutex_destroy(&ctx.mu);
        mcode_str_free(&ctx.buf);
        return false;
    }

    bool write_ok = true;
    if (use_stdin) {
        if (stdin_len > 0) {
            write_ok = mcode_proc_write(proc, (const char *)stdin_data, stdin_len);
        }
        mcode_proc_close_stdin(proc);
    }

    bool timed_out = false;
    mcode_mutex_lock(&ctx.mu);
    if (timeout_ms > 0) {
        double deadline = mcode_now_mono() + (double)timeout_ms * 1e-3;
        while (!ctx.done) {
            double rem_s = deadline - mcode_now_mono();
            if (rem_s <= 0.0) {
                timed_out = true;
                break;
            }
            int wait_ms = (int)(rem_s * 1000.0);
            if (wait_ms < 1) wait_ms = 1;
            (void)mcode_cond_timedwait_ms(&ctx.cond, &ctx.mu, wait_ms);
        }
    } else {
        while (!ctx.done) {
            (void)mcode_cond_timedwait_ms(&ctx.cond, &ctx.mu, -1);
        }
    }
    mcode_mutex_unlock(&ctx.mu);

    mcode_proc_destroy(proc);
    mcode_cond_destroy(&ctx.cond);
    mcode_mutex_destroy(&ctx.mu);

    if (out_timed_out) *out_timed_out = timed_out;
    if (out_exit) *out_exit = timed_out ? -1 : ctx.exit_code;
    if (out_buf) {
        *out_buf = ctx.buf.data ? ctx.buf.data : strdup("");
        ctx.buf.data = NULL;
    } else {
        mcode_str_free(&ctx.buf);
    }
    if (out_len) *out_len = ctx.buf.len;
    return write_ok && !timed_out;
}

bool mcode_proc_run_capture_env(const char *const *argv, const char *cwd,
                                const char *const *env, bool merge_stderr,
                                int *out_exit, char **out_buf, size_t *out_len) {
    return proc_run_capture_internal(argv, cwd, env, NULL, 0, merge_stderr, 0, 0,
                                     out_exit, NULL, out_buf, out_len);
}

bool mcode_proc_run_capture(const char *const *argv, const char *cwd,
                            bool merge_stderr, int *out_exit,
                            char **out_buf, size_t *out_len) {
    return proc_run_capture_internal(argv, cwd, NULL, NULL, 0, merge_stderr, 0, 0,
                                     out_exit, NULL, out_buf, out_len);
}

bool mcode_proc_run_capture_limit(const char *const *argv, const char *cwd,
                                  bool merge_stderr, size_t max_bytes,
                                  int *out_exit, char **out_buf, size_t *out_len) {
    return proc_run_capture_internal(argv, cwd, NULL, NULL, 0, merge_stderr, max_bytes, 0,
                                     out_exit, NULL, out_buf, out_len);
}

bool mcode_proc_run_capture_stdin(const char *const *argv, const char *cwd,
                                  const void *stdin_data, size_t stdin_len,
                                  bool merge_stderr, int timeout_ms,
                                  int *out_exit, bool *out_timed_out,
                                  char **out_buf, size_t *out_len) {
    return proc_run_capture_internal(argv, cwd, NULL, stdin_data, stdin_len, merge_stderr, 0,
                                     timeout_ms, out_exit, out_timed_out, out_buf, out_len);
}

bool mcode_default_terminal_shell(char *out, size_t cap) {
    if (out && cap > 0) out[0] = '\0';
#ifdef _WIN32
    char tmp[MCODE_PATH_MAX];
    char *dst = (out && cap > 0) ? out : tmp;
    size_t dcap = (out && cap > 0) ? cap : sizeof tmp;
    if (mcode_find_executable("pwsh.exe", dst, dcap)) return true;
    const char *pf = getenv("ProgramFiles");
    if (pf && pf[0]) {
        char cand[MCODE_PATH_MAX];
        snprintf(cand, sizeof cand, "%s\\PowerShell\\7\\pwsh.exe", pf);
        if (mcode_find_executable(cand, dst, dcap)) return true;
    }
    if (mcode_find_executable("powershell.exe", dst, dcap)) return true;
    const char *sysroot = getenv("SystemRoot");
    if (sysroot && sysroot[0]) {
        char cand[MCODE_PATH_MAX];
        snprintf(cand, sizeof cand, "%s\\System32\\WindowsPowerShell\\v1.0\\powershell.exe", sysroot);
        if (mcode_find_executable(cand, dst, dcap)) return true;
    }
#endif
    return false;
}
