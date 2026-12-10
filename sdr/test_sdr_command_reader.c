/* Exercise the production journal reader using an in-memory seekable file. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef long long s64;
static char journal[100000];
static size_t journal_size, file_pos;
static s64 sys_lseek(int fd, s64 off, int whence)
{
    (void)fd;
    file_pos = (size_t)(whence == SEEK_END ? (s64)journal_size + off : off);
    return (s64)file_pos;
}
static s64 sys_read(int fd, void *buf, size_t cap)
{
    (void)fd;
    size_t n = journal_size - file_pos;
    if (n > cap) n = cap;
    memcpy(buf, journal + file_pos, n);
    file_pos += n;
    return (s64)n;
}

#include "sdr_command_reader.h"

static void append(const char *text)
{
    size_t n = strlen(text);
    assert(journal_size + n < sizeof journal);
    memcpy(journal + journal_size, text, n);
    journal_size += n;
}

int main(void)
{
    char buf[64];
    sdr_cmd_cursor cursor = {0, 0};

    /* Startup must skip ALL history, even well past the old 16 KiB limit. */
    for (int i = 0; i < 2000; i++) append("search common\n");
    sdr_cmd_tail(0, &cursor);
    assert(cursor.offset == (s64)journal_size && cursor.offset > 16384);
    assert(sdr_cmd_read(0, &cursor, buf, sizeof buf) == 0);
    append("set-mode digital\n");
    assert(sdr_cmd_read(0, &cursor, buf, sizeof buf) == 17);
    assert(strcmp(buf, "set-mode digital\n") == 0);
    assert(sdr_cmd_read(0, &cursor, buf, sizeof buf) == 0);

    /* Partial appends may not execute or disappear before their newline. */
    append("set-mode digi");
    s64 before = cursor.offset;
    assert(sdr_cmd_read(0, &cursor, buf, sizeof buf) == 0);
    assert(cursor.offset == before);
    append("tal\n");
    assert(sdr_cmd_read(0, &cursor, buf, sizeof buf) == 17);
    assert(sdr_cmd_has_digital(buf));

    /* Complete lines at a read boundary execute once; the remainder waits. */
    append("123456789012345678901234567890123456789012345678901234567890\n");
    append("set-mode digital\n");
    assert(sdr_cmd_read(0, &cursor, buf, sizeof buf) == 61);
    assert(!sdr_cmd_has_digital(buf));
    assert(sdr_cmd_read(0, &cursor, buf, sizeof buf) == 17);
    assert(sdr_cmd_has_digital(buf));

    /* Scan lookahead uses a copy, leaving the actual command queue intact. */
    append("search all\nset-mode digital\n");
    sdr_cmd_cursor lookahead = cursor;
    assert(sdr_cmd_read(0, &lookahead, buf, sizeof buf) > 0);
    assert(sdr_cmd_has_digital(buf));
    assert(sdr_cmd_read(0, &cursor, buf, sizeof buf) > 0);
    assert(strcmp(buf, "search all\nset-mode digital\n") == 0);

    /* Replacing a large journal with a shorter one must not wedge the cursor. */
    journal_size = 0;
    append("set-mode digital\r\n");
    assert(sdr_cmd_read(0, &cursor, buf, sizeof buf) == 18);
    assert(sdr_cmd_has_digital(buf));

    /* A malformed long record cannot execute a command-shaped suffix. */
    journal_size = 0;
    cursor = (sdr_cmd_cursor){0, 0};
    for (int i = 0; i < 63; i++) append("x");
    append("set-mode digital\nset-mode analog\n");
    assert(sdr_cmd_read(0, &cursor, buf, sizeof buf) == 0);
    assert(cursor.discard_line);
    assert(sdr_cmd_read(0, &cursor, buf, sizeof buf) == 16);
    assert(strcmp(buf, "set-mode analog\n") == 0);
    assert(!sdr_cmd_has_digital(buf));

    assert(!sdr_cmd_has_digital("set-mode digitalx\n"));
    assert(!sdr_cmd_has_digital("prefix set-mode digital\n"));
    assert(sdr_cmd_has_digital("search all\nset-mode digital\n"));
    puts("SDR command journal regressions: OK");
    return 0;
}
