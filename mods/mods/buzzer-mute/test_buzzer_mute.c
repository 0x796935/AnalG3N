#include <assert.h>
#include <stdio.h>
#define ODJI_BUZZER_TEST 1
#include "buzzer_mute.c"
int main(void) {
    unsigned long n = 0;
    assert(bm_block(&n) == 1 && n == 1);
    assert(bm_block(&n) == 1 && n == 2);
    assert(bm_mode_from_env(NULL) == 1);
    assert(bm_mode_from_env("") == 1);
    assert(bm_mode_from_env("all") == 1);
    assert(bm_mode_from_env("gs") == 0);
    assert(bm_mode_from_env("minimal") == 0);
    printf("test_buzzer_mute: OK (block + hook mode)\n");
    return 0;
}
