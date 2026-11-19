/* Tiny unit-test macros. Each tests/unit/test_*.c is a single program:
 *   int main(void) { ...CHECK(...)...; return CHECK_SUMMARY(); }
 */
#ifndef OSN_CHECK_H
#define OSN_CHECK_H
#include <stdio.h>
#include <string.h>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(c)                                                              \
    do {                                                                      \
        if (c) { g_pass++; }                                                  \
        else {                                                                \
            g_fail++;                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);      \
        }                                                                     \
    } while (0)

#define CHECK_EQ_INT(a, b)                                                    \
    do {                                                                      \
        long long _va = (long long)(a), _vb = (long long)(b);                 \
        if (_va == _vb) { g_pass++; }                                         \
        else {                                                                \
            g_fail++;                                                         \
            fprintf(stderr, "FAIL %s:%d: %s == %s (%lld vs %lld)\n",          \
                    __FILE__, __LINE__, #a, #b, _va, _vb);                    \
        }                                                                     \
    } while (0)

#define CHECK_EQ_STR(a, b)                                                    \
    do {                                                                      \
        const char *_sa = (a), *_sb = (b);                                    \
        if (_sa && _sb && strcmp(_sa, _sb) == 0) { g_pass++; }                \
        else {                                                                \
            g_fail++;                                                         \
            fprintf(stderr, "FAIL %s:%d: %s == %s (\"%s\" vs \"%s\")\n",      \
                    __FILE__, __LINE__, #a, #b,                               \
                    _sa ? _sa : "(null)", _sb ? _sb : "(null)");              \
        }                                                                     \
    } while (0)

#define CHECK_SUMMARY() \
    (printf("%d passed, %d failed\n", g_pass, g_fail), g_fail ? 1 : 0)

#endif /* OSN_CHECK_H */
