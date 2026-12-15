#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mcode_crypto.h"
#include "mcode_net.h"
#include "mcode_relay.h"
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
static void sleep_ms(int ms) { Sleep((DWORD)ms); }
#else
#include <time.h>
static void sleep_ms(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
#endif

static volatile sig_atomic_t g_stop = 0;

static void handle_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static bool read_key_file(const char *path, char *out, size_t cap) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t n = fread(out, 1, cap - 1, f);
    fclose(f);
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ' || out[n - 1] == '\t')) {
        out[--n] = '\0';
    }
    return n > 0;
}

static void print_usage(void) {
    fprintf(stderr,
            "Usage: mcode-relay [options]\n"
            "  --bind <host:port>   Bind address (default: 0.0.0.0:7420)\n"
            "  --key <auth-key>     Shared auth key (or MCODE_RELAY_KEY env)\n"
            "  --key-file <path>    Read shared auth key from file\n"
            "  --gen-key            Generate and print a new auth key, then exit\n"
            "  --quiet              Disable connection logs\n"
            "  --help               Show this help\n");
}

int main(int argc, char **argv) {
    const char *bind_arg = "0.0.0.0:7420";
    const char *key_arg = NULL;
    const char *key_file = NULL;
    bool gen_key = false;
    bool verbose = true;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--gen-key") == 0) {
            gen_key = true;
        } else if (strcmp(argv[i], "--quiet") == 0) {
            verbose = false;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage();
            return 0;
        } else if (strcmp(argv[i], "--bind") == 0 && i + 1 < argc) {
            bind_arg = argv[++i];
        } else if (strcmp(argv[i], "--key") == 0 && i + 1 < argc) {
            key_arg = argv[++i];
        } else if (strcmp(argv[i], "--key-file") == 0 && i + 1 < argc) {
            key_file = argv[++i];
        } else {
            fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            print_usage();
            return 2;
        }
    }

    if (gen_key) {
        char key[MCODE_RELAY_KEY_STR_LEN + 1];
        if (!mcode_relay_gen_key(key, sizeof key)) {
            fprintf(stderr, "Failed to generate key.\n");
            return 1;
        }
        printf("%s\n", key);
        return 0;
    }

    char key[256] = "";
    if (key_arg && key_arg[0]) {
        snprintf(key, sizeof key, "%s", key_arg);
    } else if (key_file && key_file[0]) {
        if (!read_key_file(key_file, key, sizeof key)) {
            fprintf(stderr, "Failed to read key file: %s\n", key_file);
            return 1;
        }
    } else if (getenv("MCODE_RELAY_KEY") && getenv("MCODE_RELAY_KEY")[0]) {
        snprintf(key, sizeof key, "%s", getenv("MCODE_RELAY_KEY"));
    } else {
        fprintf(stderr, "Error: auth key required (--key, --key-file, or MCODE_RELAY_KEY).\n");
        return 2;
    }

    char host[256] = "";
    int port = MCODE_RELAY_DEFAULT_PORT;
    if (!mcode_net_parse_addr(bind_arg, host, sizeof host, &port)) {
        fprintf(stderr, "Invalid --bind address: %s\n", bind_arg);
        return 2;
    }

    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);

    int actual_port = port;
    char err[256] = "";
    mcode_relay *relay = mcode_relay_start(host, port, key, verbose, &actual_port, err, sizeof err);
    if (!relay) {
        fprintf(stderr, "mcode-relay failed to start: %s\n", err[0] ? err : "unknown error");
        return 1;
    }

    fprintf(stderr, "[mcode-relay] listening on %s:%d\n", host, actual_port);
    fflush(stderr);

    while (!g_stop) {
        sleep_ms(100);
    }

    fprintf(stderr, "[mcode-relay] shutting down...\n");
    mcode_relay_stop(relay);
    return 0;
}
