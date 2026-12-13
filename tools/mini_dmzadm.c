/*
 * mini_dmzadm.c — Lightweight formatter for upstream Linux kernel dm-zoned (v1)
 * Formats a ZBC zoned block device (CONV + SWR zones, e.g., /dev/sda) with primary
 * and secondary dm-zoned metadata sets and outputs the exact `dmsetup create` line.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <linux/blkzoned.h>
#include <linux/fs.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define DMZ_MAGIC       0x445a4244U /* "DBZD" */
#define DMZ_META_VER    1U
#define DMZ_BLK_BYTES   4096U

struct dmz_super {
    uint32_t magic;
    uint32_t version;
    uint64_t gen;
    uint64_t sb_block;
    uint32_t nr_meta_blocks;
    uint32_t nr_reserved_seq;
    uint32_t nr_chunks;
    uint32_t nr_map_blocks;
    uint32_t nr_bitmap_blocks;
    uint32_t crc;
    uint8_t  pad[4096 - 48];
} __attribute__((packed));

/* Linux kernel crc32_le(seed, p, len) — IEEE 0xedb88320 without pre/post ~0 inversion */
static uint32_t kernel_crc32_le(uint32_t crc, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ ((crc & 1U) ? 0xedb88320U : 0U);
        }
    }
    return crc;
}

static int write_full(int fd, const void *buf, size_t len, off_t off) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = pwrite(fd, p, len, off);
        if (n <= 0) return -1;
        p += n;
        off += n;
        len -= (size_t)n;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <zoned-block-dev> [nr_reserved_seq=8]\n", argv[0]);
        return 1;
    }
    const char *dev = argv[1];
    uint32_t nr_reserved_seq = (argc > 2) ? (uint32_t)strtoul(argv[2], NULL, 10) : 8U;

    int fd = open(dev, O_RDWR);
    if (fd < 0) { perror("open"); return 1; }

    uint64_t zone_sectors = 0;
    if (ioctl(fd, BLKGETZONESZ, &zone_sectors) < 0 || zone_sectors == 0) {
        perror("BLKGETZONESZ");
        close(fd);
        return 1;
    }
    uint32_t nr_zones = 0;
    if (ioctl(fd, BLKGETNRZONES, &nr_zones) < 0 || nr_zones == 0) {
        perror("BLKGETNRZONES");
        close(fd);
        return 1;
    }

    size_t rep_sz = sizeof(struct blk_zone_report) + (size_t)nr_zones * sizeof(struct blk_zone);
    struct blk_zone_report *rep = calloc(1, rep_sz);
    rep->sector = 0;
    rep->nr_zones = nr_zones;
    if (ioctl(fd, BLKREPORTZONE, rep) < 0) {
        perror("BLKREPORTZONE");
        free(rep);
        close(fd);
        return 1;
    }

    uint32_t nr_conv = 0, nr_swr = 0;
    for (uint32_t i = 0; i < rep->nr_zones; i++) {
        if (rep->zones[i].type == BLK_ZONE_TYPE_CONVENTIONAL) nr_conv++;
        else nr_swr++;
    }
    if (nr_conv < 3 || nr_swr <= nr_reserved_seq) {
        fprintf(stderr, "Need >=3 CONV zones and >%u SWR zones (got conv=%u swr=%u)\n",
                nr_reserved_seq, nr_conv, nr_swr);
        free(rep);
        close(fd);
        return 1;
    }

    /* Reset all SWR zones cleanly */
    for (uint32_t i = 0; i < rep->nr_zones; i++) {
        if (rep->zones[i].type != BLK_ZONE_TYPE_CONVENTIONAL &&
            rep->zones[i].cond != BLK_ZONE_COND_EMPTY) {
            struct blk_zone_range zr = {
                .sector = rep->zones[i].start,
                .nr_sectors = rep->zones[i].len
            };
            if (ioctl(fd, BLKRESETZONE, &zr) < 0) {
                perror("BLKRESETZONE");
                free(rep);
                close(fd);
                return 1;
            }
        }
    }

    uint64_t zone_blocks = zone_sectors >> 3;          /* 4 KiB blocks per zone (65536) */
    uint32_t zone_bitmap_blocks = (uint32_t)(zone_blocks >> 15); /* 65536 bits = 2 x 4K blocks */
    if (zone_bitmap_blocks == 0) zone_bitmap_blocks = 1;
    uint32_t nr_bitmap_blocks = nr_zones * zone_bitmap_blocks;

    /* Compute metadata zones iteratively (typically 1 zone per set -> 2 CONV zones total) */
    uint32_t nr_chunks = nr_zones - 2U - nr_reserved_seq;
    uint32_t nr_map_blocks = (nr_chunks + 511U) / 512U;
    uint32_t nr_meta_blocks = 1U + nr_map_blocks + nr_bitmap_blocks;
    uint32_t nr_meta_zones = (uint32_t)((nr_meta_blocks + zone_blocks - 1ULL) / zone_blocks);
    nr_chunks = nr_zones - 2U * nr_meta_zones - nr_reserved_seq;
    nr_map_blocks = (nr_chunks + 511U) / 512U;
    nr_meta_blocks = 1U + nr_map_blocks + nr_bitmap_blocks;

    uint8_t *ff_blk = malloc(DMZ_BLK_BYTES);
    uint8_t *zero_buf = calloc(64, DMZ_BLK_BYTES);
    memset(ff_blk, 0xff, DMZ_BLK_BYTES);

    for (uint32_t set = 0; set < 2U; set++) {
        uint64_t sb_blk = (uint64_t)(set * nr_meta_zones) * zone_blocks;
        struct dmz_super sb;
        memset(&sb, 0, sizeof(sb));
        sb.magic = DMZ_MAGIC;
        sb.version = DMZ_META_VER;
        sb.gen = (set == 0) ? 1ULL : 0ULL;
        sb.sb_block = sb_blk;
        sb.nr_meta_blocks = nr_meta_blocks;
        sb.nr_reserved_seq = nr_reserved_seq;
        sb.nr_chunks = nr_chunks;
        sb.nr_map_blocks = nr_map_blocks;
        sb.nr_bitmap_blocks = nr_bitmap_blocks;
        sb.crc = 0;
        sb.crc = kernel_crc32_le((uint32_t)sb.gen, &sb, sizeof(sb));

        off_t cur_off = (off_t)(sb_blk * DMZ_BLK_BYTES);
        if (write_full(fd, &sb, sizeof(sb), cur_off) < 0) { perror("write sb"); return 1; }
        cur_off += DMZ_BLK_BYTES;

        for (uint32_t m = 0; m < nr_map_blocks; m++) {
            if (write_full(fd, ff_blk, DMZ_BLK_BYTES, cur_off) < 0) { perror("write map"); return 1; }
            cur_off += DMZ_BLK_BYTES;
        }
        uint32_t rem = nr_bitmap_blocks;
        while (rem > 0) {
            uint32_t step = (rem > 64U) ? 64U : rem;
            if (write_full(fd, zero_buf, (size_t)step * DMZ_BLK_BYTES, cur_off) < 0) {
                perror("write bitmap");
                return 1;
            }
            cur_off += (off_t)step * DMZ_BLK_BYTES;
            rem -= step;
        }
    }
    fsync(fd);
    close(fd);
    free(ff_blk);
    free(zero_buf);
    free(rep);

    uint64_t target_sectors = (uint64_t)nr_chunks * zone_sectors;
    printf("0 %llu zoned %s\n", (unsigned long long)target_sectors, dev);
    return 0;
}
