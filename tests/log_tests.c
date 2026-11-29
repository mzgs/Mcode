#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

static int g_failures = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

int main(void) {
    const char *tmp = getenv("TMPDIR");
#ifdef _WIN32
    if (!tmp || !tmp[0]) tmp = getenv("TEMP");
    if (!tmp || !tmp[0]) tmp = ".";
#else
    if (!tmp || !tmp[0]) tmp = "/tmp";
#endif
    char path[1024];
    char rot[1040];
    snprintf(path, sizeof path, "%s/mcode-log-test-%d.log", tmp, (int)getpid());
    snprintf(rot, sizeof rot, "%s.1", path);
    (void)remove(path);
    (void)remove(rot);

    CHECK(app_log_init(path, 512));
    char copied[1024] = "";
    CHECK(app_log_copy_path(copied, sizeof copied));
    CHECK(strcmp(copied, path) == 0);

    app_log_set_level(APP_LOG_DEBUG);
    CHECK(app_log_get_level() == APP_LOG_DEBUG);

    for (int i = 0; i < 40; ++i) {
        app_log_info("log line %d padding padding padding padding", i);
    }
    app_log_shutdown();

    /* Rotation backup .1 should exist after exceeding 512 bytes */
    FILE *f1 = fopen(rot, "rb");
    CHECK(f1 != NULL);
    if (f1) fclose(f1);

    /* Level filtering: INFO filtered out when threshold is WARN */
    (void)remove(path);
    (void)remove(rot);
    CHECK(app_log_init(path, 65536));
    app_log_set_level(APP_LOG_WARN);
    app_log_info("filtered_info_marker");
    app_log_warn("visible_warn_marker");
    app_log_shutdown();
    {
        FILE *f = fopen(path, "rb");
        CHECK(f != NULL);
        if (f) {
            char buf[2048] = "";
            size_t n = fread(buf, 1, sizeof buf - 1, f);
            buf[n] = '\0';
            fclose(f);
            CHECK(strstr(buf, "filtered_info_marker") == NULL);
            CHECK(strstr(buf, "visible_warn_marker") != NULL);
        }
    }

#ifndef _WIN32
    /* Crash handler writes async-signal-safe FATAL + hex backtrace without deadlocking */
    {
        char cpath[1024];
        snprintf(cpath, sizeof cpath, "%s/mcode-crash-test-%d.log", tmp, (int)getpid());
        (void)remove(cpath);
        pid_t pid = fork();
        if (pid == 0) {
            app_log_init(cpath, 65536);
            app_log_install_crash_handler();
            raise(SIGABRT);
            _exit(0);
        }
        CHECK(pid > 0);
        if (pid > 0) {
            int st = 0;
            CHECK(waitpid(pid, &st, 0) == pid);
            CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT);
            FILE *cf = fopen(cpath, "rb");
            CHECK(cf != NULL);
            if (cf) {
                char buf[4096] = "";
                size_t n = fread(buf, 1, sizeof buf - 1, cf);
                buf[n] = '\0';
                fclose(cf);
                CHECK(strstr(buf, "[FATAL] Crash in") != NULL);
                CHECK(strstr(buf, "SIGABRT") != NULL);
                CHECK(strstr(buf, "0x") != NULL);
            }
        }
        (void)remove(cpath);
    }
#endif

    (void)remove(path);
    (void)remove(rot);

    if (g_failures > 0) {
        fprintf(stderr, "log_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("log_tests: all passed\n");
    return 0;
}
