/* xit_card.c - raw opaque card read/write. No protocol semantics, by design. */
#include "xit/xit_card.h"

#include <stddef.h>
#include <stdint.h>

#include "xit/xit_config.h"
#include "xit/xit_protocol.h"

int xit_card_read(struct xit_device *dev, uint8_t *buf, size_t cap, size_t *n)
{
    uint8_t args[1];
    size_t want;
    size_t got = 0u;
    int rc;

    if (dev == NULL || buf == NULL || n == NULL) {
        return XIT_ERR_ARG;
    }
    want = *n;
    if (want == 0u || want > (size_t)XIT_CARD_MAX_READ) {
        return XIT_ERR_RANGE;
    }
    if (cap < want) {
        return XIT_ERR_SPACE;
    }

    args[0] = (uint8_t)want;
    rc = xit_device_cmd(dev, XIT_CMD_CARD_READ, args, sizeof(args), buf, cap,
                        &got);
    if (rc != XIT_OK) {
        /* Report the needed length even when the copy did not happen. */
        *n = got;
        return rc;
    }
    *n = got;
    return XIT_OK;
}

int xit_card_write(struct xit_device *dev, const uint8_t *buf, size_t n)
{
    uint8_t args[XIT_CARD_MAX_WRITE + 1u];

    if (dev == NULL || buf == NULL) {
        return XIT_ERR_ARG;
    }
    if (n == 0u || n > (size_t)XIT_CARD_MAX_WRITE) {
        return XIT_ERR_RANGE;
    }

    args[0] = (uint8_t)n;
    {
        size_t i;

        for (i = 0u; i < n; i++) {
            args[1u + i] = buf[i];
        }
    }
    return xit_device_cmd(dev, XIT_CMD_CARD_WRITE, args, 1u + n, NULL, 0u, NULL);
}
