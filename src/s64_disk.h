// SPDX-License-Identifier: MIT
#ifndef S64_DISK_H
#define S64_DISK_H

#include <stddef.h>
#include <stdint.h>

#include "s64_fs.h"

#define S64_DISK_SUPER_SIZE  128u
#define S64_DISK_COMMIT_SIZE 100u
#define S64_DIRENT_HDR_SIZE   12u

_Static_assert(S64_DISK_SUPER_SIZE  == 128u, "superblock wire size changed — format version bump required");
_Static_assert(S64_DISK_COMMIT_SIZE == 100u, "commit wire size changed — format version bump required");
/* sizeof(s64_disk_dirent) > S64_DIRENT_HDR_SIZE due to uint64_t tail-padding.
 * Wire format is always S64_DIRENT_HDR_SIZE bytes; never cast struct to wire. */
_Static_assert(offsetof(s64_disk_dirent, name) == S64_DIRENT_HDR_SIZE,
               "s64_disk_dirent name field not at expected wire offset 12");

uint16_t s64_le16_get(const void *p);
uint32_t s64_le32_get(const void *p);
uint64_t s64_le64_get(const void *p);
void s64_le16_put(void *p, uint16_t v);
void s64_le32_put(void *p, uint32_t v);
void s64_le64_put(void *p, uint64_t v);

void s64_super_encode(uint8_t out[S64_DISK_SUPER_SIZE], const s64_super *sb);
int s64_super_decode(s64_super *sb, const uint8_t in[S64_DISK_SUPER_SIZE]);

void s64_commit_encode(uint8_t out[S64_DISK_COMMIT_SIZE], const s64_commit *c);
int s64_commit_decode(s64_commit *c, const uint8_t in[S64_DISK_COMMIT_SIZE]);

uint32_t s64_data_block_crc_get(const uint8_t block[S64_BLOCK_SIZE]);
void s64_data_block_crc_set(uint8_t block[S64_BLOCK_SIZE], uint32_t crc);
void s64_inode_encode(uint8_t out[S64_INODE_SIZE], const s64_disk_inode *in);
int s64_inode_decode(s64_disk_inode *out, const uint8_t in[S64_INODE_SIZE]);

int s64_dirent_header_decode(const uint8_t *src, size_t cap,
                             uint64_t *ino, uint16_t *reclen,
                             uint8_t *namelen, uint8_t *type);
int s64_dirent_validate_record(const uint8_t *block, size_t block_size, size_t offset,
                               uint16_t reclen, uint16_t namelen, uint8_t type);
int s64_dirent_pack(uint8_t *dst, size_t cap, uint64_t ino, uint8_t type,
                    const char *name, size_t *written);
int s64_dirent_name_valid(const char *name, size_t namelen);

#endif
