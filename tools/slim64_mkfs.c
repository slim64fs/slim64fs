// SPDX-License-Identifier: MIT
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#include "s64_crc32c.h"
#include "s64_disk.h"
#include "s64_fs.h"

int main(int argc, char **argv){
    if (argc != 3){
        fprintf(stderr, "Usage: %s <image_path> <total_blocks>\n", argv[0]);
        return 2;
    }
    const char *path = argv[1];
    uint64_t total_blocks = strtoull(argv[2], NULL, 10);
    if (total_blocks == 0){
        fprintf(stderr, "total_blocks must be > 0\n");
        return 2;
    }

    s64_super sb;
    memset(&sb, 0, sizeof(sb));
    sb.magic = S64_SUPER_MAGIC;
    sb.version = 1u;
    sb.block_size = S64_BLOCK_SIZE;
    sb.total_blocks = total_blocks;
    sb.alloc_start = 1u;
    sb.alloc_len = total_blocks > 1u ? (total_blocks - 1u) : 0u;

    uint8_t sb_disk[S64_DISK_SUPER_SIZE];
    s64_super_encode(sb_disk, &sb);
    sb.sb_crc32c = s64_crc32c(0, sb_disk, S64_DISK_SUPER_SIZE);
    s64_super_encode(sb_disk, &sb);

    FILE *f = fopen(path, "wb");
    if(!f){
        fprintf(stderr, "open %s: %s\n", path, strerror(errno));
        return 1;
    }

    size_t wr = fwrite(sb_disk, 1, sizeof(sb_disk), f);
    if (wr != sizeof(sb_disk)){
        fprintf(stderr, "short write\n");
        fclose(f);
        return 1;
    }

    uint64_t bytes = total_blocks * (uint64_t)S64_BLOCK_SIZE;
    if (fseeko(f, (off_t)bytes - 1, SEEK_SET) != 0){
        perror("fseeko");
        fclose(f);
        return 1;
    }
    if (fputc(0, f) == EOF){
        perror("fputc");
        fclose(f);
        return 1;
    }

    fclose(f);
    printf("[OK] Created Slim64 image '%s' (%llu blocks @ %u bytes)\n",
           path, (unsigned long long)total_blocks, (unsigned)S64_BLOCK_SIZE);
    return 0;
}
