#include "fastboot/fb_proto.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>

#define FB_DEFAULT_MAX_DOWNLOAD (256ull * 1024ull * 1024ull)
#define SPARSE_HEADER_MAGIC     0xed26ff3au
#define SPARSE_CHUNK_RAW        0xcac1u
#define SPARSE_CHUNK_DONT_CARE  0xcac3u

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t major_version;
    uint16_t minor_version;
    uint16_t file_hdr_sz;
    uint16_t chunk_hdr_sz;
    uint32_t blk_sz;
    uint32_t total_blks;
    uint32_t total_chunks;
    uint32_t image_checksum;
} sparse_header_t;

typedef struct __attribute__((packed)) {
    uint16_t chunk_type;
    uint16_t reserved1;
    uint32_t chunk_sz;
    uint32_t total_sz;
} sparse_chunk_header_t;

static double now_sec(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec + (double)tv.tv_usec / 1e6;
}

static int fb_read_response(at_usb_dev_t *dev, char *resp, size_t resp_cap,
                            unsigned int timeout_ms) {
    if (resp && resp_cap) resp[0] = '\0';

    for (;;) {
        char pkt[257];
        int got = 0;
        int r = at_usb_read(dev, pkt, 256, &got, timeout_ms);
        if (r != 0 || got < 4) {
            if (resp && resp_cap) {
                snprintf(resp, resp_cap, "USB read failed (%d)", r);
            }
            return -2;
        }
        pkt[got] = '\0';

        if (strncmp(pkt, "INFO", 4) == 0) {
            fprintf(stderr, "(bootloader) %s\n", pkt + 4);
            continue;
        }
        if (strncmp(pkt, "TEXT", 4) == 0) {
            fprintf(stderr, "%s", pkt + 4);
            continue;
        }
        if (strncmp(pkt, "OKAY", 4) == 0) {
            if (resp && resp_cap) snprintf(resp, resp_cap, "%s", pkt + 4);
            return 0;
        }
        if (strncmp(pkt, "DATA", 4) == 0) {
            if (resp && resp_cap) snprintf(resp, resp_cap, "%s", pkt + 4);
            return 1;
        }
        if (strncmp(pkt, "FAIL", 4) == 0) {
            if (resp && resp_cap) snprintf(resp, resp_cap, "%s", pkt + 4);
            return -1;
        }
        if (resp && resp_cap) {
            snprintf(resp, resp_cap, "unexpected response: %.32s", pkt);
        }
        return -2;
    }
}

static void fb_drain_stale_in(at_usb_dev_t *dev) {
    char pkt[257];
    for (int i = 0; i < 256; i++) {
        int got = 0;
        int r = at_usb_read(dev, pkt, 256, &got, 100);
        if (r != 0 || got <= 0) break;
        if (got >= 4 && (strncmp(pkt, "OKAY", 4) == 0 || strncmp(pkt, "FAIL", 4) == 0)) {
            break;
        }
    }
}

int fb_command(at_usb_dev_t *dev, const char *cmd, char *resp, size_t resp_cap,
               unsigned int timeout_ms) {
    size_t len = strlen(cmd);
    if (len > 4096) return -2;
    int wr = at_usb_write_exact(dev, cmd, len, timeout_ms, false);
    if (wr == IUH_LIBUSB_ERROR_TIMEOUT) {
        /* Bootloader may be stuck trying to flush unread INFO packets from an aborted command */
        fb_drain_stale_in(dev);
        wr = at_usb_write_exact(dev, cmd, len, timeout_ms, false);
    }
    if (wr != 0) {
        if (resp && resp_cap) snprintf(resp, resp_cap, "USB write failed (%d)", wr);
        return -2;
    }
    return fb_read_response(dev, resp, resp_cap, timeout_ms);
}

uint64_t fb_get_max_download_size(at_usb_dev_t *dev) {
    char resp[256] = {0};
    if (fb_command(dev, "getvar:max-download-size", resp, sizeof(resp), 5000) == 0 && resp[0]) {
        uint64_t v = strtoull(resp, NULL, 0);
        if (v >= 1024 * 1024) return v;
    }
    return FB_DEFAULT_MAX_DOWNLOAD;
}

int fb_download_buf(at_usb_dev_t *dev, const void *buf, uint32_t size,
                    char *err_buf, size_t err_cap) {
    char cmd[64];
    snprintf(cmd, sizeof(cmd), "download:%08x", size);
    char resp[256] = {0};
    int rc = fb_command(dev, cmd, resp, sizeof(resp), 10000);
    if (rc != 1) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "download rejected: %s", resp);
        return -1;
    }

    if (at_usb_write_exact(dev, buf, size, 30000, false) != 0) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "USB bulk write failed during download");
        return -1;
    }

    rc = fb_read_response(dev, resp, sizeof(resp), 30000);
    if (rc != 0) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "download failed: %s", resp);
        return -1;
    }
    return 0;
}

static int fb_download_stream_file(at_usb_dev_t *dev, FILE *fp, uint32_t size,
                                   char *err_buf, size_t err_cap) {
    char cmd[64];
    snprintf(cmd, sizeof(cmd), "download:%08x", size);
    char resp[256] = {0};
    int rc = fb_command(dev, cmd, resp, sizeof(resp), 10000);
    if (rc != 1) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "download rejected: %s", resp);
        return -1;
    }

    uint8_t *buf = (uint8_t *)malloc(65536);
    if (!buf) return -1;

    uint32_t remain = size;
    while (remain > 0) {
        size_t chunk = (remain > 65536) ? 65536 : remain;
        size_t got = fread(buf, 1, chunk, fp);
        if (got != chunk) {
            free(buf);
            if (err_buf && err_cap) snprintf(err_buf, err_cap, "unexpected EOF reading image");
            return -1;
        }
        if (at_usb_write_exact(dev, buf, chunk, 30000, false) != 0) {
            free(buf);
            if (err_buf && err_cap) snprintf(err_buf, err_cap, "USB write failed");
            return -1;
        }
        remain -= (uint32_t)chunk;
    }
    free(buf);

    rc = fb_read_response(dev, resp, sizeof(resp), 30000);
    if (rc != 0) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "download failed: %s", resp);
        return -1;
    }
    return 0;
}

int fb_flash_file(at_usb_dev_t *dev, const char *partition, const char *path) {
    char resolved[PATH_MAX];
    at_resolve_local_path(path, false, resolved, sizeof(resolved));
    struct stat st;
    if (stat(resolved, &st) != 0) {
        fprintf(stderr, "fastboot: cannot stat '%s': %s\n", path, strerror(errno));
        return 1;
    }
    uint64_t fsize = (uint64_t)st.st_size;
    FILE *fp = fopen(resolved, "rb");
    if (!fp) {
        fprintf(stderr, "fastboot: cannot open '%s': %s\n", path, strerror(errno));
        return 1;
    }

    uint32_t magic = 0;
    bool is_sparse = (fread(&magic, 1, 4, fp) == 4 && magic == SPARSE_HEADER_MAGIC);
    rewind(fp);

    uint64_t max_dl = fb_get_max_download_size(dev);
    char err[256] = {0};
    char flash_cmd[128];
    snprintf(flash_cmd, sizeof(flash_cmd), "flash:%s", partition);

    /* Direct single-shot download if image fits within max-download-size */
    if (fsize <= max_dl) {
        double t0 = now_sec();
        fprintf(stderr, "Sending '%s' (%llu KB)...\n",
                partition, (unsigned long long)(fsize / 1024));
        if (fb_download_stream_file(dev, fp, (uint32_t)fsize, err, sizeof(err)) != 0) {
            fprintf(stderr, "FAILED (%s)\n", err);
            fclose(fp);
            return 1;
        }
        fclose(fp);
        fprintf(stderr, "OKAY [%.3fs]\n", now_sec() - t0);

        t0 = now_sec();
        fprintf(stderr, "Writing '%s'...\n", partition);
        char resp[256] = {0};
        if (fb_command(dev, flash_cmd, resp, sizeof(resp), 120000) != 0) {
            fprintf(stderr, "FAILED (remote: '%s')\n", resp);
            return 1;
        }
        fprintf(stderr, "OKAY [%.3fs]\n", now_sec() - t0);
        return 0;
    }

    if (is_sparse) {
        fprintf(stderr, "fastboot: sparse image (%llu MB) exceeds max-download-size (%llu MB)\n",
                (unsigned long long)(fsize / (1024 * 1024)),
                (unsigned long long)(max_dl / (1024 * 1024)));
        fclose(fp);
        return 1;
    }

    /* Auto-sparsify oversized raw image into sequential sparse chunks */
    const uint32_t blk_sz = 4096;
    uint32_t total_blks = (uint32_t)((fsize + blk_sz - 1) / blk_sz);
    uint64_t max_payload = (max_dl > 65536) ? ((max_dl - 4096) & ~(uint64_t)(blk_sz - 1)) : 65536;
    uint32_t blks_per_part = (uint32_t)(max_payload / blk_sz);
    uint32_t num_parts = (total_blks + blks_per_part - 1) / blks_per_part;

    uint32_t cur_blk = 0;
    for (uint32_t part = 1; part <= num_parts; part++) {
        uint32_t nblks = total_blks - cur_blk;
        if (nblks > blks_per_part) nblks = blks_per_part;
        uint32_t raw_bytes = nblks * blk_sz;

        bool need_skip = (cur_blk > 0);
        bool need_tail = (cur_blk + nblks < total_blks);
        uint32_t nchunks = 1 + (need_skip ? 1 : 0) + (need_tail ? 1 : 0);
        uint32_t sparse_total = (uint32_t)(sizeof(sparse_header_t) +
                                           nchunks * sizeof(sparse_chunk_header_t) +
                                           raw_bytes);

        sparse_header_t sh;
        memset(&sh, 0, sizeof(sh));
        sh.magic = SPARSE_HEADER_MAGIC;
        sh.major_version = 1;
        sh.minor_version = 0;
        sh.file_hdr_sz = sizeof(sparse_header_t);
        sh.chunk_hdr_sz = sizeof(sparse_chunk_header_t);
        sh.blk_sz = blk_sz;
        sh.total_blks = total_blks;
        sh.total_chunks = nchunks;

        double t0 = now_sec();
        fprintf(stderr, "Sending sparse '%s' %u/%u (%u KB)...\n",
                partition, part, num_parts, sparse_total / 1024);

        char cmd[64], resp[256] = {0};
        snprintf(cmd, sizeof(cmd), "download:%08x", sparse_total);
        if (fb_command(dev, cmd, resp, sizeof(resp), 10000) != 1) {
            fprintf(stderr, "FAILED (download rejected: %s)\n", resp);
            fclose(fp);
            return 1;
        }

        if (at_usb_write_exact(dev, &sh, sizeof(sh), 30000, false) != 0) {
            fprintf(stderr, "FAILED (USB write sparse header)\n");
            fclose(fp);
            return 1;
        }

        if (need_skip) {
            sparse_chunk_header_t ch = { SPARSE_CHUNK_DONT_CARE, 0, cur_blk, sizeof(ch) };
            if (at_usb_write_exact(dev, &ch, sizeof(ch), 30000, false) != 0) {
                fclose(fp);
                return 1;
            }
        }

        sparse_chunk_header_t rch = { SPARSE_CHUNK_RAW, 0, nblks,
                                      (uint32_t)(sizeof(rch) + raw_bytes) };
        if (at_usb_write_exact(dev, &rch, sizeof(rch), 30000, false) != 0) {
            fclose(fp);
            return 1;
        }

        uint8_t *buf = (uint8_t *)malloc(65536);
        uint32_t remain = raw_bytes;
        while (remain > 0) {
            size_t chunk = (remain > 65536) ? 65536 : remain;
            size_t got = fread(buf, 1, chunk, fp);
            if (got < chunk) {
                memset(buf + got, 0, chunk - got); /* Pad final block */
            }
            if (at_usb_write_exact(dev, buf, chunk, 30000, false) != 0) {
                free(buf);
                fclose(fp);
                return 1;
            }
            remain -= (uint32_t)chunk;
        }
        free(buf);

        if (need_tail) {
            sparse_chunk_header_t tch = { SPARSE_CHUNK_DONT_CARE, 0,
                                          total_blks - (cur_blk + nblks), sizeof(tch) };
            if (at_usb_write_exact(dev, &tch, sizeof(tch), 30000, false) != 0) {
                fclose(fp);
                return 1;
            }
        }

        if (fb_read_response(dev, resp, sizeof(resp), 30000) != 0) {
            fprintf(stderr, "FAILED (%s)\n", resp);
            fclose(fp);
            return 1;
        }
        fprintf(stderr, "OKAY [%.3fs]\n", now_sec() - t0);

        t0 = now_sec();
        fprintf(stderr, "Writing '%s' %u/%u...\n", partition, part, num_parts);
        if (fb_command(dev, flash_cmd, resp, sizeof(resp), 120000) != 0) {
            fprintf(stderr, "FAILED (remote: '%s')\n", resp);
            fclose(fp);
            return 1;
        }
        fprintf(stderr, "OKAY [%.3fs]\n", now_sec() - t0);
        cur_blk += nblks;
    }

    fclose(fp);
    return 0;
}

int fb_boot_file(at_usb_dev_t *dev, const char *path) {
    char resolved[PATH_MAX];
    at_resolve_local_path(path, false, resolved, sizeof(resolved));
    struct stat st;
    if (stat(resolved, &st) != 0) {
        fprintf(stderr, "fastboot: cannot stat '%s': %s\n", path, strerror(errno));
        return 1;
    }
    FILE *fp = fopen(resolved, "rb");
    if (!fp) {
        fprintf(stderr, "fastboot: cannot open '%s': %s\n", path, strerror(errno));
        return 1;
    }

    double t0 = now_sec();
    fprintf(stderr, "Sending 'boot.img' (%llu KB)...\n",
            (unsigned long long)(st.st_size / 1024));
    char err[256] = {0};
    if (fb_download_stream_file(dev, fp, (uint32_t)st.st_size, err, sizeof(err)) != 0) {
        fprintf(stderr, "FAILED (%s)\n", err);
        fclose(fp);
        return 1;
    }
    fclose(fp);
    fprintf(stderr, "OKAY [%.3fs]\n", now_sec() - t0);

    t0 = now_sec();
    fprintf(stderr, "Booting...\n");
    char resp[256] = {0};
    if (fb_command(dev, "boot", resp, sizeof(resp), 30000) != 0) {
        fprintf(stderr, "FAILED (remote: '%s')\n", resp);
        return 1;
    }
    fprintf(stderr, "OKAY [%.3fs]\n", now_sec() - t0);
    return 0;
}
