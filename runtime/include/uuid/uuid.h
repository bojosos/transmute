#ifndef ALCHEMY_UUID_H
#define ALCHEMY_UUID_H
typedef unsigned char uuid_t[16];
typedef char uuid_string_t[37];
#ifdef __cplusplus
extern "C" {
#endif
void uuid_clear(uuid_t);
int uuid_compare(const uuid_t, const uuid_t);
void uuid_copy(uuid_t, const uuid_t);
void uuid_generate(uuid_t);
void uuid_generate_random(uuid_t);
void uuid_generate_time(uuid_t);
int uuid_is_null(const uuid_t);
int uuid_parse(const char *, uuid_t);
void uuid_unparse(const uuid_t, uuid_string_t);
void uuid_unparse_lower(const uuid_t, uuid_string_t);
void uuid_unparse_upper(const uuid_t, uuid_string_t);
#ifdef __cplusplus
}
#endif
#endif
