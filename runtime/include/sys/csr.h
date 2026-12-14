#ifndef ALCHEMY_SYS_CSR_H
#define ALCHEMY_SYS_CSR_H
#include <stdint.h>

typedef uint32_t csr_config_t;
#define CSR_ALLOW_APPLE_INTERNAL (1U << 4)
#ifdef __cplusplus
extern "C" {
#endif
int csr_check(csr_config_t);
int csr_get_active_config(csr_config_t *);
#ifdef __cplusplus
}
#endif
#endif
