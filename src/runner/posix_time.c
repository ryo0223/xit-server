/* posix_time.c - monotonic clock and sleep for the runner and the backends.
 *
 * This is deliberately outside the core: the portable core has no time source and
 * takes delays as table data through the transport's delay hook.
 */
#define _POSIX_C_SOURCE 200809L

#include "posix_time.h"

#include <errno.h>
#include <time.h>

uint32_t xit_posix_now_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint32_t)((uint64_t)ts.tv_sec * 1000ull +
                      (uint64_t)(ts.tv_nsec / 1000000L));
}

uint64_t xit_posix_now_us(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)(ts.tv_nsec / 1000L);
}

void xit_posix_sleep_ms(uint32_t ms)
{
    struct timespec req;
    struct timespec rem;

    req.tv_sec = (time_t)(ms / 1000u);
    req.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&req, &rem) != 0 && errno == EINTR) {
        req = rem;
    }
}
