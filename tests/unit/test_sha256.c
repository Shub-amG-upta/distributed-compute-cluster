#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "check.h"
#include "sha256.h"

static void hash_str(const char *s, char hex[65])
{
    sha256_ctx c;
    uint8_t d[32];
    sha256_init(&c);
    sha256_update(&c, s, strlen(s));
    sha256_final(&c, d);
    sha256_hex(d, hex);
}

int main(void)
{
    char hex[65];

    /* FIPS 180-4 / NIST test vectors */
    hash_str("", hex);
    CHECK_EQ_STR(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    hash_str("abc", hex);
    CHECK_EQ_STR(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    hash_str("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", hex);
    CHECK_EQ_STR(hex, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

    /* one million 'a', fed in odd-sized pieces */
    {
        char *a = malloc(1000000);
        memset(a, 'a', 1000000);
        sha256_ctx c;
        uint8_t d[32];
        sha256_init(&c);
        size_t off = 0, step = 1;
        while (off < 1000000) {
            size_t n = step < 1000000 - off ? step : 1000000 - off;
            sha256_update(&c, a + off, n);
            off += n;
            step = step * 3 % 997 + 1;      /* varied chunk sizes cross block boundaries */
        }
        sha256_final(&c, d);
        sha256_hex(d, hex);
        CHECK_EQ_STR(hex, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
        free(a);
    }

    /* sha256_file == in-memory hash of the same bytes */
    {
        char path[] = "/tmp/osn_sha_testXXXXXX";
        int fd = mkstemp(path);
        CHECK(fd >= 0);
        unsigned char data[200000];
        for (size_t i = 0; i < sizeof data; i++)
            data[i] = (unsigned char)(i * 31 + 7);
        CHECK_EQ_INT((int)write(fd, data, sizeof data), (int)sizeof data);
        close(fd);

        char mem_hex[65];
        sha256_ctx c;
        uint8_t d[32];
        sha256_init(&c);
        sha256_update(&c, data, sizeof data);
        sha256_final(&c, d);
        sha256_hex(d, mem_hex);

        uint64_t size = 0;
        CHECK_EQ_INT(sha256_file(path, hex, &size), 0);
        CHECK_EQ_STR(hex, mem_hex);
        CHECK(size == sizeof data);
        unlink(path);
        CHECK_EQ_INT(sha256_file("/nonexistent/osn", hex, &size), -1);
    }

    return CHECK_SUMMARY();
}
