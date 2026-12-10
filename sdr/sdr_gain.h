#ifndef SDR_GAIN_H
#define SDR_GAIN_H

/* Command and persisted GUI gain use the same scale: 0=AUTO, 1..10=fixed.
 * Raw RFIC indices remain available explicitly as "index N". */
static int sdr_gain_word(const char *s, const char *word)
{
    while (*word && *s == *word) { s++; word++; }
    return !*word && (!*s || *s == ' ' || *s == '\r' || *s == '\n');
}

static int sdr_gain_number(const char *s, int max, int *out)
{
    int v = 0;
    if (*s < '0' || *s > '9') return 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s++ - '0');
        if (v > max) return 0;
    }
    while (*s == ' ' || *s == '\r' || *s == '\n') s++;
    if (*s) return 0;
    *out = v;
    return 1;
}

/* -1 means automatic gain; nonnegative values are hardware indices. */
static int sdr_gain_parse(const char *value, int *index)
{
    int level;
    if (sdr_gain_word(value, "auto")) *index = -1;
    else if (sdr_gain_word(value, "low")) *index = 4;
    else if (sdr_gain_word(value, "med")) *index = 6;
    else if (sdr_gain_word(value, "high")) *index = 12;
    else if (sdr_gain_word(value, "max") || sdr_gain_word(value, "boost")) *index = 13;
    else if (value[0] == 'i' && value[1] == 'n' && value[2] == 'd' &&
             value[3] == 'e' && value[4] == 'x' && value[5] == ' ') {
        return sdr_gain_number(value + 6, 13, index);
    } else if (sdr_gain_number(value, 10, &level)) {
        *index = level ? (level * 13 + 5) / 10 : -1;
    } else return 0;
    return 1;
}

#endif
