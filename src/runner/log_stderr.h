/* log_stderr.h - human-readable rendering of core log events. */
#ifndef XIT_LOG_STDERR_H
#define XIT_LOG_STDERR_H

#ifdef __cplusplus
extern "C" {
#endif

/* Installs the core log hook, writing to stderr. `verbose` enables per-command
 * lines; without it only errors and retries are printed. */
void xit_log_stderr_install(int verbose);

#ifdef __cplusplus
}
#endif

#endif /* XIT_LOG_STDERR_H */
