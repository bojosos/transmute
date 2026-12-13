#ifndef ALCHEMY_OS_SIGNPOST_H
#define ALCHEMY_OS_SIGNPOST_H
#include <os/log.h>

typedef uint64_t os_signpost_id_t;
typedef enum : uint8_t {
    OS_SIGNPOST_EVENT = 0, OS_SIGNPOST_INTERVAL_BEGIN = 1, OS_SIGNPOST_INTERVAL_END = 2
} os_signpost_type_t;
#define OS_SIGNPOST_ID_NULL UINT64_C(0)
#define OS_SIGNPOST_ID_INVALID UINT64_MAX
#define OS_SIGNPOST_ID_EXCLUSIVE UINT64_C(0xEEEEB0B5B2B2EEEE)

#ifdef __cplusplus
extern "C" {
#endif
bool os_signpost_enabled(os_log_t log);
os_signpost_id_t os_signpost_id_generate(os_log_t log);
os_signpost_id_t os_signpost_id_make_with_pointer(os_log_t log, const void *pointer);
void _os_signpost_emit_with_name_impl(void *dso, os_log_t log, os_signpost_type_t type, os_signpost_id_t id,
                                      const char *name, const char *format, uint8_t *buffer, uint32_t size);
#ifdef __cplusplus
}
#endif

/* Alchemy currently has no tracing session. Keep the enabled check before
   payload evaluation and support calls with just an event name. */
#define _ALCHEMY_SIGNPOST(log, type, sid, name, ...) do { \
    os_log_t _alchemy_signpost_log = (log); \
    if (os_signpost_enabled(_alchemy_signpost_log)) { \
        uint8_t _alchemy_signpost_args[__builtin_os_log_format_buffer_size("" __VA_ARGS__)]; \
        __builtin_os_log_format(_alchemy_signpost_args, "" __VA_ARGS__); \
        _os_signpost_emit_with_name_impl(&__dso_handle, _alchemy_signpost_log, (type), (sid), (name), \
            _ALCHEMY_LOG_FORMAT("" __VA_ARGS__), _alchemy_signpost_args, (uint32_t)sizeof(_alchemy_signpost_args)); \
    } \
} while (0)
#define os_signpost_event_emit(log, sid, ...) _ALCHEMY_SIGNPOST((log), OS_SIGNPOST_EVENT, (sid), __VA_ARGS__)
#define os_signpost_interval_begin(log, sid, ...) _ALCHEMY_SIGNPOST((log), OS_SIGNPOST_INTERVAL_BEGIN, (sid), __VA_ARGS__)
#define os_signpost_interval_end(log, sid, ...) _ALCHEMY_SIGNPOST((log), OS_SIGNPOST_INTERVAL_END, (sid), __VA_ARGS__)
#endif
