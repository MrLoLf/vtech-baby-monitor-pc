#ifndef VTECH_NATIVE_H
#define VTECH_NATIVE_H

#ifdef __cplusplus
extern "C" {
#endif

/* Run one camera stream in the current process.
 * Video is written to stdout; diagnostics go to stderr. */
int vtech_bridge_run(const char *uid, const char *password, int duration);

#ifdef __cplusplus
}
#endif

#endif
