#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <scsi/sg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static uint16_t be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint64_t be64(const uint8_t *p) {
    return ((uint64_t)p[0] << 56) | ((uint64_t)p[1] << 48) |
           ((uint64_t)p[2] << 40) | ((uint64_t)p[3] << 32) |
           ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) |
           ((uint64_t)p[6] << 8)  | (uint64_t)p[7];
}

static int do_log_reset(int fd) {
    uint8_t cdb[10] = { 0x4c, 0x02, 0x00, 0, 0, 0, 0, 0, 0, 0 }; /* LOG SELECT, PCR=1 */
    uint8_t sense[64] = {0};
    sg_io_hdr_t io = {0};
    io.interface_id = 'S';
    io.dxfer_direction = SG_DXFER_NONE;
    io.cmd_len = sizeof(cdb);
    io.cmdp = cdb;
    io.mx_sb_len = sizeof(sense);
    io.sbp = sense;
    io.timeout = 30000;
    if (ioctl(fd, SG_IO, &io) < 0) {
        perror("SG_IO LOG_SELECT");
        return -1;
    }
    if (io.status != 0 || io.host_status != 0 || io.driver_status != 0 || io.masked_status != 0) {
        fprintf(stderr, "LOG_SELECT failed: status=0x%x host=0x%x drv=0x%x sense=%02x/%02x/%02x\n",
                io.status, io.host_status, io.driver_status, sense[2], sense[12], sense[13]);
        return -1;
    }
    return 0;
}

static int do_log_sense(int fd, uint8_t page, uint8_t *buf, uint16_t alloc_len, size_t *out_got) {
    uint8_t cdb[10] = {
        0x4d, 0x00, (uint8_t)(0x40 | (page & 0x3f)), 0x00, 0x00,
        0x00, 0x00, (uint8_t)(alloc_len >> 8), (uint8_t)(alloc_len & 0xff), 0x00
    };
    uint8_t sense[64] = {0};
    sg_io_hdr_t io = {0};
    io.interface_id = 'S';
    io.dxfer_direction = SG_DXFER_FROM_DEV;
    io.cmd_len = sizeof(cdb);
    io.cmdp = cdb;
    io.dxfer_len = alloc_len;
    io.dxferp = buf;
    io.mx_sb_len = sizeof(sense);
    io.sbp = sense;
    io.timeout = 30000;
    if (ioctl(fd, SG_IO, &io) < 0) {
        perror("SG_IO LOG_SENSE");
        return -1;
    }
    if (io.status != 0 || io.host_status != 0 || io.driver_status != 0 || io.masked_status != 0) {
        fprintf(stderr, "LOG_SENSE failed: status=0x%x host=0x%x drv=0x%x sense=%02x/%02x/%02x\n",
                io.status, io.host_status, io.driver_status, sense[2], sense[12], sense[13]);
        return -1;
    }
    if (io.resid < 0 || io.resid > (int)alloc_len) {
        fprintf(stderr, "LOG_SENSE invalid residual %d (alloc=%u)\n", io.resid, alloc_len);
        return -1;
    }
    *out_got = (size_t)(alloc_len - (uint16_t)io.resid);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <reset|stats> /dev/sdX [--settle] [--json]\n", argv[0]);
        return 1;
    }
    const char *cmd = argv[1];
    const char *dev = argv[2];
    bool is_reset = (strcmp(cmd, "reset") == 0);
    bool is_stats = (strcmp(cmd, "stats") == 0);
    if (!is_reset && !is_stats) {
        fprintf(stderr, "Unknown verb '%s'. Expected 'reset' or 'stats'.\n", cmd);
        return 1;
    }

    bool settle = false, as_json = false;
    for (int i = 3; i < argc; i++) {
        if (strcmp(argv[i], "--settle") == 0) settle = true;
        else if (strcmp(argv[i], "--json") == 0) as_json = true;
        else {
            fprintf(stderr, "Unknown option '%s'\n", argv[i]);
            return 1;
        }
    }

    int fd = open(dev, O_RDONLY);
    if (fd < 0) {
        perror(dev);
        return 1;
    }

    if (is_reset) {
        int rc = do_log_reset(fd);
        close(fd);
        return (rc == 0) ? 0 : 1;
    }

    uint8_t want_page = settle ? 0x31 : 0x30;
    uint8_t buf[1024] = {0};
    size_t got_bytes = 0;
    if (do_log_sense(fd, want_page, buf, sizeof(buf), &got_bytes) < 0) {
        close(fd);
        return 1;
    }
    close(fd);

    if (got_bytes < 4 || (buf[0] & 0x3f) != want_page || buf[1] != 0x00) {
        fprintf(stderr, "LOG_SENSE malformed header: got=%zu page=0x%02x (expected 0x%02x)\n",
                got_bytes, buf[0] & 0x3f, want_page);
        return 1;
    }
    uint16_t plen = be16(&buf[2]);
    if ((size_t)4 + plen > got_bytes || (size_t)4 + plen > sizeof(buf)) {
        fprintf(stderr, "LOG_SENSE truncated payload: plen=%u got=%zu\n", plen, got_bytes);
        return 1;
    }

    uint64_t vals[0x100] = {0};
    bool seen[0x100] = {false};
    size_t pos = 4;
    size_t end_pos = (size_t)4 + plen;
    while (pos < end_pos) {
        if (pos + 4 > end_pos) {
            fprintf(stderr, "LOG_SENSE truncated parameter header at %zu\n", pos);
            return 1;
        }
        uint16_t code = be16(&buf[pos]);
        uint8_t fmt = buf[pos + 2];
        uint8_t l = buf[pos + 3];
        if (pos + 4 + l > end_pos) {
            fprintf(stderr, "LOG_SENSE truncated parameter 0x%04x len=%u\n", code, l);
            return 1;
        }
        if (l != 8 || (fmt & 0x03) != 0x03 || code >= 0x100) {
            fprintf(stderr, "LOG_SENSE unexpected descriptor 0x%04x fmt=0x%02x len=%u\n",
                    code, fmt, l);
            return 1;
        }
        if (seen[code]) {
            fprintf(stderr, "LOG_SENSE duplicate parameter code 0x%04x\n", code);
            return 1;
        }
        vals[code] = be64(&buf[pos + 4]);
        seen[code] = true;
        pos += 4 + l;
    }

    /* Strictly verify all 41 required 64-bit telemetry parameter codes */
    static const uint8_t req_codes[41] = {
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b,
        0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29,
        0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x3b
    };
    for (size_t i = 0; i < sizeof(req_codes); i++) {
        if (!seen[req_codes[i]]) {
            fprintf(stderr, "LOG_SENSE missing required counter 0x%04x\n", req_codes[i]);
            return 1;
        }
    }

    double wall_ms = vals[0x04] / 1e6;
    double hw_ms = vals[0x02] / 1e6;
    double set_ms = vals[0x03] / 1e6;
    double busy_ms = vals[0x10] / 1e6;
    double fg_busy_ms = (vals[0x11] + vals[0x12] + vals[0x13] + vals[0x14] + vals[0x15]) / 1e6;
    double dst_busy_ms = (vals[0x16] + vals[0x17] + vals[0x18]) / 1e6;
    double eff_hw_ms = settle ? set_ms : hw_ms;
    double speedup = (wall_ms > 0.001) ? (eff_hw_ms / wall_ms) : 1.0;
    double util_pct = (eff_hw_ms > 0.001) ? (busy_ms / eff_hw_ms * 100.0) : 0.0;

    if (as_json) {
        printf("{\"epoch\":%" PRIu64 ",\"wall_ms\":%.3f,\"hw_elapsed_ms\":%.3f,"
               "\"hw_settled_ms\":%.3f,\"speedup_x\":%.2f,\"media_busy_ms\":%.3f,"
               "\"busy_util_pct\":%.2f,\"fg_busy_ms\":%.3f,\"dst_busy_ms\":%.3f,"
               "\"fg_seek_ms\":%.3f,\"fg_rot_ms\":%.3f,\"fg_rearm_ms\":%.3f,\"fg_rd_xfer_ms\":%.3f,\"fg_wr_xfer_ms\":%.3f,"
               "\"dst_seek_ms\":%.3f,\"dst_rot_ms\":%.3f,\"dst_xfer_ms\":%.3f,"
               "\"flush_wait_ms\":%.3f,\"zone_mgmt_ms\":%.3f,\"backend_late\":%" PRIu64 ","
               "\"rd_cmds\":%" PRIu64 ",\"wr_cmds\":%" PRIu64 ",\"flush_cmds\":%" PRIu64 ",\"zone_cmds\":%" PRIu64 ","
               "\"rd_mib\":%.2f,\"wr_mib\":%.2f,"
               "\"combined_reads\":%" PRIu64 ",\"bridged_reads\":%" PRIu64 ",\"combined_writes\":%" PRIu64 ","
               "\"read_cache_hits\":%" PRIu64 ",\"stream_ride_reads\":%" PRIu64 ","
               "\"destage_ops\":%" PRIu64 ",\"pingpong_flushes\":%" PRIu64 ","
               "\"dirty_bytes\":%" PRIu64 ",\"dirty_peak_bytes\":%" PRIu64 "}\n",
               vals[0x01], wall_ms, hw_ms, set_ms, speedup, busy_ms, util_pct,
               fg_busy_ms, dst_busy_ms,
               vals[0x11] / 1e6, vals[0x12] / 1e6, vals[0x13] / 1e6, vals[0x14] / 1e6, vals[0x15] / 1e6,
               vals[0x16] / 1e6, vals[0x17] / 1e6, vals[0x18] / 1e6,
               vals[0x1b] / 1e6, vals[0x1a] / 1e6, vals[0x07],
               vals[0x20], vals[0x21], vals[0x22], vals[0x23],
               vals[0x24] * 512.0 / 1048576.0, vals[0x25] * 512.0 / 1048576.0,
               vals[0x31], vals[0x32], vals[0x33], vals[0x34], vals[0x35],
               vals[0x38], vals[0x39], vals[0x3a], vals[0x3b]);
    } else {
        printf("=== HC620 ZBC SMR Hardware Busy-Time & Telemetry (Epoch %" PRIu64 ") ===\n", vals[0x01]);
        printf("  Wall Elapsed Time      : %10.2f ms\n", wall_ms);
        printf("  Simulated HW Time      : %10.2f ms (Settled w/ WCE drain: %.2f ms) [Speedup: %.2fx]\n",
               hw_ms, set_ms, speedup);
        printf("  Total Disk Busy Time   : %10.2f ms (%.1f%% actuator utilization)\n", busy_ms, util_pct);
        printf("    |- Foreground Busy   : %10.2f ms (seek=%.2f, rot=%.2f, rd_xfer=%.2f, wr_xfer=%.2f, rearm=%.2f)\n",
               fg_busy_ms, vals[0x11]/1e6, vals[0x12]/1e6, vals[0x14]/1e6, vals[0x15]/1e6, vals[0x13]/1e6);
        printf("    `- WCE Destage Busy  : %10.2f ms (seek=%.2f, rot=%.2f, xfer=%.2f)\n",
               dst_busy_ms, vals[0x16]/1e6, vals[0x17]/1e6, vals[0x18]/1e6);
        printf("  Commands & Data        : R=%" PRIu64 " (%.1f MiB), W=%" PRIu64 " (%.1f MiB), Flush=%" PRIu64 ", Zone=%" PRIu64 " (late=%" PRIu64 ")\n",
               vals[0x20], vals[0x24]*512.0/1048576.0, vals[0x21], vals[0x25]*512.0/1048576.0, vals[0x22], vals[0x23], vals[0x07]);
        printf("  Queue/Cache Mechanisms : rcache_hit=%" PRIu64 ", stream_ride=%" PRIu64 ", comb_rd=%" PRIu64 ", bridge_rd=%" PRIu64 ", comb_wr=%" PRIu64 ", destage=%" PRIu64 ", pingpong=%" PRIu64 "\n",
               vals[0x34], vals[0x35], vals[0x31], vals[0x32], vals[0x33], vals[0x38], vals[0x39]);
    }
    return 0;
}
