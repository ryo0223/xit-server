/* xit_tuneconv.c - BRIEF-CCP7: replay the tune-span card conversation.
 *
 * The table accessors and the executor live here, apart from src/core/xit_tune.c,
 * so the pre-tune path gains exactly one call site and no new behaviour of its
 * own. The data comes from the generated table (see
 * src/core/generated/tuneconv/); this file only walks it and never re-frames,
 * re-addresses or otherwise "corrects" captured bytes.
 */
#include "xit/xit_tuneconv.h"

#include <stddef.h>
#include <stdint.h>

#include "xit/xit_config.h"
#include "xit/xit_device.h"
#include "xit/xit_frame.h"
#include "xit/xit_log.h"
#include "xit/xit_protocol.h" /* [CCP-13] command bytes for the live driver */

/* Emitted by tools/ccp7_extract.py: the two conversation tables, their counts
 * and the generated insert indices. */
#include "xit_tuneconv_generated.h"

/* The one place the enum is mapped to a table. XIT_TUNE_CONV_OFF and any value
 * outside the enum have no table, which is what makes the flag inert by
 * construction rather than by a conditional in the caller. */
static const struct xit_tuneconv_step *conv_table(enum xit_tune_conv conv,
                                                  size_t *count)
{
    switch (conv) {
    case XIT_TUNE_CONV_TERR:
        if (count != NULL) {
            *count = (size_t)XIT_TUNECONV_TERR_STEP_COUNT;
        }
        return xit_tuneconv_terr_table;
    case XIT_TUNE_CONV_BS:
        if (count != NULL) {
            *count = (size_t)XIT_TUNECONV_BS_STEP_COUNT;
        }
        return xit_tuneconv_bs_table;
    default:
        if (count != NULL) {
            *count = 0u;
        }
        return NULL;
    }
}

const struct xit_tuneconv_step *xit_tuneconv_steps(enum xit_tune_conv conv,
                                                   size_t *count)
{
    return conv_table(conv, count);
}

size_t xit_tuneconv_insert_index(enum xit_tune_conv conv)
{
    switch (conv) {
    case XIT_TUNE_CONV_TERR:
        return (size_t)XIT_TUNECONV_TERR_INSERT_INDEX;
    case XIT_TUNE_CONV_BS:
    case XIT_TUNE_CONV_LIVE_BS:
        return (size_t)XIT_TUNECONV_BS_INSERT_INDEX;
    case XIT_TUNE_CONV_LIVE_TERR:
        return (size_t)XIT_TUNECONV_TERR_INSERT_INDEX;
    default:
        return (size_t)-1; /* no conversation, no insert point */
    }
}

/* BRIEF-CCP7: the optional response sink, process-wide like the CCP-6 one in
 * xit_replay.c and installed once before the run. The core takes no locks,
 * allocates nothing and never formats text (no stdio in the core). */
static xit_replay_response_fn g_conv_log;
static void *g_conv_log_ctx;

void xit_tuneconv_set_response_log(xit_replay_response_fn fn, void *ctx)
{
    g_conv_log = fn;
    g_conv_log_ctx = ctx;
}

/* [CCP-13] The live counter-driven driver, defined at the end of this file. */
static int xit_tuneconv_run_live(struct xit_device *dev, enum xit_tune_conv conv);

int xit_tuneconv_run(struct xit_device *dev, enum xit_tune_conv conv)
{
    const struct xit_tuneconv_step *steps;
    size_t count = 0u;
    size_t i;
    int report;

    if (dev == NULL) {
        return XIT_ERR_ARG;
    }
    if (conv == XIT_TUNE_CONV_LIVE_TERR || conv == XIT_TUNE_CONV_LIVE_BS) {
        return xit_tuneconv_run_live(dev, conv);
    }
    steps = conv_table(conv, &count);
    if (steps == NULL || count == 0u) {
        return XIT_ERR_ARG; /* OFF, out of range, or a table missing from the build */
    }

    /* The payload is only copied out of the command engine when the host
     * installed a sink; otherwise this runs exactly the session-open replay's
     * data == NULL path. */
    report = (g_conv_log != NULL) ? 1 : 0;

    for (i = 0u; i < count; i++) {
        const struct xit_tuneconv_step *st = &steps[i];
        uint8_t frame[XIT_FRAME_MAX];
        uint8_t payload[XIT_FRAME_MAX];
        size_t payload_len = 0u;
        size_t frame_len;
        int rc;

        if (st->args == NULL) {
            xit_log_event(XIT_LOG_ERROR, XIT_ERR_ARG, (int)i);
            return XIT_ERR_ARG;
        }

        /* Build first, exactly as the session-open replay does, so a malformed
         * row fails before anything reaches the wire; the transport then frames
         * the identical bytes with the same running sequence byte. */
        frame_len = xit_frame_build(frame, sizeof(frame), st->cmd, dev->next_seq,
                                    st->args, (size_t)st->args_len);
        if (frame_len == 0u) {
            rc = XIT_ERR_ARG;
        } else if (report != 0) {
            /* The buffer is the full frame bound, so a legal payload cannot fail
             * with XIT_ERR_SPACE and the returned rc is the same as below. */
            rc = xit_device_cmd(dev, st->cmd, st->args, (size_t)st->args_len,
                                payload, sizeof(payload), &payload_len);
        } else {
            /* data == NULL: the response payload is discarded, not inspected. */
            rc = xit_device_cmd(dev, st->cmd, st->args, (size_t)st->args_len,
                                NULL, 0u, NULL);
        }

        if (rc != XIT_OK) {
            /* A non-zero response status is XIT_ERR_STATUS with the byte in
             * dev->last_status; a transport error is that error. Either way the
             * conversation stops here: no frame may be skipped, retried or
             * reordered, and no response line is reported for it (the CCP-5
             * `last response` diagnostic owns the refusal frame). */
            xit_log_event(XIT_LOG_ERROR, rc, (int)i);
            return rc;
        }

        if (report != 0) {
            g_conv_log(g_conv_log_ctx, i, st->cmd,
                       (payload_len != 0u) ? payload : NULL, payload_len);
        }
    }
    return XIT_OK;
}

/* ------------------------------------------------------------------ */
/* [CCP-13] The live counter-driven conversation (PCAP-ANALYSIS-R5).   */
/*                                                                     */
/* The vendor host does not replay lengths: it polls the XDATA 0x4956  */
/* fill counter and stages each card read at the size the card         */
/* offers. This driver performs that protocol procedurally. The only   */
/* captured constants are the two 9-byte CARD_WRITE payloads and the   */
/* two message sizes per band (R5 sections 2.1/2.2: sizes 62 then 20   */
/* on both bands) and the trailing doorbell-block count of the CCP-7   */
/* segment, so the tune span's tail is unchanged. Response payloads    */
/* are live card data: reported through the conversation sink when     */
/* one is installed, never inspected or compared. The first error      */
/* aborts the conversation, exactly as in the verbatim walk; counter   */
/* polls repeat by design, because that repetition IS the protocol.    */
/* ------------------------------------------------------------------ */

struct xit_conv_live_params {
    uint8_t wr_a[9];      /* round A CARD_WRITE payload                  */
    uint8_t wr_b[9];      /* round B CARD_WRITE payload                  */
    uint16_t size_a;      /* round A message size (after the 3B header)  */
    uint16_t size_b;      /* round B message size (after the 3B header)  */
    unsigned int trail;   /* trailing doorbell blocks (CCP-7 segment)    */
};

static const struct xit_conv_live_params xit_conv_live_terr = {
    {0xcfu, 0x29u, 0xd8u, 0x94u, 0x1bu, 0x26u, 0x69u, 0x9bu, 0x80u},
    {0x9fu, 0x49u, 0xd9u, 0x2bu, 0x26u, 0xa0u, 0x5cu, 0x65u, 0xecu},
    62u, 20u, 10u
};

static const struct xit_conv_live_params xit_conv_live_bs = {
    {0x80u, 0x00u, 0xb2u, 0x50u, 0xabu, 0xc5u, 0xeeu, 0x90u, 0xdeu},
    {0xa7u, 0x88u, 0x49u, 0x52u, 0x55u, 0xfbu, 0x6eu, 0xa4u, 0x21u},
    62u, 20u, 4u
};

/* One live conversation in flight: the device, the running frame index
 * for the response sink, and the sink itself (NULL = no reporting). The
 * tune driver binds the conversation sink installed through
 * xit_tuneconv_set_response_log(); the session driver (CCP-14) receives
 * the replay sink from xit_replay_startup() instead. */
struct xit_conv_live {
    struct xit_device *dev;
    size_t step;
    xit_replay_response_fn sink;
    void *sink_ctx;
};

/* Sends one frame through the normal transport path, captures its
 * response payload, reports it when a sink is installed, and advances
 * the frame index. Mirrors the verbatim walk's per-step semantics, with
 * one deliberate difference: the payload is ALWAYS captured (never the
 * walker's data == NULL discard), because the counter reads act on
 * theirs. That is response-direction only; no wire byte depends on it. */
static int live_cmd(struct xit_conv_live *c, uint8_t cmd, const uint8_t *args,
                    size_t args_len, uint8_t *out, size_t out_cap,
                    size_t *out_len)
{
    uint8_t payload[XIT_FRAME_MAX];
    size_t payload_len = 0u;
    int rc;

    rc = xit_device_cmd(c->dev, cmd, args, args_len, payload, sizeof(payload),
                        &payload_len);
    if (rc != XIT_OK) {
        xit_log_event(XIT_LOG_ERROR, rc, (int)c->step);
        return rc;
    }
    if (c->sink != NULL) {
        c->sink(c->sink_ctx, c->step, cmd,
                (payload_len != 0u) ? payload : NULL, payload_len);
    }
    c->step++;
    if (out_len != NULL) {
        *out_len = payload_len; /* the true response length, copied or not */
    }
    if (out != NULL) {
        size_t n = (payload_len < out_cap) ? payload_len : out_cap;
        size_t i;
        for (i = 0u; i < n; i++) {
            out[i] = payload[i];
        }
    }
    return XIT_OK;
}

static int live_write_mem(struct xit_conv_live *c, uint32_t addr,
                          const uint8_t *data, size_t n)
{
    uint8_t args[6u + 3u];
    size_t i;

    args[0] = (uint8_t)n;
    args[1] = 0x02u; /* XDATA space, as every captured write */
    args[2] = (uint8_t)(addr >> 24);
    args[3] = (uint8_t)(addr >> 16);
    args[4] = (uint8_t)(addr >> 8);
    args[5] = (uint8_t)addr;
    for (i = 0u; i < n; i++) {
        args[6u + i] = data[i];
    }
    return live_cmd(c, XIT_CMD_WRITE_MEM, args, 6u + n, NULL, 0u, NULL);
}

static int live_read_mem(struct xit_conv_live *c, uint32_t addr, uint8_t *buf,
                         size_t n)
{
    uint8_t args[6];
    size_t got = 0u;
    int rc;

    args[0] = (uint8_t)n;
    args[1] = 0x02u;
    args[2] = (uint8_t)(addr >> 24);
    args[3] = (uint8_t)(addr >> 16);
    args[4] = (uint8_t)(addr >> 8);
    args[5] = (uint8_t)addr;
    rc = live_cmd(c, XIT_CMD_READ_MEM, args, sizeof(args), buf, n, &got);
    if (rc != XIT_OK) {
        return rc;
    }
    /* The counter and doorbell reads act on the returned bytes, so a
     * short (or over-long) response must not be read as data: refuse it
     * instead of composing a value from whatever the buffer held. */
    if (got < n) {
        return XIT_ERR_SHORT;
    }
    if (got > n) {
        return XIT_ERR_LENGTH;
    }
    return XIT_OK;
}

/* The 0x4956 fill counter: 2 bytes, big-endian (R5 section 0). */
static int live_counter(struct xit_conv_live *c, uint16_t *value)
{
    uint8_t buf[2];
    int rc;

    rc = live_read_mem(c, 0x00004956u, buf, sizeof(buf));
    if (rc != XIT_OK) {
        return rc;
    }
    *value = (uint16_t)(((uint16_t)buf[0] << 8) | (uint16_t)buf[1]);
    return XIT_OK;
}

/* Polls the counter every 2 ms until it offers at least `min` bytes.
 * The vendor waits for the size instead of assuming readiness; the
 * 1000-poll bound (~2 s plus transfer time) only guards a wedged card.
 *
 * The comparison is SIGNED. The counter is a fill level (R5 section 0:
 * it drops by the bytes read and rises as the card sends), and the
 * first hardware run showed it at 0xFFFD (-3) right after the header
 * read - 3 bytes consumed before the card's arrival accounting caught
 * up. Read as unsigned, that wrapped value passes any gate at once;
 * read as signed it is what it is, a not-yet-filled buffer, and the
 * poll continues until the level reaches the size as a positive value,
 * exactly as the captures show (002a -> 003e). */
static int live_poll_at_least(struct xit_conv_live *c, uint16_t min)
{
    unsigned int i;

    for (i = 0u; i < 1000u; i++) {
        uint16_t value = 0u;
        int rc = live_counter(c, &value);
        if (rc != XIT_OK) {
            return rc;
        }
        if ((int16_t)value >= (int16_t)min) {
            return XIT_OK;
        }
        (void)xit_device_delay(c->dev, 2u);
    }
    return XIT_ERR_TIMEOUT;
}

/* Stages `b1 00 S` at 0x4900 and reads exactly S bytes in chunks of at
 * most 48 (the ASIC staging bound the captures never exceed), with no
 * re-poll between chunks (R5 section 2.1). */
static int live_stage_read(struct xit_conv_live *c, uint16_t size)
{
    uint8_t stage[3];
    uint16_t done = 0u;
    int rc;

    stage[0] = 0xb1u;
    stage[1] = (uint8_t)(size >> 8);
    stage[2] = (uint8_t)size;
    rc = live_write_mem(c, 0x00004900u, stage, sizeof(stage));
    if (rc != XIT_OK) {
        return rc;
    }
    while (done < size) {
        uint16_t left = (uint16_t)(size - done);
        uint8_t chunk = (left > 48u) ? 48u : (uint8_t)left;
        uint8_t arg = chunk;

        rc = live_cmd(c, XIT_CMD_CARD_READ, &arg, 1u, NULL, 0u, NULL);
        if (rc != XIT_OK) {
            return rc;
        }
        done = (uint16_t)(done + chunk);
    }
    return XIT_OK;
}

/* One APDU round: channel select + enable, the write-in, then the
 * counter-gated main message. With `header` set (the 9-byte rounds of
 * both conversations) the fixed 3-byte header comes first: staged
 * without a counter gate, after the one header-gate poll the captures
 * show, and the main message's gate then accounts for it. Without it
 * (the session's 5-byte control round) the response is staged and
 * read whole after its gate. */
static int live_round(struct xit_conv_live *c, const uint8_t *wr,
                      uint8_t wr_len, uint16_t size, int header)
{
    static const uint8_t zero = 0x00u;
    static const uint8_t one = 0x01u;
    uint8_t args[10];
    uint16_t unused = 0u;
    int rc;

    if ((size_t)wr_len > sizeof(args) - 1u) {
        return XIT_ERR_ARG; /* the write-in block buffer holds 9 data bytes */
    }
    rc = live_write_mem(c, 0x00004953u, &zero, 1u);
    if (rc == XIT_OK) {
        rc = live_write_mem(c, 0x00004965u, &one, 1u);
    }
    if (rc != XIT_OK) {
        return rc;
    }
    args[0] = wr_len;
    {
        size_t i;
        for (i = 0u; i < (size_t)wr_len; i++) {
            args[1u + i] = wr[i];
        }
    }
    rc = live_cmd(c, XIT_CMD_CARD_WRITE, args, 1u + (size_t)wr_len, NULL,
                  0u, NULL);
    if (rc != XIT_OK) {
        return rc;
    }
    if (header != 0) {
        rc = live_counter(c, &unused); /* header-gate poll; value not used */
        if (rc != XIT_OK) {
            return rc;
        }
        rc = live_stage_read(c, 3u);
        if (rc != XIT_OK) {
            return rc;
        }
    }
    rc = live_poll_at_least(c, size);
    if (rc != XIT_OK) {
        return rc;
    }
    return live_stage_read(c, size);
}

/* One doorbell block: d8e9=01, d8e8=00, read d8e6 (the captures' poll
 * response is 01; it is live data and is not compared). */
static int live_doorbell(struct xit_conv_live *c)
{
    static const uint8_t zero = 0x00u;
    static const uint8_t one = 0x01u;
    uint8_t buf[1];
    int rc;

    rc = live_write_mem(c, 0x0000d8e9u, &one, 1u);
    if (rc == XIT_OK) {
        rc = live_write_mem(c, 0x0000d8e8u, &zero, 1u);
    }
    if (rc == XIT_OK) {
        rc = live_read_mem(c, 0x0000d8e6u, buf, sizeof(buf));
    }
    return rc;
}

static int xit_tuneconv_run_live(struct xit_device *dev,
                                 enum xit_tune_conv conv)
{
    const struct xit_conv_live_params *p =
        (conv == XIT_TUNE_CONV_LIVE_BS) ? &xit_conv_live_bs
                                        : &xit_conv_live_terr;
    struct xit_conv_live c;
    unsigned int i;
    int rc;

    c.dev = dev;
    c.step = 0u;
    c.sink = g_conv_log;
    c.sink_ctx = g_conv_log_ctx;

    rc = live_doorbell(&c);
    if (rc == XIT_OK) {
        rc = live_round(&c, p->wr_a, 9u, p->size_a, 1);
    }
    if (rc == XIT_OK) {
        rc = live_round(&c, p->wr_b, 9u, p->size_b, 1);
    }
    for (i = 0u; rc == XIT_OK && i < p->trail; i++) {
        rc = live_doorbell(&c);
    }
    return rc;
}

/* ------------------------------------------------------------------ */
/* [CCP-14] The session-open live conversation (R5 section 5).         */
/*                                                                     */
/* Same live rules as the tune conversation above, applied to the      */
/* session-open segment (startup steps 108..156) by xit_replay.c.      */
/* The differences are the APDU set, not the transport rule: a card    */
/* reset + counter-gated ATR round in front, a 5-byte control round    */
/* with no header gate, and the session's own two 9-byte APDU rounds.  */
/* The CARD_WRITE payloads and message sizes below are the session     */
/* capture's (artifacts/ccp4-startup-app.txt steps 133/139/150).       */
/* ------------------------------------------------------------------ */

static const uint8_t xit_session_wr_ctrl[5] = {0x06u, 0xd9u, 0xd6u, 0xefu,
                                               0x9au};
static const uint8_t xit_session_wr_a[9] = {0xbeu, 0x72u, 0x81u, 0xfbu, 0x10u,
                                            0x5bu, 0x03u, 0x5cu, 0xb7u};
static const uint8_t xit_session_wr_b[9] = {0xdcu, 0x41u, 0x3du, 0x18u, 0x9au,
                                            0xf0u, 0xffu, 0x15u, 0x52u};

/* The seven fixed channel-setup writes of steps 115..121, in order. */
static const struct {
    uint16_t addr;
    uint8_t value;
} xit_session_setup_writes[7] = {
    {0xd8c5u, 0x01u}, {0xd8c4u, 0x01u}, {0xd8c3u, 0x00u}, {0xd8b0u, 0x01u},
    {0xd8b1u, 0x01u}, {0xd8afu, 0x00u}, {0xd8afu, 0x01u}
};

static int live_ctrl35(struct xit_conv_live *c, uint8_t arg)
{
    return live_cmd(c, XIT_CMD_CTRL35, &arg, 1u, NULL, 0u, NULL);
}

int xit_sessionconv_run_live(struct xit_device *dev,
                             xit_replay_response_fn fn, void *ctx,
                             size_t base_index)
{
    struct xit_conv_live c;
    size_t i;
    int rc;

    if (dev == NULL) {
        return XIT_ERR_ARG;
    }
    c.dev = dev;
    c.step = base_index;
    c.sink = fn;
    c.sink_ctx = ctx;

    /* Steps 108..113: two doorbell blocks. */
    rc = live_doorbell(&c);
    if (rc == XIT_OK) {
        rc = live_doorbell(&c);
    }
    /* Step 114 + steps 115..121: card reset, then the setup writes. */
    if (rc == XIT_OK) {
        rc = live_ctrl35(&c, 0x00u);
    }
    for (i = 0u; rc == XIT_OK && i < 7u; i++) {
        rc = live_write_mem(&c, (uint32_t)xit_session_setup_writes[i].addr,
                            &xit_session_setup_writes[i].value, 1u);
    }
    /* ATR round: the counter gates the 13-byte read; then reset release. */
    if (rc == XIT_OK) {
        rc = live_poll_at_least(&c, 13u);
    }
    if (rc == XIT_OK) {
        rc = live_stage_read(&c, 13u);
    }
    if (rc == XIT_OK) {
        rc = live_ctrl35(&c, 0x01u);
    }
    /* Control round (5 bytes, no header), then the two APDU rounds. */
    if (rc == XIT_OK) {
        rc = live_round(&c, xit_session_wr_ctrl, 5u, 5u, 0);
    }
    if (rc == XIT_OK) {
        rc = live_round(&c, xit_session_wr_a, 9u, 62u, 1);
    }
    if (rc == XIT_OK) {
        rc = live_round(&c, xit_session_wr_b, 9u, 20u, 1);
    }
    return rc;
}
