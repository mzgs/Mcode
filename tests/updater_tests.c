#include "platform.h"
#include "updater.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/stat.h>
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
    CHECK(app_updater_valid_repo("mzgs/Mcode"));
    CHECK(!app_updater_valid_repo(""));
    CHECK(!app_updater_valid_repo("only-owner"));
    CHECK(!app_updater_valid_repo("a/b/c"));

    char tag[64] = "";
    CHECK(app_updater_extract_release_tag(
        "https://github.com/mzgs/Mcode/releases/tag/v1.2.3", tag, sizeof tag));
    CHECK(strcmp(tag, "v1.2.3") == 0);
    CHECK(!app_updater_extract_release_tag("https://github.com/mzgs/Mcode", tag, sizeof tag));
    /* Reject non-GitHub, non-HTTPS, and traversal tags */
    CHECK(!app_updater_extract_release_tag(
        "http://github.com/mzgs/Mcode/releases/tag/v1.2.3", tag, sizeof tag));
    CHECK(!app_updater_extract_release_tag(
        "https://evil.example/mzgs/Mcode/releases/tag/v1.2.3", tag, sizeof tag));
    CHECK(!app_updater_extract_release_tag(
        "file:///mzgs/Mcode/releases/tag/v1.2.3", tag, sizeof tag));
    CHECK(!app_updater_extract_release_tag(
        "https://github.com/mzgs/Mcode/releases/tag/../v1.2.3", tag, sizeof tag));

    CHECK(app_updater_compare_versions("1.2.4", "1.2.3") == 1);
    CHECK(app_updater_compare_versions("v1.2.3", "1.2.3") == 0);
    CHECK(app_updater_compare_versions("1.2.2", "1.2.3") == -1);
    CHECK(app_updater_compare_versions("2.0.0", "1.9.9") == 1);
    CHECK(app_updater_compare_versions("1.2.3", "1.2.3-rc.1") == 1);
    CHECK(app_updater_compare_versions("1.2.3-beta.2", "1.2.3-alpha.1") == 1);

    CHECK(app_updater_check_due(0, 100000));
    CHECK(!app_updater_check_due(100000, 100000 + 3600));
    CHECK(app_updater_check_due(100000, 100000 + APP_UPDATE_CHECK_INTERVAL_SEC + 1));

    /* Win32 CommandLineToArgvW argument quoting */
    {
        char quoted[512] = "";
        char *plain[] = { "--serve", "--relay", "1.2.3.4:7420", "--quiet" };
        CHECK(app_updater_quote_win32_args(4, plain, quoted, sizeof quoted));
        CHECK(strcmp(quoted, "--serve --relay 1.2.3.4:7420 --quiet") == 0);

        char *tricky[] = {
            "--name", "my pc",
            "--key-file", "C:\\Users\\my name\\dir\\",
            "", "a\"b\\\""
        };
        CHECK(app_updater_quote_win32_args(6, tricky, quoted, sizeof quoted));
        CHECK(strcmp(quoted,
                     "--name \"my pc\" --key-file \"C:\\Users\\my name\\dir\\\\\" \"\" \"a\\\"b\\\\\\\"\"") == 0);

        char tiny[8] = "";
        CHECK(!app_updater_quote_win32_args(4, plain, tiny, sizeof tiny));
        CHECK(tiny[0] == '\0');
    }

#ifndef _WIN32
    /* POSIX relaunch executable resolution and execv argument preservation */
    {
        char tmp_dir[] = "/tmp/mcode-upd-test-XXXXXX";
        CHECK(mkdtemp(tmp_dir) != NULL);

        char script[512], out_file[512], resolved[4096];
        snprintf(script, sizeof script, "%s/echo_args.sh", tmp_dir);
        snprintf(out_file, sizeof out_file, "%s/out.txt", tmp_dir);

        FILE *sf = fopen(script, "wb");
        CHECK(sf != NULL);
        if (sf) {
            fprintf(sf, "#!/bin/sh\nprintf '%%s|%%s|%%s' \"$1\" \"$2\" \"$3\" > \"%s\"\n", out_file);
            fclose(sf);
            CHECK(chmod(script, 0755) == 0);
        }

        CHECK(app_updater_resolve_relaunch_exe(script, resolved, sizeof resolved));
        CHECK(strcmp(resolved, script) == 0);
        CHECK(!app_updater_resolve_relaunch_exe(tmp_dir, resolved, sizeof resolved));

#ifdef __APPLE__
        /* Verify macOS .app bundle CFBundleExecutable resolution (including trailing slash & traversal rejection). */
        char app_dir[512], contents_dir[512], macos_dir[512], plist_path[512], bin_path[512];
        snprintf(app_dir, sizeof app_dir, "%s/Fake.app", tmp_dir);
        snprintf(contents_dir, sizeof contents_dir, "%s/Contents", app_dir);
        snprintf(macos_dir, sizeof macos_dir, "%s/MacOS", contents_dir);
        snprintf(plist_path, sizeof plist_path, "%s/Info.plist", contents_dir);
        snprintf(bin_path, sizeof bin_path, "%s/FakeBin", macos_dir);
        CHECK(mkdir(app_dir, 0755) == 0);
        CHECK(mkdir(contents_dir, 0755) == 0);
        CHECK(mkdir(macos_dir, 0755) == 0);
        FILE *pf = fopen(plist_path, "wb");
        CHECK(pf != NULL);
        if (pf) {
            fprintf(pf,
                    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                    "<plist version=\"1.0\"><dict>"
                    "<key>CFBundleExecutable</key><string>FakeBin</string>"
                    "</dict></plist>\n");
            fclose(pf);
        }
        FILE *bf = fopen(bin_path, "wb");
        CHECK(bf != NULL);
        if (bf) {
            fprintf(bf, "#!/bin/sh\nexit 0\n");
            fclose(bf);
            CHECK(chmod(bin_path, 0755) == 0);
        }
        CHECK(app_updater_resolve_relaunch_exe(app_dir, resolved, sizeof resolved));
        CHECK(strcmp(resolved, bin_path) == 0);
        char app_slash[520];
        snprintf(app_slash, sizeof app_slash, "%s/", app_dir);
        CHECK(app_updater_resolve_relaunch_exe(app_slash, resolved, sizeof resolved));
        CHECK(strcmp(resolved, bin_path) == 0);

        pf = fopen(plist_path, "wb");
        if (pf) {
            fprintf(pf,
                    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                    "<plist version=\"1.0\"><dict>"
                    "<key>CFBundleExecutable</key><string>../evil</string>"
                    "</dict></plist>\n");
            fclose(pf);
        }
        CHECK(!app_updater_resolve_relaunch_exe(app_dir, resolved, sizeof resolved));
        unlink(bin_path);
        unlink(plist_path);
        rmdir(macos_dir);
        rmdir(contents_dir);
        rmdir(app_dir);
#endif

        pid_t pid = fork();
        CHECK(pid >= 0);
        if (pid == 0) {
            char *args[] = { "old-argv0", "--serve", "--name", "hello world" };
            (void)app_updater_relaunch_argv(script, 4, args);
            _exit(99);
        } else if (pid > 0) {
            int st = 0;
            CHECK(waitpid(pid, &st, 0) == pid);
            CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
            FILE *of = fopen(out_file, "rb");
            CHECK(of != NULL);
            if (of) {
                char buf[128] = "";
                size_t n = fread(buf, 1, sizeof buf - 1, of);
                fclose(of);
                buf[n] = '\0';
                CHECK(strcmp(buf, "--serve|--name|hello world") == 0);
            }
        }
        unlink(out_file);
        unlink(script);
        rmdir(tmp_dir);
    }
#endif

#ifdef __APPLE__
    {
        const char *app_a = "/System/Applications/Calculator.app";
        const char *app_b = "/System/Applications/TextEdit.app";
        if (access(app_a, F_OK) == 0 && access(app_b, F_OK) == 0) {
            bool has_cert = false;
            char err[256] = "";
            CHECK(macos_updater_verify_bundle_signature(app_a, app_a, &has_cert,
                                                        NULL, NULL, err, sizeof err));
            CHECK(has_cert);
            CHECK(err[0] == '\0');

            has_cert = false;
            err[0] = '\0';
            CHECK(!macos_updater_verify_bundle_signature(app_a, app_b, &has_cert,
                                                         NULL, NULL, err, sizeof err));
            CHECK(has_cert);
            CHECK(strstr(err, "code signature verification") != NULL);
        }
    }
#endif

    if (g_failures > 0) {
        fprintf(stderr, "updater_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("updater_tests: all passed\n");
    return 0;
}
