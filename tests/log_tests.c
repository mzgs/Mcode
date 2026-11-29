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

    (void)remove(path);
    (void)remove(rot);

    if (g_failures > 0) {
        fprintf(stderr, "log_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("log_tests: all passed\n");
    return 0;
}
