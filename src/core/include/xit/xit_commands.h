/* xit_commands.h - typed frame constructors for every observed command code.
 *
 * Each constructor builds ONE OUT frame into the caller's buffer and returns the
 * total frame length, or 0 when the arguments do not fit (capacity, length range).
 * No allocation, no state: the sequence byte is supplied by the caller (the device
 * layer owns sequence allocation).
 *
 * Argument shapes are taken from the capture examples in
 * docs/XIT-SQR100-usb-analysis.md section 4 and VERIFY-1.md section 2. Where the
 * analysis only ever observed one value of a field (the 0x00/0x01 space byte, the
 * 0x04 space byte, the 0x29 bytes 4..6), the constructor takes no such parameter:
 * passing a different value would be inventing protocol bytes.
 */
#ifndef XIT_COMMANDS_H
#define XIT_COMMANDS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 0x00 - read n bytes of XDATA at a 32-bit address, space fixed 0x02. [A 4.1] */
size_t xit_cmd_read_mem(uint8_t *out, size_t cap, uint8_t seq, uint8_t n,
                        uint32_t addr);

/* 0x01 - write n bytes of XDATA at a 32-bit address, space fixed 0x02. [A 4.2] */
size_t xit_cmd_write_mem(uint8_t *out, size_t cap, uint8_t seq, uint32_t addr,
                         const uint8_t *data, size_t n);

/* 0x04 - single-byte read from "space 1" with a 24-bit address. [A 4.3] */
size_t xit_cmd_read_space1(uint8_t *out, size_t cap, uint8_t seq, uint8_t n,
                           uint32_t addr24);

/* 0x22 - one data byte. The meaning is a hypothesis; the frame is captured. [A 4.4] */
size_t xit_cmd_ctrl22(uint8_t *out, size_t cap, uint8_t seq, uint8_t value);

/* 0x23 - no data. Meaning a hypothesis; the frame is captured. [A 4.4] */
size_t xit_cmd_ctrl23(uint8_t *out, size_t cap, uint8_t seq);

/* 0x29 - block write: bytes 4..6 are 03 00 00, then flag, 16-bit address and the
 * payload. payload length is frame_len-12, so short blocks are legal (22 and 4
 * bytes were captured). [A 4.5], [V1 1.1] */
size_t xit_cmd_block_write(uint8_t *out, size_t cap, uint8_t seq, uint8_t flag,
                           uint16_t addr, const uint8_t *payload, size_t n);

/* 0x2a - register read of n bytes from a 16-bit address. [A 4.6] */
size_t xit_cmd_reg_read(uint8_t *out, size_t cap, uint8_t seq, uint8_t n,
                        uint16_t addr);

/* 0x2b - register write of n bytes to a 16-bit address. [A 4.7] */
size_t xit_cmd_reg_write(uint8_t *out, size_t cap, uint8_t seq, uint16_t addr,
                         const uint8_t *data, size_t n);

/* 0x33 - card read of n opaque bytes. NO APDU/T=1 semantics: n is the only field
 * besides the header. [V1 2.1], docs/IMPLEMENTATION-NOTES.md section 5. */
size_t xit_cmd_card_read(uint8_t *out, size_t cap, uint8_t seq, uint8_t n);

/* 0x34 - card write of n opaque bytes. NO APDU/T=1 semantics. [V1 2.1] */
size_t xit_cmd_card_write(uint8_t *out, size_t cap, uint8_t seq,
                          const uint8_t *data, size_t n);

/* 0x35 / 0x37 - one data byte each. Semantics UNKNOWN (card power/reset/clock is a
 * hypothesis, [V1 2.2]); provided only so a captured byte can be replayed. [A 4.9] */
size_t xit_cmd_ctrl35(uint8_t *out, size_t cap, uint8_t seq, uint8_t value);
size_t xit_cmd_ctrl37(uint8_t *out, size_t cap, uint8_t seq, uint8_t value);

#ifdef __cplusplus
}
#endif

#endif /* XIT_COMMANDS_H */
