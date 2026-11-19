/* ~0.7 MB program for the cache-size (LRU) test, built three times as
 * pad_a / pad_b / pad_c (-DPAD_ID=a|b|c) so each has a different hash. */
#include <stdio.h>

#ifndef PAD_ID
#define PAD_ID x
#endif
#define STR_(x) #x
#define STR(x) STR_(x)
#define PAD_BYTES 700000

static const char pad_id[] = STR(PAD_ID);
/* An initialised const array lives in .rodata, so it really takes up file space. */
static const unsigned char pad[PAD_BYTES] = { 1, 2, 3, 4, 5, 6, 7, 8 };

int main(void)
{
    /* Read the array through a volatile index so the compiler cannot drop it. */
    volatile size_t i = PAD_BYTES - 1;
    printf("pad %s (%d bytes of padding, last byte %d)\n", pad_id, PAD_BYTES, pad[i]);
    return 0;
}
