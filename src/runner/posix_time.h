/* posix_time.h - the only place in this tree that reads a clock or sleeps. */
#ifndef XIT_POSIX_TIME_H
#define XIT_POSIX_TIME_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Monotonic milliseconds since an unspecified epoch. Never goes backwards. */
uint32_t xit_posix_now_ms(void);

/* Monotonic microseconds since an unspecified epoch. Never goes backwards.
 * [PROBE-READS] Added for the 0xF424 watch: at the highest transport rate a
 * poll can complete inside one millisecond, so ms timestamps would collapse
 * distinct intervals onto the same value. */
uint64_t xit_posix_now_us(void);

/* Sleeps at least `ms` milliseconds. */
void xit_posix_sleep_ms(uint32_t ms);

#ifdef __cplusplus
}
#endif

#endif /* XIT_POSIX_TIME_H */
