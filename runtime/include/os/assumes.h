#ifndef ALCHEMY_OS_ASSUMES_H
#define ALCHEMY_OS_ASSUMES_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef void (*os_crash_callback_t)(const char *);
extern os_crash_callback_t _os_crash_callback;
void _os_crash(const char *);
char *_os_assert_log(uint64_t);
static inline os_crash_callback_t os_get_crash_callback(void) { return _os_crash_callback; }
static inline void os_set_crash_callback(os_crash_callback_t callback) { _os_crash_callback = callback; }
#ifdef __cplusplus
}
#endif
/* The callback runs synchronously. A returning callback leaves termination to
 * the caller of _os_crash, as in the Darwin single-message interface. */
#define os_crash(message) do { _os_crash(message); __builtin_trap(); } while (0)
#define os_assert(condition) do { if (!(condition)) os_crash(_os_assert_log(0)); } while (0)
#define os_crash_redirect(callback) \
    static void __attribute__((constructor)) __alchemy_install_crash_callback(void) { os_set_crash_callback(callback); }
#endif
