// SPDX-License-Identifier: MIT
#ifndef S64_CRC32C_H
#define S64_CRC32C_H

#include <stddef.h>
#include <stdint.h>

uint32_t s64_crc32c_sw(uint32_t crc, const void *data, size_t len);
uint32_t s64_crc32c_hw(uint32_t crc, const void *data, size_t len);
uint32_t s64_crc32c(uint32_t crc, const void *data, size_t len);
/* Name of the runtime-selected implementation, e.g. "hw-crc32c (sse4.2)". */
const char *s64_crc32c_impl_name(void);

#endif
