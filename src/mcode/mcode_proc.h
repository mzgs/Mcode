#ifndef MCODE_PROC_H
#define MCODE_PROC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct mcode_proc mcode_proc;

typedef void (*mcode_proc_bytes_fn)(const char *data, size_t len, bool is_stderr, void *user);
typedef void (*mcode_proc_exit_fn)(int exit_code, bool killed, void *user);

typedef struct {
    const char *const *argv;   /* NULL-terminated argument vector */
    const char *cwd;           /* Optional working directory */
    const char *const *env;    /* Optional NULL-terminated "KEY=VALUE" overrides */
    bool merge_stderr;         /* Redirect stderr to stdout pipe */
    bool open_stdin;           /* Keep a writable stdin pipe open instead of /dev/null */
    mcode_proc_bytes_fn on_bytes;
    mcode_proc_exit_fn on_exit;
    void *user;
} mcode_proc_desc;

/* Spawn an asynchronous subprocess. Callbacks fire on a reader thread. */
mcode_proc *mcode_proc_spawn(const mcode_proc_desc *desc);

/* Write bytes to the subprocess's stdin (requires open_stdin=true). Thread-safe. */
bool mcode_proc_write(mcode_proc *proc, const char *data, size_t len);

/* Close the subprocess's stdin pipe (signals EOF). Thread-safe. */
void mcode_proc_close_stdin(mcode_proc *proc);

/* Request termination (SIGTERM to process group). */
void mcode_proc_stop(mcode_proc *proc);

/* Immediately force-terminate (SIGKILL to process group) and abort reader I/O. */
void mcode_proc_kill(mcode_proc *proc);

/* True while the process has not yet finished its exit callback. */
bool mcode_proc_is_running(const mcode_proc *proc);

/* Wait for reader thread to finish and release resources. */
void mcode_proc_destroy(mcode_proc *proc);

/* Destroy with an explicit graceful-SIGTERM wait budget in ms (0 = immediate SIGKILL). */
void mcode_proc_destroy_timeout(mcode_proc *proc, int grace_ms);

#ifndef _WIN32
/* Stop monitoring a subprocess without killing or waiting for it, freeing proc.
 * Returns the OS PID (> 0) if the child was still running when detached, else 0. */
int64_t mcode_proc_detach(mcode_proc *proc);
#endif

/* Run a command synchronously and capture stdout (and optionally stderr) with optional env overrides.
 * Returns true if the process ran; *out_exit receives exit code.
 * Caller frees *out_buf (if non-NULL). */
bool mcode_proc_run_capture_env(const char *const *argv, const char *cwd,
                                const char *const *env, bool merge_stderr,
                                int *out_exit, char **out_buf, size_t *out_len);
bool mcode_proc_run_capture(const char *const *argv, const char *cwd,
                            bool merge_stderr, int *out_exit,
                            char **out_buf, size_t *out_len);
/* Same as mcode_proc_run_capture, capping buffered bytes at max_bytes (0 = default 32 MiB). */
bool mcode_proc_run_capture_limit(const char *const *argv, const char *cwd,
                                  bool merge_stderr, size_t max_bytes,
                                  int *out_exit, char **out_buf, size_t *out_len);
/* Run a command synchronously with optional stdin bytes and timeout_ms (<= 0 = wait indefinitely).
 * Returns true if the process ran to completion before timeout (check *out_exit for exit status);
 * returns false on spawn/write failure or timeout (*out_timed_out = true).
 * Caller frees *out_buf (if non-NULL). */
bool mcode_proc_run_capture_stdin(const char *const *argv, const char *cwd,
                                  const void *stdin_data, size_t stdin_len,
                                  bool merge_stderr, int timeout_ms,
                                  int *out_exit, bool *out_timed_out,
                                  char **out_buf, size_t *out_len);

/* Resolve an executable name or path (checks explicit path, PATH, ~/.local/bin, /opt/homebrew/bin, /usr/local/bin).
 * Returns true if executable was found and writes its resolved path to out. */
bool mcode_find_executable(const char *name_or_path, char *out, size_t cap);

/* Resolve the preferred interactive terminal shell on Windows (pwsh.exe -> powershell.exe).
 * Returns true and writes the path to out on Windows when PowerShell is available;
 * returns false on POSIX or when neither PowerShell binary is found (caller keeps default). */
bool mcode_default_terminal_shell(char *out, size_t cap);

/* Launch a detached child process (e.g. an external editor) without waiting for it to exit.
 * Returns true if the executable started cleanly; otherwise writes an error message to err. */
bool mcode_proc_launch_detached(const char *const *argv, const char *cwd,
                                char *err, size_t err_cap);

#endif
