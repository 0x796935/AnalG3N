/* Host test for the pure path-mapping logic in background.c. */
#define ODJI_BG_TEST 1
#include "background.c"

#include <stdio.h>

static int failures;

#define CHECK(cond)                                                      \
    do {                                                                 \
        if (!(cond)) {                                                   \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
            failures++;                                                  \
        }                                                                \
    } while (0)

int main(void)
{
    char out[256];
    const char *conf =
        "# test\n"
        "home=/data/local/tmp/odji/bg/aurora.jpg\n"
        "idle=/data/local/tmp/odji/bg/idle-aurora.jpg\n"
        "idle2=/data/local/tmp/odji/bg/idle-two.jpg\n";

    CHECK(bg_find_key(conf, "home", out, sizeof out) == 1);
    CHECK(!strcmp(out, "/data/local/tmp/odji/bg/aurora.jpg"));
    CHECK(bg_has_key(conf, "idle") == 1);
    CHECK(bg_has_key(conf, "idle2") == 1);
    CHECK(bg_has_key(conf, "idle3") == 0);
    CHECK(bg_has_key("not_home=/x\n", "home") == 0);

    CHECK(bg_redirect("/system/etc/extern_bitmap/background_disconnect_bright.jpg",
                      conf, out, sizeof out) == 1);
    CHECK(!strcmp(out, "/data/local/tmp/odji/bg/aurora.jpg"));

    CHECK(bg_redirect("/system/etc/extern_bitmap/background_disconnect.jpg",
                      conf, out, sizeof out) == 1);

    /* screenprotector_1 has no idle1 key -> falls back to idle */
    CHECK(bg_redirect("/system/etc/extern_bitmap/screenprotector_1.jpg",
                      conf, out, sizeof out) == 1);
    CHECK(!strcmp(out, "/data/local/tmp/odji/bg/idle-aurora.jpg"));

    /* slot 2 has its own key */
    CHECK(bg_redirect("/system/etc/extern_bitmap/screenprotector_2.jpg",
                      conf, out, sizeof out) == 1);
    CHECK(!strcmp(out, "/data/local/tmp/odji/bg/idle-two.jpg"));

    /* explicit stock disables the redirect */
    CHECK(bg_redirect("/system/etc/extern_bitmap/background_disconnect_bright.jpg",
                      "home=stock\n", out, sizeof out) == 0);
    CHECK(bg_redirect("/system/etc/extern_bitmap/background_disconnect_bright.jpg",
                      "home=\n", out, sizeof out) == 0);

    /* unknown and relative paths are left alone */
    CHECK(bg_redirect("/system/etc/extern_bitmap/flight_tutorial_background.jpg",
                      conf, out, sizeof out) == 0);
    CHECK(bg_redirect("background_disconnect_bright.jpg", conf, out,
                      sizeof out) == 0);

    /* a too-small output buffer must not truncate */
    char small[8];
    CHECK(bg_redirect("/system/etc/extern_bitmap/background_disconnect_bright.jpg",
                      conf, small, sizeof small) == 0);

    /* trailing blanks in the value are trimmed */
    CHECK(bg_find_key("home=/x.jpg  \n", "home", out, sizeof out) == 1);
    CHECK(!strcmp(out, "/x.jpg"));

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("background: all checks passed\n");
    return 0;
}
