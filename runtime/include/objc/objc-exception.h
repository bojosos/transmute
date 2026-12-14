#ifndef ALCHEMY_OBJC_EXCEPTION_H
#define ALCHEMY_OBJC_EXCEPTION_H
#include "objc.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef id (*objc_exception_preprocessor)(id object);
typedef int (*objc_exception_matcher)(Class catch_class, id object);
typedef void (*objc_uncaught_exception_handler)(id object);

objc_exception_preprocessor objc_setExceptionPreprocessor(objc_exception_preprocessor fn);
objc_exception_matcher objc_setExceptionMatcher(objc_exception_matcher fn);
objc_uncaught_exception_handler objc_setUncaughtExceptionHandler(objc_uncaught_exception_handler fn);

/* Throwing and catching require the guest LLVM exception runtime. */
void objc_exception_throw(id object) __attribute__((noreturn));
void objc_exception_rethrow(void) __attribute__((noreturn));
id objc_begin_catch(void *exception);
void objc_end_catch(void);
void objc_terminate(void) __attribute__((noreturn));

#ifdef __cplusplus
}
#endif
#endif
