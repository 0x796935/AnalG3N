/* Host test for the capture mod's pure helpers (maps parser + file writer). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int cap_maps_find(const char *text, unsigned long *out, int max);
int cap_write_file(const char *path, const void *src, size_t n);

#define BYTES (1920UL * 1080UL * 4UL)

int main(void)
{
    char text[4096];
    snprintf(text, sizeof text,
             "1000-2000 rw-p 00000000 00:00 0 /dmabuf\n"
             "7000000000-%lx rw-s 00000000 00:00 0 /dmabuf\n"
             "8000000000-%lx rw-s 00000000 00:00 0 /dmabuf\n"
             "9000000000-%lx rw-p 00000000 00:00 0 /other\n",
             0x7000000000UL + BYTES, 0x8000000000UL + BYTES,
             0x9000000000UL + BYTES);

    unsigned long out[4];
    int n = cap_maps_find(text, out, 4);
    if (n != 2 || out[0] != 0x7000000000UL || out[1] != 0x8000000000UL) {
        printf("test_capture: FAIL maps n=%d out=%lx,%lx\n", n,
               n > 0 ? out[0] : 0UL, n > 1 ? out[1] : 0UL);
        return 1;
    }

    char path[] = "/tmp/odji_cap_test_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) { perror("mkstemp"); return 1; }
    close(fd);
    unsigned char src[16];
    for (int i = 0; i < 16; i++) src[i] = (unsigned char)(i * 7);
    if (cap_write_file(path, src, sizeof src) != 0) {
        printf("test_capture: FAIL write\n");
        unlink(path);
        return 1;
    }
    unsigned char got[16] = {0};
    FILE *f = fopen(path, "rb");
    if (!f || fread(got, 1, sizeof got, f) != sizeof got ||
        memcmp(src, got, sizeof src) != 0) {
        printf("test_capture: FAIL round-trip\n");
        if (f) fclose(f);
        unlink(path);
        return 1;
    }
    fclose(f);
    unlink(path);

    printf("test_capture: OK (2 surfaces, file round-trip)\n");
    return 0;
}
