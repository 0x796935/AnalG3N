/*
 * Host test for mod_menu_inject (x86-64, no device).
 *
 * Exercises the data-source wrapper and item construction with fake EW
 * symbols. The real EW/vtable patch is build-gated and needs the device.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <assert.h>

#include "../../api.h"

/* Test hooks exported by menu_inject.c under -DODJI_MENU_TEST. */
typedef int (*fn_size)(void *);
typedef void *(*fn_at)(void *, int);
typedef void *(*fn_newstr)(const char *);
void odji_menu_test_reset(void);
void odji_menu_test_set_ds(void *ds);
int  odji_menu_test_prepare(void *ds);
int  odji_menu_test_wrap_size(void *ds);
void *odji_menu_test_wrap_at(void *ds, int i);
void *odji_menu_test_item(void);
void odji_menu_test_set_fns(fn_size s, fn_at a);
void odji_menu_test_set_newstr(fn_newstr f);
void odji_menu_test_install_wrap(void *ds);
const char *odji_menu_test_next_cmd(int *idx);

#define DS_SIZE 11
#define DS_AT   12

struct fake_ds { void **vmt; };

static unsigned char items[4][256] __attribute__((aligned(8)));
static unsigned char action[64] __attribute__((aligned(8)));
static void *fake_vmt[32];
static struct fake_ds ds;

static void *fake_str(const char *s)
{
    (void)s;
    return (void *)"ODJI";
}

static int fake_size(void *d) { (void)d; return 4; }
static void *fake_at(void *d, int i)
{
    (void)d;
    return (i >= 0 && i < 4) ? items[i] : 0;
}

int main(void)
{
    /* Template item: [4]=action, [5]=icon, [16]=title, [17]=subtitle. */
    memset(items, 0, sizeof items);
    memset(action, 0, sizeof action);
    ((unsigned long *)items[0])[4] = (unsigned long)action;
    ((unsigned long *)items[0])[5] = 0x1234;
    ((unsigned long *)items[0])[16] = 0xaaaa;
    ((unsigned long *)items[0])[17] = 0xbbbb;

    fake_vmt[DS_SIZE] = (void *)fake_size;
    fake_vmt[DS_AT] = (void *)fake_at;
    ds.vmt = fake_vmt;

    odji_menu_test_reset();
    odji_menu_test_set_fns(fake_size, fake_at);
    odji_menu_test_set_newstr(fake_str);
    odji_menu_test_set_ds(&ds);

    assert(odji_menu_test_prepare(&ds) == 1);
    unsigned char *item = (unsigned char *)odji_menu_test_item();
    unsigned long *d = (unsigned long *)item;
    assert(d[16] != 0);                 /* title created */
    assert(d[4] != 0);                  /* action clone */
    assert(((unsigned long *)d[4])[5] != 0); /* action method */
    assert(d[5] == 0x1234);             /* icon copied */

    assert(odji_menu_test_wrap_size(&ds) == 5);
    assert(odji_menu_test_wrap_at(&ds, 0) == item);
    assert(odji_menu_test_wrap_at(&ds, 1) == items[0]);

    odji_menu_test_install_wrap(&ds);
    assert(ds.vmt == fake_vmt || ds.vmt != 0);
    assert(ds.vmt[DS_SIZE] != 0);
    assert(ds.vmt[DS_AT] != 0);

    int ci = 0;
    assert(strcmp(odji_menu_test_next_cmd(&ci), "analog") == 0);
    assert(strcmp(odji_menu_test_next_cmd(&ci), "open") == 0);
    assert(strcmp(odji_menu_test_next_cmd(&ci), "capture") == 0);
    assert(strcmp(odji_menu_test_next_cmd(&ci), "status") == 0);
    assert(strcmp(odji_menu_test_next_cmd(&ci), "close") == 0);
    assert(strcmp(odji_menu_test_next_cmd(&ci), "analog") == 0);

    printf("test_menu_inject: OK (item + command cycle)\n");
    return 0;
}
