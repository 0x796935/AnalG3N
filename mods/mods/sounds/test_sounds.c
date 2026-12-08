/* Host test for the pure decision logic in sounds.c. */
#define ODJI_SOUNDS_TEST 1
#include "sounds.c"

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
    CHECK(snd_parse_mode("off\n") == SND_OFF);
    CHECK(snd_parse_mode(" UI \n") == SND_UI);
    CHECK(snd_parse_mode("all") == SND_ALL);
    CHECK(snd_parse_mode("0") == SND_OFF);
    CHECK(snd_parse_mode("1") == SND_UI);
    CHECK(snd_parse_mode("2") == SND_ALL);
    CHECK(snd_parse_mode("") == SND_OFF);
    CHECK(snd_parse_mode(NULL) == SND_OFF);
    CHECK(snd_parse_mode("garbage") == SND_OFF);

    CHECK(snd_is_ui_sound("2-ButtonAndSelectBox.wav") == 1);
    CHECK(snd_is_ui_sound("/system/etc/audio/3-Selector.wav") == 1);
    CHECK(snd_is_ui_sound("17-SubMenu.wav") == 1);
    CHECK(snd_is_ui_sound("18-LowBattery.wav") == 0);
    CHECK(snd_is_ui_sound("") == 0);
    CHECK(snd_is_ui_sound(NULL) == 0);

    CHECK(snd_mute_sink(SND_OFF, 0) == 0);
    CHECK(snd_mute_sink(SND_OFF, 1) == 0);
    CHECK(snd_mute_sink(SND_UI, 0) == 1);
    CHECK(snd_mute_sink(SND_UI, 1) == 0);
    CHECK(snd_mute_sink(SND_ALL, 0) == 1);
    CHECK(snd_mute_sink(SND_ALL, 1) == 1);

    CHECK(snd_mute_named(SND_OFF, "4-Back.wav") == 0);
    CHECK(snd_mute_named(SND_UI, "4-Back.wav") == 1);
    CHECK(snd_mute_named(SND_UI, "18-LowBattery.wav") == 0);
    CHECK(snd_mute_named(SND_ALL, "18-LowBattery.wav") == 1);

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("sounds: all checks passed\n");
    return 0;
}
