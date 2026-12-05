/* test_checksum.c - checksum gates: documentary vectors and the Appendix A oracle.
 *
 * The oracle below is a verbatim transcription of xit_finish() from analysis
 * Appendix A. It exists only in this test; production code must never use it.
 */
#include "test.h"

#include "xit/xit_checksum.h"
#include "xit/xit_frame.h"

/* --- oracle: analysis Appendix A, transcribed (test-only) ------------------ */

static uint16_t appendix_a_finish(uint8_t *buf, size_t len)
{
    uint16_t sum = 0;
    size_t i;

    buf[0] = (uint8_t)(len - 1);
    for (i = 1; i < len - 2; i += 2) {
        uint16_t w = (uint16_t)buf[i] << 8;

        if (i + 1 < len - 2) {
            w = (uint16_t)(w | buf[i + 1]);
        }
        sum = (uint16_t)(sum + w);
    }
    sum = (uint16_t)(0xFFFF - sum);
    buf[len - 2] = (uint8_t)(sum >> 8);
    buf[len - 1] = (uint8_t)(sum & 0xff);
    return sum;
}

/* Sum of the word pairs over bytes 1..len-3, for the invariant check. */
static uint16_t word_sum(const uint8_t *buf, size_t len)
{
    uint16_t sum = 0;
    size_t i;

    for (i = 1; i < len - 2; i += 2) {
        uint16_t w = (uint16_t)buf[i] << 8;

        if (i + 1 < len - 2) {
            w = (uint16_t)(w | buf[i + 1]);
        }
        sum = (uint16_t)(sum + w);
    }
    return sum;
}

/* Deterministic pseudo-random generator: reproducible, no time, no libc rand. */
static uint32_t lcg_next(uint32_t *state)
{
    *state = (*state * 1103515245u) + 12345u;
    return (*state >> 16) & 0xFFFFu;
}

static void fill_frame(uint8_t *buf, size_t len, uint32_t *state)
{
    size_t i;

    for (i = 0; i < len; i++) {
        buf[i] = (uint8_t)(lcg_next(state) & 0xFFu);
    }
    buf[0] = (uint8_t)(len - 1);
}

static size_t load(const char *name, struct xit_test_vector *vectors,
                   size_t cap, int *ok)
{
    char path[512];

    snprintf(path, sizeof(path), "%s/%s", XIT_VECTOR_DIR, name);
    return xit_test_load_vectors(path, vectors, cap, ok);
}

/* --- cases ----------------------------------------------------------------- */

TEST_CASE(documentary_vectors)
{
    struct xit_test_vector vectors[8];
    int ok = 0;
    size_t count;
    size_t i;

    count = load("analysis_3_1.hex", vectors, 8, &ok);
    XIT_CHECK(ok);
    XIT_CHECK_INT(count, 4);

    for (i = 0; i < count; i++) {
        uint16_t stored;
        uint16_t computed;

        if (vectors[i].len < 5) {
            XIT_CHECK(0);
            continue;
        }
        stored = (uint16_t)((vectors[i].bytes[vectors[i].len - 2] << 8) |
                            vectors[i].bytes[vectors[i].len - 1]);
        computed = xit_checksum(vectors[i].bytes, vectors[i].len);
        XIT_CHECK_INT(computed, stored);
        XIT_CHECK(xit_checksum_verify(vectors[i].bytes, vectors[i].len));
        XIT_CHECK(xit_frame_length_ok(vectors[i].bytes, vectors[i].len));
        XIT_CHECK(xit_frame_checksum_ok(vectors[i].bytes, vectors[i].len));
        /* Invariant: sum_words + stored == 0xFFFF (mod 0x10000). */
        XIT_CHECK_INT((word_sum(vectors[i].bytes, vectors[i].len) + stored) &
                          0xFFFFu,
                      0xFFFFu);
    }
}

TEST_CASE(plan_extra_vectors)
{
    struct xit_test_vector vectors[8];
    int ok = 0;
    size_t count;
    size_t i;

    count = load("appendix_a_vectors.hex", vectors, 8, &ok);
    XIT_CHECK(ok);
    XIT_CHECK_INT(count, 4);
    for (i = 0; i < count; i++) {
        XIT_CHECK(xit_checksum_verify(vectors[i].bytes, vectors[i].len));
    }
}

TEST_CASE(oracle_10000_frames)
{
    uint8_t production[64];
    uint8_t oracle[64];
    uint32_t state = 0x1234ABCDu;
    int iteration;

    for (iteration = 0; iteration < 10000; iteration++) {
        size_t len = (size_t)(5 + (iteration % 60));
        uint16_t expected;
        uint16_t got;

        fill_frame(production, len, &state);
        memcpy(oracle, production, len);

        expected = appendix_a_finish(oracle, len);
        got = xit_checksum(production, len);

        XIT_CHECK_INT(got, expected);
        /* xit_checksum() returns the value but does not store it (the frame
         * builder stores it), so compare the returned value's bytes against
         * the two bytes the oracle stored. */
        XIT_CHECK_INT((got >> 8) & 0xFFu, oracle[len - 2]);
        XIT_CHECK_INT(got & 0xFFu, oracle[len - 1]);
        XIT_CHECK_INT((word_sum(production, len) + got) & 0xFFFFu, 0xFFFFu);
        if (xit_test_failures > 20) {
            return; /* do not flood the log */
        }
    }
}

TEST_CASE(edge_lengths)
{
    uint8_t frame[8] = {0};

    /* 3 bytes is the smallest frame with a checksum field at all. */
    frame[0] = 2;
    XIT_CHECK_INT(xit_checksum(frame, 3), 0xFFFF);
    XIT_CHECK_INT(xit_checksum(frame, 2), 0); /* too short: documented 0 */
    XIT_CHECK_INT(xit_checksum(NULL, 8), 0);
    XIT_CHECK(!xit_checksum_verify(NULL, 8));

    frame[0] = 3;
    frame[1] = 0x43;
    frame[2] = 0x00;
    {
        uint16_t cs = xit_checksum(frame, 4);

        XIT_CHECK_INT(cs, (uint16_t)(0xFFFF - 0x4300));
        frame[2] = (uint8_t)(cs >> 8);
        frame[3] = (uint8_t)(cs & 0xFF);
        XIT_CHECK(xit_checksum_verify(frame, 4));
    }

    /* A single flipped payload byte must be detected. */
    frame[2] ^= 0x01;
    XIT_CHECK(!xit_checksum_verify(frame, 4));
}

TEST_CASE(tampering_is_detected)
{
    struct xit_test_vector vectors[8];
    int ok = 0;
    size_t count;
    size_t i;

    count = load("analysis_3_1.hex", vectors, 8, &ok);
    XIT_CHECK(ok);
    for (i = 0; i < count; i++) {
        size_t pos;

        for (pos = 0; pos < vectors[i].len; pos++) {
            uint8_t copy[XIT_TEST_VECTOR_MAX];

            memcpy(copy, vectors[i].bytes, vectors[i].len);
            copy[pos] ^= 0xFFu;
            /* Byte 0 is the length byte: caught by the length check, and the
             * checksum does not cover it. Every other byte must break the
             * checksum or the length. */
            if (pos == 0) {
                XIT_CHECK(!xit_frame_length_ok(copy, vectors[i].len));
            } else {
                XIT_CHECK(!xit_frame_checksum_ok(copy, vectors[i].len));
            }
        }
    }
}

TEST_MAIN_BEGIN()
    RUN(documentary_vectors);
    RUN(plan_extra_vectors);
    RUN(oracle_10000_frames);
    RUN(edge_lengths);
    RUN(tampering_is_detected);
TEST_MAIN_END()
