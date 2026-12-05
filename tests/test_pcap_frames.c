/* test_pcap_frames.c - C-side conformance over the frames dumped from the pcaps.
 *
 * Input: tests/vectors/pcap_commands.bin, written by
 *   python3 tools/verify_pcap.py ... --write-vectors tests/vectors/pcap_commands.bin
 * Format: "XITPCAP1" + u32le count, then per record u8 direction (0=out,1=in),
 * u16le length, frame bytes.
 *
 * The file is generated from the captures and is NOT committed, so this test
 * SKIPs (exit 77) when it is absent. When present it:
 *   - validates every frame (length byte + checksum);
 *   - rebuilds every OUT frame from parsed header/args and compares whole frames;
 *   - checks the 186 cmd 0x29 frames against the generated firmware table;
 *   - treats 0x33/0x34 payloads as opaque and checks only the length prefix;
 *   - classifies any 18-byte 0x2b tune writes by the documented formulas instead
 *     of assuming they are all terrestrial (the first two captures may contain
 *     none at all, and channel_scan's mislabelled "CATV 39" segment is exactly
 *     the kind of record that must not be forced into a band).
 */
#include "test.h"

#include "xit/xit_commands.h"
#include "xit/xit_config.h"
#include "xit/xit_frame.h"
#include "xit/xit_protocol.h"
#include "xit/xit_replay.h"
#include "xit/xit_tune.h"

#define VECTOR_MAGIC "XITPCAP1"

#define UHF_FIRST_KHZ 473142u
#define CATV_FIRST_KHZ 93142u
#define CHANNEL_STEP_KHZ 6000u

static int read_u8(FILE *fh, uint8_t *value)
{
    int c = fgetc(fh);

    if (c == EOF) {
        return 0;
    }
    *value = (uint8_t)c;
    return 1;
}

static int read_u16le(FILE *fh, uint16_t *value)
{
    uint8_t bytes[2];

    if (fread(bytes, 1, 2, fh) != 2) {
        return 0;
    }
    *value = (uint16_t)(bytes[0] | (bytes[1] << 8));
    return 1;
}

static int read_u32le(FILE *fh, uint32_t *value)
{
    uint8_t bytes[4];

    if (fread(bytes, 1, 4, fh) != 4) {
        return 0;
    }
    *value = (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
             ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
    return 1;
}

struct block_record {
    uint8_t flag;
    uint16_t addr;
    uint8_t len;
    uint8_t payload[42];
};

static struct block_record g_blocks[186];
static size_t g_block_count;

struct counters {
    size_t out_frames;
    size_t in_frames;
    size_t bad_frames;
    size_t rebuild_mismatch;
    size_t reads_33;
    size_t writes_34;
    size_t uhf;
    size_t catv;
    size_t unexplained_tune;
    size_t satellite;
};

static void classify_tune(const uint8_t *frame, size_t len,
                          struct counters *counters)
{
    uint32_t khz;
    uint32_t again = 0;

    /* 18-byte 0x2b write to 0x03c0, data at frame[7..24]; the documented shape
     * ends with 06 03 and carries LE24 kHz at data offset 9 (frame[16..18]). */
    if (len != 27u || frame[4] != 18u || frame[5] != 0x03u || frame[6] != 0xC0u ||
        frame[23] != 0x06u || frame[24] != 0x03u) {
        return;
    }
    khz = (uint32_t)frame[16] | ((uint32_t)frame[17] << 8) |
          ((uint32_t)frame[18] << 16);
    if (xit_tune_field_terrestrial((uint64_t)khz * 1000u, &again) != XIT_OK ||
        again != khz) {
        counters->unexplained_tune++;
        return;
    }
    if (khz >= UHF_FIRST_KHZ && ((khz - UHF_FIRST_KHZ) % CHANNEL_STEP_KHZ) == 0u) {
        counters->uhf++;
    } else if (khz >= CATV_FIRST_KHZ &&
               ((khz - CATV_FIRST_KHZ) % CHANNEL_STEP_KHZ) == 0u) {
        counters->catv++;
    } else {
        /* Not on either documented grid: report, never coerce into a band. */
        counters->unexplained_tune++;
    }
}

TEST_CASE(validate_rebuild_and_classify)
{
    FILE *fh;
    char magic[8];
    uint32_t count = 0;
    uint32_t index;
    struct counters counters;

    memset(&counters, 0, sizeof(counters));
    g_block_count = 0;

    fh = fopen(XIT_PCAP_VECTORS, "rb");
    XIT_CHECK(fh != NULL);
    if (fh == NULL) {
        return;
    }
    if (fread(magic, 1, sizeof(magic), fh) != sizeof(magic)) {
        XIT_CHECK(0);
        (void)fclose(fh);
        return;
    }
    XIT_CHECK_MEM(magic, VECTOR_MAGIC, sizeof(magic));
    if (!read_u32le(fh, &count)) {
        XIT_CHECK(0);
        (void)fclose(fh);
        return;
    }
    XIT_CHECK(count > 0);

    for (index = 0; index < count; index++) {
        uint8_t direction = 0;
        uint16_t len = 0;
        uint8_t frame[XIT_FRAME_MAX];

        if (!read_u8(fh, &direction) || !read_u16le(fh, &len)) {
            XIT_CHECK(0);
            break;
        }
        if (len > sizeof(frame)) {
            XIT_CHECK(0);
            break;
        }
        if (len != 0 && fread(frame, 1, len, fh) != len) {
            XIT_CHECK(0);
            break;
        }

        if (!xit_frame_length_ok(frame, len) ||
            !xit_frame_checksum_ok(frame, len)) {
            counters.bad_frames++;
            continue;
        }

        if (direction != 0) {
            counters.in_frames++;
            continue;
        }

        counters.out_frames++;
        {
            size_t args_len = (size_t)len - 6u;
            uint8_t rebuilt[XIT_FRAME_MAX];
            size_t again = xit_frame_build(rebuilt, sizeof(rebuilt), frame[2],
                                           frame[3], &frame[4], args_len);

            if (again != len || memcmp(rebuilt, frame, len) != 0) {
                counters.rebuild_mismatch++;
            }
        }

        if (frame[2] == XIT_CMD_BLOCK_WR && len >= 12u && (len - 12u) <= 42u &&
            g_block_count < 186u) {
            struct block_record *record = &g_blocks[g_block_count];
            size_t i;

            record->flag = frame[7];
            record->addr = (uint16_t)((frame[8] << 8) | frame[9]);
            record->len = (uint8_t)(len - 12u);
            for (i = 0; i < record->len; i++) {
                record->payload[i] = frame[10u + i];
            }
            g_block_count++;
        } else if (frame[2] == XIT_CMD_CARD_READ && len == 7u) {
            /* Opaque: one argument byte, no addressing field. */
            counters.reads_33++;
        } else if (frame[2] == XIT_CMD_CARD_WRITE && frame[4] == len - 7u) {
            counters.writes_34++;
        } else if (frame[2] == XIT_CMD_REG_WRITE && frame[4] == 8u &&
                   frame[7] == 0x0Fu && frame[8] == 0x16u) {
            uint32_t field = (uint32_t)frame[9] | ((uint32_t)frame[10] << 8) |
                             ((uint32_t)frame[11] << 16);
            uint32_t again = 0;

            counters.satellite++;
            if (xit_tune_field_satellite(
                    ((uint64_t)field * (uint64_t)XIT_SAT_DIVISOR +
                     (uint64_t)XIT_SAT_IF_OFFSET_KHZ) * 1000u,
                    &again) != XIT_OK ||
                again != field) {
                counters.unexplained_tune++;
            }
        } else if (frame[2] == XIT_CMD_REG_WRITE && frame[5] == 0x03u &&
                   frame[6] == 0xC0u && frame[4] == 18u) {
            classify_tune(frame, len, &counters);
        }
    }
    (void)fclose(fh);

    printf("  pcap vectors: %u records, out %zu, in %zu\n", count,
           counters.out_frames, counters.in_frames);
    XIT_CHECK_INT(counters.bad_frames, 0);
    XIT_CHECK_INT(counters.rebuild_mismatch, 0);
    XIT_CHECK(counters.out_frames > 0);
    XIT_CHECK(counters.in_frames > 0);

    /* 186 firmware blocks, in capture order, matching the generated table. */
    XIT_CHECK_INT(g_block_count, 186);
    {
        const struct xit_fw_block *blocks;
        size_t table_count = 0;

        blocks = xit_fw_blocks(&table_count);
        XIT_CHECK_INT(table_count, g_block_count);
        if (table_count == g_block_count) {
            size_t i;

            for (i = 0; i < g_block_count; i++) {
                XIT_CHECK_INT(g_blocks[i].flag, blocks[i].flag);
                XIT_CHECK_INT(g_blocks[i].addr, blocks[i].addr);
                XIT_CHECK_INT(g_blocks[i].len, blocks[i].len);
                XIT_CHECK_MEM(g_blocks[i].payload, blocks[i].payload,
                              g_blocks[i].len);
            }
        }
    }

    printf("  card frames: 0x33 %zu, 0x34 %zu (length-prefixed, opaque)\n",
           counters.reads_33, counters.writes_34);
    printf("  tune-shaped 0x2b writes: UHF %zu, CATV %zu, satellite %zu, "
           "unclassified %zu\n", counters.uhf, counters.catv,
           counters.satellite, counters.unexplained_tune);
    XIT_CHECK_INT(counters.unexplained_tune, 0);
}

TEST_MAIN_BEGIN()
    {
        FILE *probe = fopen(XIT_PCAP_VECTORS, "rb");

        if (probe == NULL) {
            printf("SKIP: %s is not present.\n", XIT_PCAP_VECTORS);
            printf("      Generate it with: python3 tools/verify_pcap.py \\\n");
            printf("        --plugin pcaps/xit_square_plugin.pcapng \\\n");
            printf("        --app pcaps/xit_square_start_app_watch_5minutes.pcapng \\\n");
            printf("        --write-vectors tests/vectors/pcap_commands.bin\n");
            return XIT_TEST_SKIP;
        }
        (void)fclose(probe);
    }
    RUN(validate_rebuild_and_classify);
TEST_MAIN_END()
