#include "platform.h"
#include "updater.h"

#include <stdio.h>
#include <string.h>
#ifdef __APPLE__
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
