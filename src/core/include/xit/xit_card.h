/* xit_card.h - raw, OPAQUE card transport (commands 0x33 / 0x34).
 *
 * This is a byte pipe and nothing more. There is NO APDU, NO T=1, NO NAD/PCB/LRC,
 * NO key or session field, NO reset/power command and NO notion of a card being
 * present. The B-CAS/T=1 framing is undecoded [V1 2], [RA U1], [RA R8]; inventing
 * it here would corrupt a live card channel, so it is deliberately absent.
 * See docs/IMPLEMENTATION-NOTES.md section 5.
 *
 * Observed transport facts [V1 2.1], [V1A]:
 *  - 0x33 carries a single length byte: the number of bytes requested;
 *  - 0x34 carries a length byte followed by that many opaque bytes;
 *  - the reply is normally as long as the request (151/151 and 90/90 checked) but
 *    NOT always: the BS capture shows one 13-request/14-response exchange, so the
 *    reply length is reported, never assumed.
 */
#ifndef XIT_CARD_H
#define XIT_CARD_H

#include <stddef.h>
#include <stdint.h>

#include "xit/xit_device.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Static frame-buffer bounds implied by XIT_FRAME_MAX. They are limits of this
 * implementation's frame buffer, NOT protocol limits, and were never exceeded in
 * the captures (largest observed: 48-byte read reply, 40-byte write). */
#define XIT_CARD_MAX_READ 57u
#define XIT_CARD_MAX_WRITE 57u

/* Reads `*n` opaque bytes from the card channel.
 * On entry `*n` is the number of bytes to request (1..XIT_CARD_MAX_READ).
 * On success `*n` is the number of payload bytes actually returned and those bytes
 * are copied into `buf`. If the reply is longer than `cap`, XIT_ERR_SPACE is
 * returned and `*n` reports the length that would have been needed.
 * Returns XIT_OK, XIT_ERR_ARG, XIT_ERR_RANGE, XIT_ERR_SPACE or a device error. */
int xit_card_read(struct xit_device *dev, uint8_t *buf, size_t cap, size_t *n);

/* Writes `n` opaque bytes (1..XIT_CARD_MAX_WRITE) to the card channel. There is no
 * response payload to interpret; a successful exchange means the device accepted
 * the frame with status 0. */
int xit_card_write(struct xit_device *dev, const uint8_t *buf, size_t n);

#ifdef __cplusplus
}
#endif

#endif /* XIT_CARD_H */
