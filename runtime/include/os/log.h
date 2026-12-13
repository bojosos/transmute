#ifndef ALCHEMY_OS_LOG_H
#define ALCHEMY_OS_LOG_H

#include <os/object.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdarg.h>

#if OS_OBJECT_USE_OBJC
@interface OS_os_log : OS_object
@end
#endif
OS_OBJECT_DECL_CLASS(os_log);
typedef enum : uint8_t {
    OS_LOG_TYPE_DEFAULT = 0, OS_LOG_TYPE_INFO = 1, OS_LOG_TYPE_DEBUG = 2,
    OS_LOG_TYPE_ERROR = 0x10, OS_LOG_TYPE_FAULT = 0x11
} os_log_type_t;

#ifdef __cplusplus
extern "C" {
#endif
extern struct mach_header __dso_handle;
extern char _os_log_default, _os_log_disabled;
os_log_t os_log_create(const char *subsystem, const char *category) OS_OBJECT_RETURNS_RETAINED;
bool os_log_type_enabled(os_log_t log, os_log_type_t type);
void os_log_with_args(os_log_t log, os_log_type_t type, const char *format, va_list args, void *caller);
void _os_log_impl(void *dso, os_log_t log, os_log_type_t type, const char *format,
                  uint8_t *buffer, uint32_t size);
#ifdef __cplusplus
}
#endif

#if OS_OBJECT_USE_OBJC && __has_feature(objc_arc)
#define _ALCHEMY_LOG_OBJECT(symbol) ((__bridge os_log_t)(void *)&(symbol))
#else
#define _ALCHEMY_LOG_OBJECT(symbol) ((os_log_t)(void *)&(symbol))
#endif
#define OS_LOG_DEFAULT _ALCHEMY_LOG_OBJECT(_os_log_default)
#define OS_LOG_DISABLED _ALCHEMY_LOG_OBJECT(_os_log_disabled)
#define os_log_info_enabled(log) os_log_type_enabled((log), OS_LOG_TYPE_INFO)
#define os_log_debug_enabled(log) os_log_type_enabled((log), OS_LOG_TYPE_DEBUG)

/* Let Clang encode the argument types, byte counts and privacy flags. Both
   log and type are evaluated once, and disabled messages skip their payload. */
#define _ALCHEMY_LOG_FORMAT(format, ...) (format)
#define os_log_with_type(log, type, ...) do { \
    os_log_t _alchemy_os_log = (log); \
    os_log_type_t _alchemy_os_type = (type); \
    if (os_log_type_enabled(_alchemy_os_log, _alchemy_os_type)) { \
        uint8_t _alchemy_os_args[__builtin_os_log_format_buffer_size(__VA_ARGS__)]; \
        __builtin_os_log_format(_alchemy_os_args, __VA_ARGS__); \
        _os_log_impl(&__dso_handle, _alchemy_os_log, _alchemy_os_type, _ALCHEMY_LOG_FORMAT(__VA_ARGS__), \
                     _alchemy_os_args, (uint32_t)sizeof(_alchemy_os_args)); \
    } \
} while (0)
#define os_log(log, ...) os_log_with_type((log), OS_LOG_TYPE_DEFAULT, __VA_ARGS__)
#define os_log_info(log, ...) os_log_with_type((log), OS_LOG_TYPE_INFO, __VA_ARGS__)
#define os_log_debug(log, ...) os_log_with_type((log), OS_LOG_TYPE_DEBUG, __VA_ARGS__)
#define os_log_error(log, ...) os_log_with_type((log), OS_LOG_TYPE_ERROR, __VA_ARGS__)
#define os_log_fault(log, ...) os_log_with_type((log), OS_LOG_TYPE_FAULT, __VA_ARGS__)
#endif
