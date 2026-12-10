/* Append-only command journal reader. Uses the daemon's sys_lseek/sys_read
 * wrappers so the same code is exercised by the host regression test. */
#ifndef SDR_COMMAND_READER_H
#define SDR_COMMAND_READER_H

typedef struct {
    s64 offset;
    int discard_line;
} sdr_cmd_cursor;

static void sdr_cmd_tail(int fd, sdr_cmd_cursor *cursor)
{
    s64 end = sys_lseek(fd, 0, SEEK_END);
    cursor->offset = end > 0 ? end : 0;
    cursor->discard_line = 0;
}

/* Return complete lines only, preserving partial appends for the next poll.
 * Oversized records are discarded through their newline, never executed as
 * fragments. A truncated journal starts a new command stream. */
static s64 sdr_cmd_read(int fd, sdr_cmd_cursor *cursor, char *buf, size_t cap)
{
    if (cap < 2) return -1;
    buf[0] = 0;
    s64 end = sys_lseek(fd, 0, SEEK_END);
    if (end < 0) return -1;
    if (end < cursor->offset) {
        cursor->offset = 0;
        cursor->discard_line = 0;
    }
    if (sys_lseek(fd, cursor->offset, SEEK_SET) < 0) return -1;
    s64 n = sys_read(fd, buf, cap - 1);
    if (n <= 0) { buf[0] = 0; return n; }

    size_t start = 0, complete = 0;
    if (cursor->discard_line) {
        while (start < (size_t)n && buf[start] != '\n') start++;
        if (start == (size_t)n) {
            cursor->offset += n;
            buf[0] = 0;
            return 0;
        }
        start++;
        cursor->discard_line = 0;
        complete = start;
    }
    for (size_t i = start; i < (size_t)n; i++)
        if (buf[i] == '\n') complete = i + 1;
    if (complete == 0 && (size_t)n == cap - 1) {
        cursor->offset += n;
        cursor->discard_line = 1;
        buf[0] = 0;
        return 0;
    }
    cursor->offset += (s64)complete;
    size_t length = complete - start;
    for (size_t i = 0; i < length; i++) buf[i] = buf[start + i];
    buf[length] = 0;
    return (s64)length;
}

static int sdr_cmd_has_digital(const char *lines)
{
    const char target[] = "set-mode digital";
    while (*lines) {
        size_t i = 0;
        while (target[i] && lines[i] == target[i]) i++;
        if (!target[i] && (lines[i] == 0 || lines[i] == '\r' || lines[i] == '\n')) return 1;
        while (*lines && *lines != '\n') lines++;
        if (*lines) lines++;
    }
    return 0;
}

#endif
