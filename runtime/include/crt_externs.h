#ifndef ALCHEMY_CRT_EXTERNS_H
#define ALCHEMY_CRT_EXTERNS_H
#ifdef __cplusplus
extern "C" {
#endif
int *_NSGetArgc(void);
char ***_NSGetArgv(void);
char ***_NSGetEnviron(void);
char **_NSGetProgname(void);
#ifdef __LP64__
struct mach_header_64;
struct mach_header_64 *_NSGetMachExecuteHeader(void);
#else
struct mach_header;
struct mach_header *_NSGetMachExecuteHeader(void);
#endif
#ifdef __cplusplus
}
#endif
#endif
