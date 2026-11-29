#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vsfs.h"

/*
 * Central state for one read-only inspection pass.
 * All bitmaps and inodes are loaded in main() before walk_dir() and
 * check_all_inodes_and_blocks() run.
 */
typedef struct {
    FILE *fp;
    vsfs_superblock_t sb;
    uint8_t inode_bm[VSFS_BLOCK_SIZE];
    uint8_t data_bm[VSFS_BLOCK_SIZE];
    vsfs_inode_t inodes[VSFS_NUM_INODES];
    uint32_t actual_refs[VSFS_NUM_INODES];   /* Actual dir-entry refs per inode */
    uint8_t visited_dir[VSFS_NUM_INODES];    /* Cycle guard for walk_dir() */
    uint32_t block_refs[VSFS_TOTAL_BLOCKS];  /* Number of owners per data block */
    int32_t block_owner[VSFS_TOTAL_BLOCKS];  /* First inode claiming each block */
    uint32_t errors;
} fs_ctx_t;

/*
 * Read one allocation flag from a bitmap.
 * Each byte stores eight bits: idx / 8 selects the byte, and idx % 8
 * selects the bit within that byte. Returns 1 for allocated, 0 for free.
 */
int get_bit(const uint8_t *bm, uint32_t idx) {
    return (bm[idx / 8U] >> (idx % 8U)) & 1U;
}

/*
 * Load one 1024-byte block from the disk image into the caller's buffer.
 * The block number is converted to a byte offset before seeking.
 * Returns 0 after a full read, or -1 if seeking or reading fails.
 */
static int read_block(FILE *fp, uint32_t blk, void *buf) {
    if (fseek(fp, (long)blk * (long)VSFS_BLOCK_SIZE, SEEK_SET) != 0) {
        return -1;
    }
    if (fread(buf, VSFS_BLOCK_SIZE, 1, fp) != 1) {
        return -1;
    }
    return 0;
}

/*
 * Convert an on-disk inode type to text for ENTRY and ERROR output.
 * Known allocated types are FILE and DIR; other values display as FREE.
 */
const char *type_name(uint32_t type) {
    switch (type) {
    case VSFS_FILE: return "FILE";
    case VSFS_DIR:  return "DIR";
    default:        return "FREE";
    }
}

/*
 * Confirm that the image describes the exact VSFS layout required by P4.
 * Check its identifying magic number and all eight geometry fields against
 * the constants in vsfs.h. Return 0 if every field matches, -1 otherwise.
 */
static int validate_superblock(const vsfs_superblock_t *sb) {
    if (sb->magic != VSFS_MAGIC ||
        sb->total_blocks != VSFS_TOTAL_BLOCKS ||
        sb->num_inodes != VSFS_NUM_INODES ||
        sb->inode_bitmap_block != VSFS_INODE_BITMAP_BLK ||
        sb->data_bitmap_block != VSFS_DATA_BITMAP_BLK ||
        sb->inode_table_start != VSFS_INODE_TABLE_START ||
        sb->inode_table_blocks != VSFS_INODE_TABLE_BLKS ||
        sb->data_start != VSFS_DATA_START ||
        sb->data_blocks != VSFS_DATA_BLOCKS) {
        return -1;
    }

    return 0;
}

/*
 * Check one data-block pointer owned by the given inode.
 * Report out-of-range pointers, blocks referenced but marked free, and
 * blocks already claimed by another pointer. Track the first owner and the
 * total number of claims so later pointers can be checked for duplicates.
 * Each detected inconsistency increments the shared error counter.
 */
void check_block_ptr(fs_ctx_t *ctx, uint32_t inum, uint32_t blk) {
    /* Never index a bitmap or reference array using an invalid block. */
    if (blk < ctx->sb.data_start || blk >= ctx->sb.total_blocks) {
        printf("ERROR invalid_block_ptr inode=%u block=%u\n", inum, blk);
        ctx->errors++;
        return;
    }

    /* A referenced data block must also be marked allocated. */
    if (!get_bit(ctx->data_bm, blk)) {
        printf("ERROR unmarked_block inode=%u block=%u\n", inum, blk);
        ctx->errors++;
    }

    /* Two pointers must not claim the same physical data block. */
    if (ctx->block_refs[blk] != 0) {
        printf("ERROR duplicate_block block=%u first_inode=%d second_inode=%u\n",
               blk, ctx->block_owner[blk], inum);
        ctx->errors++;
    } else {
        ctx->block_owner[blk] = (int32_t)inum;
    }
    ctx->block_refs[blk]++;
}

/*
 * Print the block list for an inode in the assignment's ENTRY format.
 * List its nonzero direct pointers first. If an indirect block exists,
 * include that pointer block itself and then its nonzero entries, reading
 * it only when its address is within the data region. Printing does not
 * record block ownership; the final consistency pass does that once/inode.
 */
void print_inode_blocks(fs_ctx_t *ctx, uint32_t inum) {
    const vsfs_inode_t *ino = &ctx->inodes[inum];
    int first = 1;

    printf("blocks=[");
    for (uint32_t d = 0; d < VSFS_DIRECT_PTRS; d++) {
        uint32_t blk = ino->direct[d];
        if (blk == 0) {
            continue; /* Zero means an unused direct pointer. */
        }

        printf("%s%u", first ? "" : ",", blk);
        first = 0;
    }

    if (ino->indirect != 0) {
        uint32_t indirect_blk = ino->indirect;

        /* The indirect pointer block itself also occupies a data block. */
        printf("%s%u", first ? "" : ",", indirect_blk);

        /* Never interpret an out-of-range block as an indirect pointer array. */
        if (indirect_blk >= ctx->sb.data_start &&
            indirect_blk < ctx->sb.total_blocks) {
            uint32_t ptrs[VSFS_INDIRECT_PTRS];
            if (read_block(ctx->fp, indirect_blk, ptrs) != 0) {
                fprintf(stderr, "statimg: failed to read indirect block %u\n",
                        indirect_blk);
                ctx->errors++;
            } else {
                for (uint32_t i = 0; i < VSFS_INDIRECT_PTRS; i++) {
                    if (ptrs[i] != 0) {
                        printf(",%u", ptrs[i]);
                    }
                }
            }
        }
    }

    printf("]");
    if (ino->indirect != 0) {
        printf(" indirect=%u", ino->indirect);
    }
}

/*
 * Recursively list files and subdirectories starting at one directory inode.
 * Read each directory block, resolve each name to its target inode, and
 * print a full-path ENTRY for valid names other than "." and "..".
 * Count ALL valid directory references, including "." and "..", for the
 * link-count check. Report dangling entries and prevent infinite directory
 * cycles with visited_dir[]. Hard-linked files may appear at multiple paths.
 */
static void walk_dir(fs_ctx_t *ctx, uint32_t dir_inum, const char *dir_path) {
    if (dir_inum >= ctx->sb.num_inodes ||
        ctx->inodes[dir_inum].type != VSFS_DIR) {
        return; /* Only valid directories can be traversed. */
    }

    /* Record this directory BEFORE following any of its children. */
    ctx->visited_dir[dir_inum] = 1;
    const vsfs_inode_t *dir = &ctx->inodes[dir_inum];

    for (uint32_t d = 0; d < VSFS_DIRECT_PTRS; d++) {
        uint32_t blk = dir->direct[d];
        if (blk == 0) {
            continue; /* Unused directory data-block pointer. */
        }
        if (blk < ctx->sb.data_start || blk >= ctx->sb.total_blocks) {
            /* The final inode scan reports invalid pointers once per inode. */
            continue;
        }

        vsfs_dirent_t ents[VSFS_DIRENTS_PER_BLK];
        if (read_block(ctx->fp, blk, ents) != 0) {
            fprintf(stderr, "statimg: failed to read directory block %u\n", blk);
            ctx->errors++;
            continue;
        }

        for (uint32_t i = 0; i < VSFS_DIRENTS_PER_BLK; i++) {
            uint32_t target = ents[i].inode;
            if (target == VSFS_INVALID_INODE) {
                continue; /* An unused directory-entry slot. */
            }

            /* An on-disk 28-byte name may not end with a NUL byte. */
            char name[VSFS_NAME_MAX + 1];
            memcpy(name, ents[i].name, VSFS_NAME_MAX);
            name[VSFS_NAME_MAX] = '\0';

            /* A directory walk visits each directory inode at most once. */
            char full_path[VSFS_NUM_INODES * (VSFS_NAME_MAX + 1) + 2];
            int n;
            if (strcmp(dir_path, "/") == 0) {
                n = snprintf(full_path, sizeof(full_path), "/%s", name);
            } else {
                n = snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, name);
            }
            if (n < 0 || (size_t)n >= sizeof(full_path)) {
                fprintf(stderr, "statimg: directory path too long\n");
                ctx->errors++;
                continue;
            }

            if (target >= ctx->sb.num_inodes ||
                ctx->inodes[target].type == VSFS_FREE) {
                printf("ERROR dangling_dirent path=%s inode=%u\n",
                       full_path, target);
                ctx->errors++;
                continue;
            }

            /* The . and .. entries count as links even though we skip them. */
            ctx->actual_refs[target]++;
            if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
                continue;
            }

            const vsfs_inode_t *ino = &ctx->inodes[target];
            printf("ENTRY path=%s inode=%u type=%s size=%u links=%u ",
                   full_path, target, type_name(ino->type),
                   ino->size, ino->link_count);
            print_inode_blocks(ctx, target);
            putchar('\n');

            if (ino->type == VSFS_DIR) {
                if (ctx->visited_dir[target]) {
                    printf("ERROR dir_cycle path=%s inode=%u\n",
                           full_path, target);
                    ctx->errors++;
                } else {
                    walk_dir(ctx, target, full_path);
                }
            }
        }
    }
}

/*
 * Cross-check the file system after the entire directory tree was visited.
 * Pass 1 scans each inode once: verify its bitmap, check direct and indirect
 * block ownership, detect orphan inodes, and compare stored link counts
 * with the directory-reference counts collected by walk_dir(). Scanning
 * inodes rather than path names avoids false duplicates from hard links.
 * Pass 2 finds allocated data blocks that no inode claimed (leaked blocks).
 */
static void check_all_inodes_and_blocks(fs_ctx_t *ctx) {
    /* Pass 1: compare inode allocations, inspect pointers, and verify links. */
    for (uint32_t i = 0; i < ctx->sb.num_inodes; i++) {
        const vsfs_inode_t *ino = &ctx->inodes[i];
        int marked = get_bit(ctx->inode_bm, i);
        int allocated = (ino->type != VSFS_FREE);

        if (marked != allocated) {
            printf("ERROR inode_bitmap_mismatch inode=%u bitmap=%d type=%s\n",
                   i, marked, type_name(ino->type));
            ctx->errors++;
        }

        if (!allocated) {
            continue; /* Unused inode: its stale pointers are not owners. */
        }

        /* Visit the pointers of each allocated inode exactly once. */
        for (uint32_t d = 0; d < VSFS_DIRECT_PTRS; d++) {
            if (ino->direct[d] != 0) {
                check_block_ptr(ctx, i, ino->direct[d]);
            }
        }

        if (ino->indirect != 0) {
            uint32_t ind_blk = ino->indirect;
            /* This block stores pointers, but it still occupies a data block. */
            check_block_ptr(ctx, i, ind_blk);

            /* Do not read invalid block numbers as an indirect pointer array. */
            if (ind_blk >= ctx->sb.data_start &&
                ind_blk < ctx->sb.total_blocks) {
                uint32_t ptrs[VSFS_INDIRECT_PTRS];
                if (read_block(ctx->fp, ind_blk, ptrs) != 0) {
                    fprintf(stderr,
                            "statimg: failed to read indirect block %u\n",
                            ind_blk);
                    ctx->errors++;
                } else {
                    for (uint32_t j = 0; j < VSFS_INDIRECT_PTRS; j++) {
                        if (ptrs[j] != 0) {
                            check_block_ptr(ctx, i, ptrs[j]);
                        }
                    }
                }
            }
        }

        if (ctx->actual_refs[i] == 0) {
            printf("ERROR orphan_inode inode=%u\n", i);
            ctx->errors++;
        } else if (ino->link_count != ctx->actual_refs[i]) {
            printf("ERROR link_count_mismatch inode=%u expected=%u actual=%u\n",
                   i, ino->link_count, ctx->actual_refs[i]);
            ctx->errors++;
        }
    }

    /* Pass 2: allocated data blocks with no owners are leaked. */
    for (uint32_t b = ctx->sb.data_start; b < ctx->sb.total_blocks; b++) {
        if (get_bit(ctx->data_bm, b) && ctx->block_refs[b] == 0) {
            printf("ERROR leaked_block block=%u\n", b);
            ctx->errors++;
        }
    }
}

/*
 * Coordinate one complete, read-only VSFS inspection.
 * Validate the command line and image size, load the superblock, bitmaps,
 * and inode table, then walk reachable directories and check all metadata.
 * Print a final clean/corrupt status, close the image, and return 0 for a
 * clean image, 1 for detected corruption, or 2 for input/read failures.
 */
int main(int argc, char **argv) {
    /* Exactly one command-line argument names the disk image. */
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <disk.img>\n", argv[0]);
        return 2;
    }

    /* Start with zero reference counts; -1 means no known block owner. */
    fs_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    for (uint32_t b = 0; b < VSFS_TOTAL_BLOCKS; b++) {
        ctx.block_owner[b] = -1;
    }

    /* "rb" guarantees that this inspector never writes to the image. */
    ctx.fp = fopen(argv[1], "rb");
    if (!ctx.fp) {
        fprintf(stderr, "statimg: cannot open '%s': %s\n",
                argv[1], strerror(errno));
        return 2;
    }

    /* A complete VSFS image must contain all 64 blocks, even if a test
       does not happen to reference its last block. The starter's block
       reads alone cannot detect truncation at the end of the image. */
    if (fseek(ctx.fp, 0, SEEK_END) != 0) {
        fprintf(stderr, "statimg: cannot seek in '%s'\n", argv[1]);
        fclose(ctx.fp);
        return 2;
    }
    long image_size = ftell(ctx.fp);
    if (image_size < 0 || (uint64_t)image_size <
        (uint64_t)VSFS_TOTAL_BLOCKS * VSFS_BLOCK_SIZE) {
        fprintf(stderr, "statimg: truncated or unreadable image '%s'\n",
                argv[1]);
        fclose(ctx.fp);
        return 2;
    }

    /* Load the volume header before trusting its metadata locations. */
    if (read_block(ctx.fp, 0, &ctx.sb) != 0) {
        fprintf(stderr, "statimg: failed to read superblock from '%s'\n", argv[1]);
        fclose(ctx.fp);
        return 2;
    }

    int sb_rc = validate_superblock(&ctx.sb);
    if (sb_rc == -2) {
        fclose(ctx.fp);
        return 1;
    }
    if (sb_rc != 0) {
        printf("ERROR bad_superblock magic=0x%08x\n", ctx.sb.magic);
        printf("STATUS corrupt errors=1\n");
        fclose(ctx.fp);
        return 1;
    }

    /* Once the header is valid, load the allocation bitmaps. */
    if (read_block(ctx.fp, ctx.sb.inode_bitmap_block, ctx.inode_bm) != 0 ||
        read_block(ctx.fp, ctx.sb.data_bitmap_block, ctx.data_bm) != 0) {
        fprintf(stderr, "statimg: failed to read bitmaps\n");
        fclose(ctx.fp);
        return 2;
    }

    /* Assemble the 64 fixed-size inode records from inode-table blocks. */
    for (uint32_t b = 0; b < ctx.sb.inode_table_blocks; b++) {
        if (read_block(ctx.fp, ctx.sb.inode_table_start + b,
                       &ctx.inodes[b * VSFS_INODES_PER_BLK]) != 0) {
            fprintf(stderr, "statimg: failed to read inode table\n");
            fclose(ctx.fp);
            return 2;
        }
    }

    printf("SUPERBLOCK blocks=%u inodes=%u data_start=%u data_blocks=%u\n",
           ctx.sb.total_blocks, ctx.sb.num_inodes,
           ctx.sb.data_start, ctx.sb.data_blocks);

    /* The walk counts directory links; the second pass checks consistency. */
    walk_dir(&ctx, VSFS_ROOT_INODE, "/");
    check_all_inodes_and_blocks(&ctx);

    if (ctx.errors == 0) {
        printf("STATUS clean\n");
    } else {
        printf("STATUS corrupt errors=%u\n", ctx.errors);
    }

    fclose(ctx.fp);
    return ctx.errors == 0 ? 0 : 1;
}
