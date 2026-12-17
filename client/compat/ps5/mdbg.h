#pragma once
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#ifdef __cplusplus
extern "C" {
#endif
int mdbg_copyout(pid_t pid, intptr_t addr, void *buf, size_t len);
#ifdef __cplusplus
}
#endif
