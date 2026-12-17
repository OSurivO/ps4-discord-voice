#pragma once
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
void arc4random_buf(void *buf, size_t nbytes);
#ifdef __cplusplus
}
#endif
