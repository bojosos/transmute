#ifndef ALCHEMY_XPC_XPC_H
#define ALCHEMY_XPC_XPC_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The C object interface. Container lookups return borrowed references. */
typedef struct _xpc_object_s *xpc_object_t;
typedef const struct _xpc_type_s *xpc_type_t;
extern const struct _xpc_type_s _xpc_type_dictionary, _xpc_type_array, _xpc_type_string;
extern const struct _xpc_type_s _xpc_type_int64, _xpc_type_uint64, _xpc_type_double;
extern const struct _xpc_type_s _xpc_type_bool, _xpc_type_data, _xpc_type_date;
#define XPC_TYPE_DICTIONARY (&_xpc_type_dictionary)
#define XPC_TYPE_ARRAY (&_xpc_type_array)
#define XPC_TYPE_STRING (&_xpc_type_string)
#define XPC_TYPE_INT64 (&_xpc_type_int64)
#define XPC_TYPE_UINT64 (&_xpc_type_uint64)
#define XPC_TYPE_DOUBLE (&_xpc_type_double)
#define XPC_TYPE_BOOL (&_xpc_type_bool)
#define XPC_TYPE_DATA (&_xpc_type_data)
#define XPC_TYPE_DATE (&_xpc_type_date)
#define XPC_ARRAY_APPEND SIZE_MAX

xpc_type_t xpc_get_type(xpc_object_t);
const char *xpc_type_get_name(xpc_type_t);
xpc_object_t xpc_retain(xpc_object_t);
void xpc_release(xpc_object_t);
xpc_object_t xpc_copy(xpc_object_t);
bool xpc_equal(xpc_object_t, xpc_object_t);
char *xpc_copy_description(xpc_object_t);

xpc_object_t xpc_dictionary_create(const char *const *, const xpc_object_t *, size_t);
xpc_object_t xpc_dictionary_create_empty(void);
size_t xpc_dictionary_get_count(xpc_object_t);
void xpc_dictionary_set_value(xpc_object_t, const char *, xpc_object_t);
xpc_object_t xpc_dictionary_get_value(xpc_object_t, const char *);
xpc_object_t xpc_dictionary_get_dictionary(xpc_object_t, const char *);
xpc_object_t xpc_dictionary_get_array(xpc_object_t, const char *);
const char *xpc_dictionary_get_string(xpc_object_t, const char *);
bool xpc_dictionary_get_bool(xpc_object_t, const char *);
int64_t xpc_dictionary_get_int64(xpc_object_t, const char *);
uint64_t xpc_dictionary_get_uint64(xpc_object_t, const char *);
int64_t xpc_dictionary_get_date(xpc_object_t, const char *);
double xpc_dictionary_get_double(xpc_object_t, const char *);
const void *xpc_dictionary_get_data(xpc_object_t, const char *, size_t *);

xpc_object_t xpc_array_create(const xpc_object_t *, size_t);
xpc_object_t xpc_array_create_empty(void);
size_t xpc_array_get_count(xpc_object_t);
void xpc_array_set_value(xpc_object_t, size_t, xpc_object_t);
xpc_object_t xpc_array_get_value(xpc_object_t, size_t);
const char *xpc_array_get_string(xpc_object_t, size_t);
int64_t xpc_array_get_int64(xpc_object_t, size_t);
bool xpc_array_get_bool(xpc_object_t, size_t);

xpc_object_t xpc_string_create(const char *);
const char *xpc_string_get_string_ptr(xpc_object_t);
xpc_object_t xpc_bool_create(bool);
bool xpc_bool_get_value(xpc_object_t);
xpc_object_t xpc_int64_create(int64_t);
int64_t xpc_int64_get_value(xpc_object_t);
xpc_object_t xpc_uint64_create(uint64_t);
uint64_t xpc_uint64_get_value(xpc_object_t);
xpc_object_t xpc_double_create(double);
double xpc_double_get_value(xpc_object_t);
xpc_object_t xpc_date_create(int64_t);
int64_t xpc_date_get_value(xpc_object_t);
xpc_object_t xpc_data_create(const void *, size_t);
size_t xpc_data_get_length(xpc_object_t);
const void *xpc_data_get_bytes_ptr(xpc_object_t);

#ifdef __cplusplus
}
#endif
#endif
