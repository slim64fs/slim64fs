// SPDX-License-Identifier: MIT
#include <errno.h>
#include <string.h>

#include "s64_disk.h"

uint16_t s64_le16_get(const void *p) {
    const uint8_t *b = (const uint8_t *)p;
    return (uint16_t)((uint16_t)b[0] | (uint16_t)((uint16_t)b[1] << 8));
}

uint32_t s64_le32_get(const void *p) {
    const uint8_t *b = (const uint8_t *)p;
    return (uint32_t)b[0] |
           ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) |
           ((uint32_t)b[3] << 24);
}

uint64_t s64_le64_get(const void *p) {
    const uint8_t *b = (const uint8_t *)p;
    return (uint64_t)b[0] |
           ((uint64_t)b[1] << 8) |
           ((uint64_t)b[2] << 16) |
           ((uint64_t)b[3] << 24) |
           ((uint64_t)b[4] << 32) |
           ((uint64_t)b[5] << 40) |
           ((uint64_t)b[6] << 48) |
           ((uint64_t)b[7] << 56);
}

void s64_le16_put(void *p, uint16_t v) {
    uint8_t *b = (uint8_t *)p;
    b[0] = (uint8_t)(v & 0xffu);
    b[1] = (uint8_t)((v >> 8) & 0xffu);
}

void s64_le32_put(void *p, uint32_t v) {
    uint8_t *b = (uint8_t *)p;
    b[0] = (uint8_t)(v & 0xffu);
    b[1] = (uint8_t)((v >> 8) & 0xffu);
    b[2] = (uint8_t)((v >> 16) & 0xffu);
    b[3] = (uint8_t)((v >> 24) & 0xffu);
}

void s64_le64_put(void *p, uint64_t v) {
    uint8_t *b = (uint8_t *)p;
    b[0] = (uint8_t)(v & 0xffu);
    b[1] = (uint8_t)((v >> 8) & 0xffu);
    b[2] = (uint8_t)((v >> 16) & 0xffu);
    b[3] = (uint8_t)((v >> 24) & 0xffu);
    b[4] = (uint8_t)((v >> 32) & 0xffu);
    b[5] = (uint8_t)((v >> 40) & 0xffu);
    b[6] = (uint8_t)((v >> 48) & 0xffu);
    b[7] = (uint8_t)((v >> 56) & 0xffu);
}

void s64_super_encode(uint8_t out[S64_DISK_SUPER_SIZE], const s64_super *sb) {
    memset(out, 0, S64_DISK_SUPER_SIZE);
    s64_le64_put(out + 0, sb->magic);
    s64_le32_put(out + 8, sb->version);
    s64_le32_put(out + 12, sb->block_size);
    s64_le64_put(out + 16, sb->total_blocks);
    s64_le64_put(out + 24, sb->root_ino);
    s64_le64_put(out + 32, sb->alloc_start);
    s64_le64_put(out + 40, sb->alloc_len);
    s64_le32_put(out + 48, sb->generation);
    s64_le32_put(out + 52, sb->sb_crc32c);
    s64_le64_put(out + 56, sb->bitmap_start);
    s64_le64_put(out + 64, sb->bitmap_blocks);
    s64_le64_put(out + 72, sb->inode_table_start);
    s64_le64_put(out + 80, sb->inode_table_blocks);
    s64_le64_put(out + 88, sb->inode_count);
    s64_le64_put(out + 96, sb->shadow_bitmap_start);
    s64_le64_put(out + 104, sb->shadow_inode_start);
    memcpy(out + 112, sb->reserved, sizeof(sb->reserved));
}

int s64_super_decode(s64_super *sb, const uint8_t in[S64_DISK_SUPER_SIZE]) {
    if (!sb || !in) {
        errno = EINVAL;
        return -1;
    }
    memset(sb, 0, sizeof(*sb));
    sb->magic = s64_le64_get(in + 0);
    sb->version = s64_le32_get(in + 8);
    sb->block_size = s64_le32_get(in + 12);
    sb->total_blocks = s64_le64_get(in + 16);
    sb->root_ino = s64_le64_get(in + 24);
    sb->alloc_start = s64_le64_get(in + 32);
    sb->alloc_len = s64_le64_get(in + 40);
    sb->generation = s64_le32_get(in + 48);
    sb->sb_crc32c = s64_le32_get(in + 52);
    sb->bitmap_start = s64_le64_get(in + 56);
    sb->bitmap_blocks = s64_le64_get(in + 64);
    sb->inode_table_start = s64_le64_get(in + 72);
    sb->inode_table_blocks = s64_le64_get(in + 80);
    sb->inode_count = s64_le64_get(in + 88);
    sb->shadow_bitmap_start = s64_le64_get(in + 96);
    sb->shadow_inode_start = s64_le64_get(in + 104);
    memcpy(sb->reserved, in + 112, sizeof(sb->reserved));
    return 0;
}

void s64_commit_encode(uint8_t out[S64_DISK_COMMIT_SIZE], const s64_commit *c) {
    memset(out, 0, S64_DISK_COMMIT_SIZE);
    s64_le64_put(out + 0, c->magic);
    s64_le32_put(out + 8, c->version);
    s64_le32_put(out + 12, c->generation);
    s64_le32_put(out + 16, c->bitmap_crc32c);
    s64_le32_put(out + 20, c->inode_crc32c);
    s64_le32_put(out + 24, c->shadow_bitmap_crc32c);
    s64_le32_put(out + 28, c->shadow_inode_crc32c);
    s64_le32_put(out + 32, c->commit_crc32c);
    memcpy(out + 36, c->reserved, sizeof(c->reserved));
}

int s64_commit_decode(s64_commit *c, const uint8_t in[S64_DISK_COMMIT_SIZE]) {
    if (!c || !in) {
        errno = EINVAL;
        return -1;
    }
    memset(c, 0, sizeof(*c));
    c->magic = s64_le64_get(in + 0);
    c->version = s64_le32_get(in + 8);
    c->generation = s64_le32_get(in + 12);
    c->bitmap_crc32c = s64_le32_get(in + 16);
    c->inode_crc32c = s64_le32_get(in + 20);
    c->shadow_bitmap_crc32c = s64_le32_get(in + 24);
    c->shadow_inode_crc32c = s64_le32_get(in + 28);
    c->commit_crc32c = s64_le32_get(in + 32);
    memcpy(c->reserved, in + 36, sizeof(c->reserved));
    return 0;
}

uint32_t s64_data_block_crc_get(const uint8_t block[S64_BLOCK_SIZE]) {
    return s64_le32_get(block);
}

void s64_data_block_crc_set(uint8_t block[S64_BLOCK_SIZE], uint32_t crc) {
    s64_le32_put(block, crc);
}

void s64_inode_encode(uint8_t out[S64_INODE_SIZE], const s64_disk_inode *in) {
    memset(out, 0, S64_INODE_SIZE);
    s64_le16_put(out + 0, in->mode);
    s64_le16_put(out + 2, in->links);
    s64_le32_put(out + 4, in->uid);
    s64_le32_put(out + 8, in->gid);
    s64_le64_put(out + 12, in->size);
    s64_le64_put(out + 20, in->first_block);
    s64_le64_put(out + 28, in->atime_sec);
    s64_le64_put(out + 36, in->mtime_sec);
    s64_le64_put(out + 44, in->ctime_sec);
    memcpy(out + 52, in->reserved, sizeof(in->reserved));
    s64_le32_put(out + 116, in->atime_nsec);
    s64_le32_put(out + 120, in->mtime_nsec);
    s64_le32_put(out + 124, in->ctime_nsec);
}

int s64_inode_decode(s64_disk_inode *out, const uint8_t in[S64_INODE_SIZE]) {
    if (!out || !in) {
        errno = EINVAL;
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->mode = s64_le16_get(in + 0);
    out->links = s64_le16_get(in + 2);
    out->uid = s64_le32_get(in + 4);
    out->gid = s64_le32_get(in + 8);
    out->size = s64_le64_get(in + 12);
    out->first_block = s64_le64_get(in + 20);
    out->atime_sec = s64_le64_get(in + 28);
    out->mtime_sec = s64_le64_get(in + 36);
    out->ctime_sec = s64_le64_get(in + 44);
    memcpy(out->reserved, in + 52, sizeof(out->reserved));
    out->atime_nsec = s64_le32_get(in + 116);
    out->mtime_nsec = s64_le32_get(in + 120);
    out->ctime_nsec = s64_le32_get(in + 124);
    if (out->atime_nsec >= 1000000000u || out->mtime_nsec >= 1000000000u ||
        out->ctime_nsec >= 1000000000u) {
        errno = EIO;
        return -1;
    }
    return 0;
}

int s64_dirent_header_decode(const uint8_t *src, size_t cap,
                             uint64_t *ino, uint16_t *reclen,
                             uint8_t *namelen, uint8_t *type) {
    if (!src || cap < S64_DIRENT_HDR_SIZE || !ino || !reclen || !namelen || !type) {
        errno = EINVAL;
        return -1;
    }
    *ino = s64_le64_get(src + 0);
    *reclen = s64_le16_get(src + 8);
    *namelen = src[10];
    *type = src[11];
    return 0;
}

int s64_dirent_pack(uint8_t *dst, size_t cap, uint64_t ino, uint8_t type,
                    const char *name, size_t *written) {
    if (!dst || !name || !written) {
        errno = EINVAL;
        return -1;
    }
    size_t namelen = strlen(name);
    size_t reclen = S64_DIRENT_HDR_SIZE + namelen + 1u;
    if (namelen == 0 || namelen > S64_NAME_MAX || reclen > UINT16_MAX || cap < reclen) {
        errno = EINVAL;
        return -1;
    }
    s64_le64_put(dst + 0, ino);
    s64_le16_put(dst + 8, (uint16_t)reclen);
    dst[10] = (uint8_t)namelen;
    dst[11] = type;
    memcpy(dst + S64_DIRENT_HDR_SIZE, name, namelen + 1u);
    *written = reclen;
    return 0;
}

static int s64_dirent_type_valid(uint8_t type) {
    return type == 1u || type == 2u || type == 3u;
}

/* Name *content* check for names read from disk: no '/' (would corrupt path
 * resolution), no embedded NUL (length lies). "." and ".." are NOT rejected
 * here — they are legal in directory data blocks; layers where they are
 * hostile (dirlog replay) reject them separately. */
int s64_dirent_name_valid(const char *name, size_t namelen) {
    if (!name || namelen == 0 || namelen > S64_NAME_MAX) return 0;
    for (size_t i = 0; i < namelen; ++i) {
        if (name[i] == '/' || name[i] == '\0') return 0;
    }
    return 1;
}

int s64_dirent_validate_record(const uint8_t *block, size_t block_size, size_t offset,
                               uint16_t reclen, uint16_t namelen, uint8_t type) {
    const size_t hdr = S64_DIRENT_HDR_SIZE;
    const size_t align = 1u; /* variable-length records: byte alignment only */
    size_t next = 0;

    if (!block) {
        errno = EIO;
        return -1;
    }
    if (reclen == 0u || namelen == 0u) {
        errno = EIO;
        return -1;
    }
    if ((size_t)reclen < hdr) {
        errno = EIO;
        return -1;
    }
    if ((reclen % align) != 0u) {
        errno = EIO;
        return -1;
    }
    if ((size_t)namelen > S64_NAME_MAX) {
        errno = EIO;
        return -1;
    }
    if (!s64_dirent_type_valid(type)) {
        errno = EIO;
        return -1;
    }
    if ((size_t)namelen > ((size_t)reclen - hdr)) {
        errno = EIO;
        return -1;
    }
    if (offset > block_size) {
        errno = EIO;
        return -1;
    }
    if ((size_t)reclen > (block_size - offset)) {
        errno = EIO;
        return -1;
    }
    next = offset + (size_t)reclen;
    if (next <= offset) {
        errno = EIO;
        return -1;
    }
    if (!s64_dirent_name_valid((const char *)block + offset + hdr, namelen)) {
        errno = EIO;
        return -1;
    }
    return 0;
}
