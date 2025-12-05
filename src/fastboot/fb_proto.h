#ifndef FB_PROTO_H
#define FB_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "common/at_usb.h"

#define AT_VERSION "0.1.0"

/*
 * Execute a fastboot command.
 * Returns:
 *   0  -> OKAY (resp contains message after "OKAY")
 *   1  -> DATA (resp contains 8-char hex size after "DATA")
 *  -1  -> FAIL (resp contains error message after "FAIL")
 *  -2  -> USB/transport error
 */
int fb_command(at_usb_dev_t *dev, const char *cmd, char *resp, size_t resp_cap,
               unsigned int timeout_ms);

/* Query getvar:max-download-size (returns default 256MB if unavailable). */
uint64_t fb_get_max_download_size(at_usb_dev_t *dev);

/* Download a raw buffer to the device. */
int fb_download_buf(at_usb_dev_t *dev, const void *buf, uint32_t size,
                    char *err_buf, size_t err_cap);

/* Flash an image file (raw or Android sparse; auto-splits large raw images). */
int fb_flash_file(at_usb_dev_t *dev, const char *partition, const char *path);

/* Download a boot.img and execute 'boot'. */
int fb_boot_file(at_usb_dev_t *dev, const char *path);

#endif /* FB_PROTO_H */
