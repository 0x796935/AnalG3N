#include <assert.h>
#include <stdio.h>
#include "sdr_gain.h"

int main(void)
{
    int idx = 99, prev = -1;
    assert(sdr_gain_parse("0", &idx) && idx == -1);
    assert(sdr_gain_parse("auto", &idx) && idx == -1);
    for (int level = 1; level <= 10; level++) {
        char value[8];
        snprintf(value, sizeof(value), "%d", level);
        assert(sdr_gain_parse(value, &idx) && idx > prev && idx <= 13);
        prev = idx;
    }
    assert(idx == 13);
    assert(sdr_gain_parse("low", &idx) && idx == 4);
    assert(sdr_gain_parse("med", &idx) && idx == 6);
    assert(sdr_gain_parse("high", &idx) && idx == 12);
    assert(sdr_gain_parse("index 0", &idx) && idx == 0);
    assert(sdr_gain_parse("index 13", &idx) && idx == 13);
    assert(!sdr_gain_parse("index 14", &idx));
    assert(!sdr_gain_parse("11", &idx));
    assert(!sdr_gain_parse("-1", &idx));
    assert(!sdr_gain_parse("oops", &idx));
    assert(!sdr_gain_parse("1oops", &idx));
    puts("SDR GUI gain contract: PASS");
    return 0;
}
