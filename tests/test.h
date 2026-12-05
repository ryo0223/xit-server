/* test.h - tiny in-tree test harness (REVIEW-ARCH section 8.4 decision 4).
 *
 * One translation unit per test binary. Include this header, write TEST_CASE()
 * functions, list them with RUN() inside TEST_MAIN_BEGIN()/TEST_MAIN_END().
 *
 * A test that cannot run because its input fixture is absent prints a SKIP line
 * and returns 77; CTest is configured with SKIP_RETURN_CODE 77.
 */
#ifndef XIT_TEST_H
#define XIT_TEST_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define XIT_TEST_SKIP 77

static int xit_test_checks;
static int xit_test_failures;
static const char *xit_test_case = "?";

#define TEST_CASE(name) static void name(void)
#define TEST_BEGIN(name) do { xit_test_case = (name); } while (0)
#define RUN(fn)          do { xit_test_case = #fn; fn(); } while (0)

#define XIT_CHECK(cond)                                                       \
    do {                                                                      \
        xit_test_checks++;                                                    \
        if (!(cond)) {                                                        \
            xit_test_failures++;                                              \
            fprintf(stderr, "  FAIL %s:%d [%s]: %s\n", __FILE__, __LINE__,     \
                    xit_test_case, #cond);                                    \
        }                                                                     \
    } while (0)

#define XIT_CHECK_INT(got, want)                                              \
    do {                                                                      \
        long long g_ = (long long)(got);                                      \
        long long w_ = (long long)(want);                                     \
        xit_test_checks++;                                                    \
        if (g_ != w_) {                                                       \
            xit_test_failures++;                                              \
            fprintf(stderr, "  FAIL %s:%d [%s]: %s = %lld, want %lld\n",       \
                    __FILE__, __LINE__, xit_test_case, #got, g_, w_);         \
        }                                                                     \
    } while (0)

#define XIT_CHECK_MEM(got, want, len)                                         \
    do {                                                                      \
        const void *g_ = (got);                                               \
        const void *w_ = (want);                                              \
        size_t n_ = (size_t)(len);                                            \
        xit_test_checks++;                                                    \
        if (memcmp(g_, w_, n_) != 0) {                                        \
            size_t i_;                                                        \
            const unsigned char *gb_ = (const unsigned char *)g_;             \
            const unsigned char *wb_ = (const unsigned char *)w_;             \
            xit_test_failures++;                                              \
            fprintf(stderr, "  FAIL %s:%d [%s]: %s differs from %s\n",        \
                    __FILE__, __LINE__, xit_test_case, #got, #want);          \
            for (i_ = 0; i_ < n_; i_++) {                                     \
                if (gb_[i_] != wb_[i_]) {                                     \
                    size_t j_;                                                \
                    fprintf(stderr, "    first difference at %zu: ", i_);     \
                    for (j_ = i_; j_ < n_ && j_ < i_ + 8; j_++) {             \
                        fprintf(stderr, "%02x ", gb_[j_]);                    \
                    }                                                         \
                    fprintf(stderr, "!= ");                                   \
                    for (j_ = i_; j_ < n_ && j_ < i_ + 8; j_++) {             \
                        fprintf(stderr, "%02x ", wb_[j_]);                    \
                    }                                                         \
                    fprintf(stderr, "\n");                                    \
                    break;                                                    \
                }                                                             \
            }                                                                 \
        }                                                                     \
    } while (0)

#define XIT_CHECK_STR(got, want)                                              \
    do {                                                                      \
        const char *g_ = (got);                                               \
        const char *w_ = (want);                                              \
        xit_test_checks++;                                                    \
        if (g_ == NULL || w_ == NULL || strcmp(g_, w_) != 0) {                \
            xit_test_failures++;                                              \
            fprintf(stderr, "  FAIL %s:%d [%s]: \"%s\" != \"%s\"\n",          \
                    __FILE__, __LINE__, xit_test_case,                        \
                    g_ != NULL ? g_ : "(null)", w_ != NULL ? w_ : "(null)");  \
        }                                                                     \
    } while (0)

#define TEST_MAIN_BEGIN() int main(void) {

#define TEST_MAIN_END()                                                       \
        if (xit_test_failures != 0) {                                         \
            printf("FAILURES: %d of %d checks failed\n", xit_test_failures,   \
                   xit_test_checks);                                          \
            return 1;                                                         \
        }                                                                     \
        printf("ok: %d checks passed\n", xit_test_checks);                    \
        return 0;                                                             \
    }

/* Vector files: `direction hexbytes` per line, '#' comments. */
#define XIT_TEST_VECTOR_MAX 64

struct xit_test_vector {
    char direction[8];
    uint8_t bytes[XIT_TEST_VECTOR_MAX];
    size_t len;
};

static inline int xit_test_hexval(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/* Parses hex digit pairs; returns the byte count or (size_t)-1 on bad input. */
static inline size_t xit_test_parse_hex(const char *text, uint8_t *out,
                                        size_t cap)
{
    size_t n = 0;

    while (*text != '\0') {
        int hi;
        int lo;

        while (*text == ' ' || *text == '\t' || *text == '\n' ||
               *text == '\r') {
            text++;
        }
        if (*text == '\0') {
            break;
        }
        hi = xit_test_hexval(text[0]);
        lo = (text[1] != '\0') ? xit_test_hexval(text[1]) : -1;
        if (hi < 0 || lo < 0 || n >= cap) {
            return (size_t)-1;
        }
        out[n++] = (uint8_t)((hi << 4) | lo);
        text += 2;
    }
    return n;
}

static inline void xit_test_copy_str(char *dst, size_t cap, const char *src)
{
    size_t i = 0;

    while (src[i] != '\0' && i + 1 < cap) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

/* Loads a vector file. Returns the record count; *ok is 0 on any problem. */
static inline size_t xit_test_load_vectors(const char *path,
                                           struct xit_test_vector *vectors,
                                           size_t cap, int *ok)
{
    FILE *fh;
    char line[512];
    size_t count = 0;

    *ok = 1;
    fh = fopen(path, "r");
    if (fh == NULL) {
        *ok = 0;
        return 0;
    }
    while (fgets(line, (int)sizeof(line), fh) != NULL) {
        char *p = line;
        char *dir;
        size_t n;

        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '#' || *p == '\0' || *p == '\n' || *p == '\r') {
            continue;
        }
        dir = p;
        while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\n' &&
               *p != '\r') {
            p++;
        }
        if (*p != '\0') {
            *p = '\0';
            p++;
        }
        if (count >= cap) {
            *ok = 0;
            break;
        }
        n = xit_test_parse_hex(p, vectors[count].bytes, XIT_TEST_VECTOR_MAX);
        if (n == (size_t)-1) {
            *ok = 0;
            break;
        }
        xit_test_copy_str(vectors[count].direction,
                          sizeof(vectors[count].direction), dir);
        vectors[count].len = n;
        count++;
    }
    (void)fclose(fh);
    return count;
}

static inline void xit_test_dump_hex(const char *label, const uint8_t *data,
                                     size_t len)
{
    size_t i;

    printf("    %s:", label);
    for (i = 0; i < len; i++) {
        printf(" %02x", data[i]);
    }
    printf("\n");
}

#endif /* XIT_TEST_H */
