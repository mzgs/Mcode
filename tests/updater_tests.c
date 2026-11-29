#include "updater.h"

#include <stdio.h>
#include <string.h>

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

    if (g_failures > 0) {
        fprintf(stderr, "updater_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("updater_tests: all passed\n");
    return 0;
}
