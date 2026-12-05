/* xit_commands.c - frame constructors, one per observed command code.
 *
 * Every byte written here comes from a capture example quoted in the analysis or in
 * VERIFY-1; no field value is invented. See xit_commands.h for the per-command
 * evidence and docs/IMPLEMENTATION-NOTES.md for the unknown fields that are fixed
 * rather than parameterised.
 */
#include "xit/xit_commands.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "xit/xit_config.h"
#include "xit/xit_frame.h"
#include "xit/xit_protocol.h"

/* Largest argument block any constructor may produce. */
#define CMD_ARGS_CAP XIT_ARGS_MAX

static size_t emit(uint8_t *out, size_t cap, uint8_t cmd, uint8_t seq,
                   const uint8_t *args, size_t args_len)
{
    return xit_frame_build(out, cap, cmd, seq, args, args_len);
}

size_t xit_cmd_read_mem(uint8_t *out, size_t cap, uint8_t seq, uint8_t n,
                        uint32_t addr)
{
    uint8_t args[6];

    if (n == 0u || (size_t)n > (CMD_ARGS_CAP - 6u)) {
        return 0u;
    }
    args[0] = n;
    args[1] = XIT_MEM_SPACE;
    args[2] = (uint8_t)(addr >> 24);
    args[3] = (uint8_t)(addr >> 16);
    args[4] = (uint8_t)(addr >> 8);
    args[5] = (uint8_t)(addr & 0xFFu);
    return emit(out, cap, XIT_CMD_READ_MEM, seq, args, sizeof(args));
}

size_t xit_cmd_write_mem(uint8_t *out, size_t cap, uint8_t seq, uint32_t addr,
                         const uint8_t *data, size_t n)
{
    uint8_t args[CMD_ARGS_CAP];

    if (data == NULL || n == 0u || n > (CMD_ARGS_CAP - 6u)) {
        return 0u;
    }
    args[0] = (uint8_t)n;
    args[1] = XIT_MEM_SPACE;
    args[2] = (uint8_t)(addr >> 24);
    args[3] = (uint8_t)(addr >> 16);
    args[4] = (uint8_t)(addr >> 8);
    args[5] = (uint8_t)(addr & 0xFFu);
    (void)memcpy(&args[6], data, n);
    return emit(out, cap, XIT_CMD_WRITE_MEM, seq, args, 6u + n);
}

size_t xit_cmd_read_space1(uint8_t *out, size_t cap, uint8_t seq, uint8_t n,
                           uint32_t addr24)
{
    uint8_t args[5];

    if (n == 0u || addr24 > 0xFFFFFFu) {
        return 0u;
    }
    args[0] = n;
    args[1] = XIT_SP1_SPACE;
    args[2] = (uint8_t)(addr24 >> 16);
    args[3] = (uint8_t)(addr24 >> 8);
    args[4] = (uint8_t)(addr24 & 0xFFu);
    return emit(out, cap, XIT_CMD_READ_SP1, seq, args, sizeof(args));
}

size_t xit_cmd_ctrl22(uint8_t *out, size_t cap, uint8_t seq, uint8_t value)
{
    uint8_t args[1];

    args[0] = value;
    return emit(out, cap, XIT_CMD_CTRL22, seq, args, sizeof(args));
}

size_t xit_cmd_ctrl23(uint8_t *out, size_t cap, uint8_t seq)
{
    return emit(out, cap, XIT_CMD_CTRL23, seq, NULL, 0u);
}

size_t xit_cmd_block_write(uint8_t *out, size_t cap, uint8_t seq, uint8_t flag,
                           uint16_t addr, const uint8_t *payload, size_t n)
{
    uint8_t args[CMD_ARGS_CAP];

    if (payload == NULL || n == 0u || n > (CMD_ARGS_CAP - 6u)) {
        return 0u;
    }
    args[0] = XIT_BLOCK_HDR0;
    args[1] = XIT_BLOCK_HDR1;
    args[2] = XIT_BLOCK_HDR2;
    args[3] = flag;
    args[4] = (uint8_t)(addr >> 8);
    args[5] = (uint8_t)(addr & 0xFFu);
    (void)memcpy(&args[6], payload, n);
    return emit(out, cap, XIT_CMD_BLOCK_WR, seq, args, 6u + n);
}

size_t xit_cmd_reg_read(uint8_t *out, size_t cap, uint8_t seq, uint8_t n,
                        uint16_t addr)
{
    uint8_t args[3];

    if (n == 0u) {
        return 0u;
    }
    args[0] = n;
    args[1] = (uint8_t)(addr >> 8);
    args[2] = (uint8_t)(addr & 0xFFu);
    return emit(out, cap, XIT_CMD_REG_READ, seq, args, sizeof(args));
}

size_t xit_cmd_reg_write(uint8_t *out, size_t cap, uint8_t seq, uint16_t addr,
                         const uint8_t *data, size_t n)
{
    uint8_t args[CMD_ARGS_CAP];

    if (data == NULL || n == 0u || n > (CMD_ARGS_CAP - 3u)) {
        return 0u;
    }
    args[0] = (uint8_t)n;
    args[1] = (uint8_t)(addr >> 8);
    args[2] = (uint8_t)(addr & 0xFFu);
    (void)memcpy(&args[3], data, n);
    return emit(out, cap, XIT_CMD_REG_WRITE, seq, args, 3u + n);
}

size_t xit_cmd_card_read(uint8_t *out, size_t cap, uint8_t seq, uint8_t n)
{
    uint8_t args[1];

    if (n == 0u) {
        return 0u;
    }
    args[0] = n;
    return emit(out, cap, XIT_CMD_CARD_READ, seq, args, sizeof(args));
}

size_t xit_cmd_card_write(uint8_t *out, size_t cap, uint8_t seq,
                          const uint8_t *data, size_t n)
{
    uint8_t args[CMD_ARGS_CAP];

    if (data == NULL || n == 0u || n > (CMD_ARGS_CAP - 1u)) {
        return 0u;
    }
    args[0] = (uint8_t)n;
    (void)memcpy(&args[1], data, n);
    return emit(out, cap, XIT_CMD_CARD_WRITE, seq, args, 1u + n);
}

size_t xit_cmd_ctrl35(uint8_t *out, size_t cap, uint8_t seq, uint8_t value)
{
    uint8_t args[1];

    args[0] = value;
    return emit(out, cap, XIT_CMD_CTRL35, seq, args, sizeof(args));
}

size_t xit_cmd_ctrl37(uint8_t *out, size_t cap, uint8_t seq, uint8_t value)
{
    uint8_t args[1];

    args[0] = value;
    return emit(out, cap, XIT_CMD_CTRL37, seq, args, sizeof(args));
}
