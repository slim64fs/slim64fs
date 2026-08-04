// SPDX-License-Identifier: MIT
#ifndef S64_TXN_H
#define S64_TXN_H

#include <stddef.h>
#include <stdint.h>

#include "s64_fs.h"

#define S64_TXN_MAGIC 0x533634545800ULL
#define S64_TXN_KIND_EXTEND 1u
#define S64_TXN_KIND_REWRITE 2u
#define S64_TXN_STATE_PENDING 0u
#define S64_TXN_STATE_COMMITTED 1u

typedef struct s64_txn_header {
    uint64_t magic;
    uint64_t txn_id;
    uint64_t parent_checkpoint_gen;
    uint32_t kind;
    uint32_t state;
    uint32_t crc32c;
    uint8_t reserved[28];
} s64_txn_header;

_Static_assert(sizeof(s64_txn_header) == 64u, "txn block wire size changed — format version bump required");

typedef enum s64_txn_class {
    S64_TXN_CLASS_ZERO = 0,
    S64_TXN_CLASS_PENDING = 1,
    S64_TXN_CLASS_COMMITTED = 2,
    S64_TXN_CLASS_INVALID = 3
} s64_txn_class;

uint32_t s64_txn_crc(const s64_txn_header *in);
void s64_txn_encode_block(uint8_t out[S64_BLOCK_SIZE], const s64_txn_header *in);
int s64_txn_decode_block(s64_txn_header *out, const uint8_t in[S64_BLOCK_SIZE]);
int s64_txn_block_is_zero(const uint8_t in[S64_BLOCK_SIZE]);
s64_txn_class s64_txn_classify(const uint8_t in[S64_BLOCK_SIZE], s64_txn_header *out);

#endif
