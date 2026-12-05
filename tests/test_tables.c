/* test_tables.c - structural conformance of the generated replay tables.
 *
 * These assertions are the C-side half of the artifact gate: if the generator
 * ever emits a table that disagrees with the certified artifacts (22-byte final
 * block, flag 0x02 at index 21, 408 init steps, 17 satellite commands), this test
 * fails before any byte reaches a device.
 */
#include "test.h"

#include "xit/xit_replay.h"
#include "xit/xit_tune.h"

TEST_CASE(firmware_block_table)
{
    const struct xit_fw_block *blocks;
    size_t count = 0;
    size_t total = 0;
    size_t i;
    size_t normal = 0;
    size_t short_block = 0;
    size_t patch = 0;

    blocks = xit_fw_blocks(&count);
    XIT_CHECK(blocks != NULL);
    XIT_CHECK_INT(count, 186);

    for (i = 0; i < count; i++) {
        total += blocks[i].len;
        XIT_CHECK(blocks[i].payload != NULL);
        if (blocks[i].len == 42) {
            normal++;
        } else if (blocks[i].len == 22) {
            short_block++;
        } else if (blocks[i].len == 4) {
            patch++;
        }
    }
    XIT_CHECK_INT(total, 7754);
    XIT_CHECK_INT(normal, 184);
    XIT_CHECK_INT(short_block, 1);
    XIT_CHECK_INT(patch, 1);

    XIT_CHECK_INT(blocks[0].addr, 0x4100);
    XIT_CHECK_INT(blocks[0].flag, 0x03);
    XIT_CHECK_INT(blocks[0].len, 42);

    /* Block index 21: flag 0x02 is capture fact [V1A]; it must be carried, not
     * rejected and not "corrected" to 0x01. */
    XIT_CHECK_INT(blocks[21].addr, 0x44E1);
    XIT_CHECK_INT(blocks[21].flag, 0x02);
    XIT_CHECK_INT(blocks[21].len, 42);

    /* The large address jump after the flagged block, [A 5.3]. */
    XIT_CHECK_INT(blocks[22].addr, 0x4C0A);

    XIT_CHECK_INT(blocks[184].addr, 0x65FC);
    XIT_CHECK_INT(blocks[184].len, 22);
    XIT_CHECK_INT(blocks[185].addr, 0x4100);
    XIT_CHECK_INT(blocks[185].len, 4);
    XIT_CHECK(blocks[185].payload[0] == 0x03 && blocks[185].payload[1] == 0x02 &&
              blocks[185].payload[2] == 0x46 && blocks[185].payload[3] == 0x00);
}

TEST_CASE(init_step_table)
{
    const struct xit_init_step *steps;
    size_t count = 0;
    size_t i;
    size_t block_writes = 0;

    steps = xit_init_steps(&count);
    XIT_CHECK(steps != NULL);
    XIT_CHECK_INT(count, 408);

    for (i = 0; i < count; i++) {
        /* Captured sequence bytes are contiguous: 0x00 .. 0x197 mod 256. */
        XIT_CHECK_INT(steps[i].seq, (uint8_t)((steps[0].seq + i) & 0xFF));
        if (steps[i].cmd == 0x29) {
            block_writes++;
        }
        XIT_CHECK(steps[i].args_len <= 58);
        if (steps[i].args_len != 0) {
            XIT_CHECK(steps[i].args != NULL);
        }
    }
    XIT_CHECK_INT(block_writes, 186);
    XIT_CHECK_INT(steps[0].seq, 0x00);
    XIT_CHECK_INT(steps[0].cmd, 0x00); /* first command: READ_MEM 0x1222 */
    XIT_CHECK_INT(steps[count - 1].seq, 0x97);
    XIT_CHECK_INT(steps[count - 1].cmd, 0x01); /* last: WRITE_MEM 0xd8ec = 00 */

    /* The firmware burst starts at 0x4a and ends at 0x03, [A 4.5]. */
    XIT_CHECK_INT(steps[74].seq, 0x4A);
    XIT_CHECK_INT(steps[74].cmd, 0x29);
    XIT_CHECK_INT(steps[74 + 185].seq, 0x03);
    XIT_CHECK_INT(steps[75].cmd, 0x29);
    XIT_CHECK_INT(steps[74 + 186].seq, 0x04);
}

TEST_CASE(terrestrial_tune_tables)
{
    const struct xit_tune_step *preamble;
    const struct xit_tune_step *tune;
    const struct xit_tune_step *postamble;
    size_t pre = 0;
    size_t mid = 0;
    size_t post = 0;

    preamble = xit_terr_preamble(&pre);
    tune = xit_terr_tune(&mid);
    postamble = xit_terr_postamble(&post);

    /* The analysis calls this "the 21 commands before the tune"; the block lists
     * 22 entries (21 writes + 1 read), replayed in order. [CCP-11] The
     * terrestrial postamble is capture-complete at 12 steps: 9 register writes,
     * the two one-byte XDATA toggles of 0xf424 and one discarded read. */
    XIT_CHECK_INT(pre, 22);
    XIT_CHECK_INT(mid, 1);
    XIT_CHECK_INT(post, 12);

    XIT_CHECK_INT(preamble[0].op, XIT_TUNE_WRITE);
    XIT_CHECK_INT(preamble[0].addr, 0x03C8);
    XIT_CHECK_INT(preamble[0].len, 2);
    XIT_CHECK_INT(preamble[0].data[0], 0x81);
    XIT_CHECK_INT(preamble[0].data[1], 0xFE);
    /* [CCP-9] Preamble step 16 is the capture's single 7-byte write
     * (0f002b4a0703c0616601381e02240d6d); steps 17 and 19 are one-byte XDATA
     * writes (cmd 0x01), not 0x2b register writes to 0xf424. */
    XIT_CHECK_INT(preamble[16].op, XIT_TUNE_WRITE);
    XIT_CHECK_INT(preamble[16].addr, 0x03C0);
    XIT_CHECK_INT(preamble[16].len, 7);
    XIT_CHECK_INT(preamble[16].data[0], 0x61);
    XIT_CHECK_INT(preamble[16].data[1], 0x66);
    XIT_CHECK_INT(preamble[16].data[2], 0x01);
    XIT_CHECK_INT(preamble[16].data[3], 0x38);
    XIT_CHECK_INT(preamble[16].data[4], 0x1E);
    XIT_CHECK_INT(preamble[16].data[5], 0x02);
    XIT_CHECK_INT(preamble[16].data[6], 0x24);
    XIT_CHECK_INT(preamble[17].op, XIT_TUNE_XDATA);
    XIT_CHECK_INT(preamble[17].addr, 0xF424);
    XIT_CHECK_INT(preamble[17].len, 1);
    XIT_CHECK_INT(preamble[17].data[0], 0x01);
    XIT_CHECK_INT(preamble[18].op, XIT_TUNE_WRITE);
    XIT_CHECK_INT(preamble[18].addr, 0x03C0);
    XIT_CHECK_INT(preamble[18].data[0], 0x67);
    XIT_CHECK_INT(preamble[19].op, XIT_TUNE_XDATA);
    XIT_CHECK_INT(preamble[19].addr, 0xF424);
    XIT_CHECK_INT(preamble[19].len, 1);
    XIT_CHECK_INT(preamble[19].data[0], 0x00);
    XIT_CHECK_INT(preamble[20].op, XIT_TUNE_READ);
    XIT_CHECK_INT(preamble[20].addr, 0x03C0);
    XIT_CHECK_INT(preamble[21].op, XIT_TUNE_WRITE);
    XIT_CHECK_INT(preamble[21].data[0], 0x67);
    XIT_CHECK_INT(preamble[21].data[1], 0x00);

    XIT_CHECK_INT(tune[0].op, XIT_TUNE_WRITE);
    XIT_CHECK_INT(tune[0].addr, 0x03C0);
    XIT_CHECK_INT(tune[0].len, 18);
    XIT_CHECK_INT(tune[0].freq_off, 9);
    XIT_CHECK_INT(tune[0].data[0], 0x68);
    XIT_CHECK_INT(tune[0].data[1], 0x00);
    XIT_CHECK_INT(tune[0].data[8], 0x1B);
    XIT_CHECK_INT(tune[0].data[12], 0xFF);

    XIT_CHECK_INT(postamble[0].addr, 0x03C0);
    XIT_CHECK_INT(postamble[0].data[0], 0x88);
    /* [CCP-11] The two captured 0xf424 toggles bracket the postamble's own A9
     * write: steps 6 and 8 are one-byte cmd 0x01 XDATA writes carrying 01 / 00,
     * and step 7 between them is 0x03c8 <- A9. */
    XIT_CHECK_INT(postamble[6].op, XIT_TUNE_XDATA);
    XIT_CHECK_INT(postamble[6].addr, 0xF424);
    XIT_CHECK_INT(postamble[6].len, 1);
    XIT_CHECK_INT(postamble[6].data[0], 0x01);
    XIT_CHECK_INT(postamble[7].op, XIT_TUNE_WRITE);
    XIT_CHECK_INT(postamble[7].addr, 0x03C8);
    XIT_CHECK_INT(postamble[7].len, 1);
    XIT_CHECK_INT(postamble[7].data[0], 0xA9);
    XIT_CHECK_INT(postamble[8].op, XIT_TUNE_XDATA);
    XIT_CHECK_INT(postamble[8].addr, 0xF424);
    XIT_CHECK_INT(postamble[8].len, 1);
    XIT_CHECK_INT(postamble[8].data[0], 0x00);
    XIT_CHECK_INT(postamble[9].op, XIT_TUNE_READ);
    XIT_CHECK_INT(postamble[9].addr, 0x03C8);
    XIT_CHECK_INT(postamble[11].len, 2);
    XIT_CHECK_INT(postamble[11].data[0], 0xC3);
    XIT_CHECK_INT(postamble[11].data[1], 0x00);
}

TEST_CASE(satellite_tune_table)
{
    const struct xit_tune_step *script;
    size_t count = 0;

    script = xit_sat_script(&count);
    XIT_CHECK(script != NULL);
    XIT_CHECK_INT(count, 17);

    XIT_CHECK_INT(script[0].op, XIT_TUNE_WRITE);
    XIT_CHECK_INT(script[0].addr, 0x03CC);
    XIT_CHECK_INT(script[0].len, 2);
    XIT_CHECK_INT(script[0].data[0], 0x08);
    XIT_CHECK_INT(script[0].data[1], 0x01);

    /* The constant 9-byte satellite mode word, [A 9.4]. */
    XIT_CHECK_INT(script[6].addr, 0x03C0);
    XIT_CHECK_INT(script[6].len, 9);
    XIT_CHECK_INT(script[6].data[0], 0x04);
    XIT_CHECK_INT(script[6].data[1], 0x84);
    XIT_CHECK_INT(script[6].data[2], 0x40);
    XIT_CHECK_INT(script[6].data[3], 0x01);
    XIT_CHECK_INT(script[6].data[4], 0x8A);
    XIT_CHECK_INT(script[6].data[5], 0x38);
    XIT_CHECK_INT(script[6].data[6], 0x1E);
    XIT_CHECK_INT(script[6].data[7], 0x02);
    XIT_CHECK_INT(script[6].data[8], 0x24);

    /* The frequency write: 8 bytes, LE24 at offset 2, [A 9.2]. */
    XIT_CHECK_INT(script[13].addr, 0x03C0);
    XIT_CHECK_INT(script[13].len, 8);
    XIT_CHECK_INT(script[13].freq_off, 2);
    XIT_CHECK_INT(script[13].data[0], 0x0F);
    XIT_CHECK_INT(script[13].data[1], 0x16);
    XIT_CHECK_INT(script[13].data[5], 0xFF);
    XIT_CHECK_INT(script[13].data[6], 0x00);
    XIT_CHECK_INT(script[13].data[7], 0x01);

    XIT_CHECK_INT(script[16].addr, 0x03CC);
    XIT_CHECK_INT(script[16].data[0], 0x08);
    XIT_CHECK_INT(script[16].data[1], 0x00);
}

/* [CCP-10] The fixed 9-step satellite postamble: the tail both BS captures
 * carry after the script's last step (0x03cc = 08 00). As of BRIEF-CCP11 it is
 * exactly the tail of the terrestrial postamble, which now carries the same two
 * one-byte XDATA toggles of 0xf424 bracketing its own A9 write. */
TEST_CASE(satellite_postamble_table)
{
    const struct xit_tune_step *post;
    size_t count = 0;
    size_t i;

    post = xit_sat_postamble(&count);
    XIT_CHECK(post != NULL);
    XIT_CHECK_INT(count, 9);

    XIT_CHECK_INT(post[0].op, XIT_TUNE_WRITE);
    XIT_CHECK_INT(post[0].addr, 0x03C8);
    XIT_CHECK_INT(post[0].len, 2);
    XIT_CHECK_INT(post[0].data[0], 0x00);
    XIT_CHECK_INT(post[0].data[1], 0x00);

    XIT_CHECK_INT(post[1].op, XIT_TUNE_WRITE);
    XIT_CHECK_INT(post[1].addr, 0x03C8);
    XIT_CHECK_INT(post[1].len, 2);
    XIT_CHECK_INT(post[1].data[0], 0xFE);
    XIT_CHECK_INT(post[1].data[1], 0x01);

    XIT_CHECK_INT(post[2].op, XIT_TUNE_WRITE);
    XIT_CHECK_INT(post[2].addr, 0x03C8);
    XIT_CHECK_INT(post[2].len, 2);
    XIT_CHECK_INT(post[2].data[0], 0x00);
    XIT_CHECK_INT(post[2].data[1], 0x00);

    /* The two XDATA toggles are cmd 0x01 WRITE_MEM, not 0x2b register writes
     * to 0xf424 (BRIEF-CCP9's form, same as the terrestrial preamble). */
    XIT_CHECK_INT(post[3].op, XIT_TUNE_XDATA);
    XIT_CHECK_INT(post[3].addr, 0xF424);
    XIT_CHECK_INT(post[3].len, 1);
    XIT_CHECK_INT(post[3].data[0], 0x01);

    XIT_CHECK_INT(post[4].op, XIT_TUNE_WRITE);
    XIT_CHECK_INT(post[4].addr, 0x03C8);
    XIT_CHECK_INT(post[4].len, 1);
    XIT_CHECK_INT(post[4].data[0], 0xA9);

    XIT_CHECK_INT(post[5].op, XIT_TUNE_XDATA);
    XIT_CHECK_INT(post[5].addr, 0xF424);
    XIT_CHECK_INT(post[5].len, 1);
    XIT_CHECK_INT(post[5].data[0], 0x00);

    XIT_CHECK_INT(post[6].op, XIT_TUNE_READ);
    XIT_CHECK_INT(post[6].addr, 0x03C8);
    XIT_CHECK_INT(post[6].len, 1);

    XIT_CHECK_INT(post[7].op, XIT_TUNE_WRITE);
    XIT_CHECK_INT(post[7].addr, 0x03C8);
    XIT_CHECK_INT(post[7].len, 2);
    XIT_CHECK_INT(post[7].data[0], 0x00);
    XIT_CHECK_INT(post[7].data[1], 0x00);

    XIT_CHECK_INT(post[8].op, XIT_TUNE_WRITE);
    XIT_CHECK_INT(post[8].addr, 0x03C8);
    XIT_CHECK_INT(post[8].len, 2);
    XIT_CHECK_INT(post[8].data[0], 0xC3);
    XIT_CHECK_INT(post[8].data[1], 0x00);

    /* No postamble step carries a frequency field. */
    for (i = 0; i < count; i++) {
        XIT_CHECK_INT(post[i].freq_off, 0xFF);
        if (post[i].op != XIT_TUNE_READ) {
            XIT_CHECK(post[i].data != NULL);
        }
    }
}

TEST_MAIN_BEGIN()
    RUN(firmware_block_table);
    RUN(init_step_table);
    RUN(terrestrial_tune_tables);
    RUN(satellite_tune_table);
    RUN(satellite_postamble_table);
TEST_MAIN_END()
