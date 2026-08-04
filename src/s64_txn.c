// SPDX-License-Identifier: MIT
#include <errno.h>
#include <string.h>

#include "s64_txn.h"
#include "s64_disk.h"

/* Serialized wire form (always little-endian, 64 bytes):
 *   magic(8) txn_id(8) parent_checkpoint_gen(8) kind(4) state(4) crc32c(4) reserved(28)
 * On little-endian hosts this is byte-identical to the historical raw-struct
 * memcpy, so existing images stay valid; on big-endian hosts the explicit
 * encoders make the format portable like every other on-disk structure. */
#define S64_TXN_WIRE_SIZE 64u

static void s64_txn_serialize(uint8_t out[S64_TXN_WIRE_SIZE], const s64_txn_header *in) {
    memset(out, 0, S64_TXN_WIRE_SIZE);
    s64_le64_put(out + 0, in->magic);
    s64_le64_put(out + 8, in->txn_id);
    s64_le64_put(out + 16, in->parent_checkpoint_gen);
    s64_le32_put(out + 24, in->kind);
    s64_le32_put(out + 28, in->state);
    s64_le32_put(out + 32, in->crc32c);
    memcpy(out + 36, in->reserved, sizeof(in->reserved));
}

uint32_t s64_txn_crc(const s64_txn_header *in) {
    s64_txn_header tmp;
    uint8_t wire[S64_TXN_WIRE_SIZE];
    if (!in) return 0;
    tmp = *in;
    tmp.crc32c = 0;
    s64_txn_serialize(wire, &tmp);
    return s64_crc32c(0, wire, sizeof(wire));
}

void s64_txn_encode_block(uint8_t out[S64_BLOCK_SIZE], const s64_txn_header *in) {
    memset(out, 0, S64_BLOCK_SIZE);
    if (!in) return;
    s64_txn_serialize(out, in);
}

int s64_txn_decode_block(s64_txn_header *out, const uint8_t in[S64_BLOCK_SIZE]) {
    if (!out || !in) {
        errno = EINVAL;
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->magic = s64_le64_get(in + 0);
    out->txn_id = s64_le64_get(in + 8);
    out->parent_checkpoint_gen = s64_le64_get(in + 16);
    out->kind = s64_le32_get(in + 24);
    out->state = s64_le32_get(in + 28);
    out->crc32c = s64_le32_get(in + 32);
    memcpy(out->reserved, in + 36, sizeof(out->reserved));
    return 0;
}

int s64_txn_block_is_zero(const uint8_t in[S64_BLOCK_SIZE]) {
    size_t i;
    if (!in) return 0;
    for (i = 0; i < S64_BLOCK_SIZE; ++i) {
        if (in[i] != 0) return 0;
    }
    return 1;
}

s64_txn_class s64_txn_classify(const uint8_t in[S64_BLOCK_SIZE], s64_txn_header *out) {
    s64_txn_header tmp;
    if (s64_txn_block_is_zero(in)) {
        if (out) memset(out, 0, sizeof(*out));
        return S64_TXN_CLASS_ZERO;
    }
    if (s64_txn_decode_block(&tmp, in) != 0) {
        return S64_TXN_CLASS_INVALID;
    }
    if (tmp.magic != S64_TXN_MAGIC) {
        if (out) *out = tmp;
        return S64_TXN_CLASS_INVALID;
    }
    if (tmp.crc32c != s64_txn_crc(&tmp)) {
        if (out) *out = tmp;
        return S64_TXN_CLASS_INVALID;
    }
    if (tmp.state == S64_TXN_STATE_PENDING) {
        if (out) *out = tmp;
        return S64_TXN_CLASS_PENDING;
    }
    if (tmp.state == S64_TXN_STATE_COMMITTED) {
        if (out) *out = tmp;
        return S64_TXN_CLASS_COMMITTED;
    }
    if (out) *out = tmp;
    return S64_TXN_CLASS_INVALID;
}
