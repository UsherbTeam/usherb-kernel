/* SPDX-License-Identifier: GPL-2.0-only */
/* Large read-only PT_LOAD followed by writable BSS. The file is bigger
   than a shared-memory window and is loaded privately by the guest ld.so. */
#include <stddef.h>

enum { LAST = 25 * 1024 * 1024 };
__attribute__((visibility("default"))) const unsigned char usherb_ro[LAST + 1] = { [0] = 17, [LAST] = 25 };
static unsigned char scratch[2 * 1024 * 1024];

int usherb_dso_check(size_t last, size_t index)
{
    if (last != LAST || index >= sizeof scratch || ((const volatile unsigned char *)usherb_ro)[last] != 25 || scratch[index])
        return 0;
    scratch[index] = usherb_ro[0] + usherb_ro[last];
    return scratch[index];
}
