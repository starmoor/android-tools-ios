#include "common/at_usb.h"
#include "iuh/usbrole.h"

#include <libgen.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

bool at_usb_init(at_usb_ctx_t *u, char *err_buf, size_t err_cap) {
    memset(u, 0, sizeof(*u));
    if (!iuh_libusb_load(&u->api, err_buf, err_cap)) {
        return false;
    }
    int r = u->api.init(&u->ctx);
    if (r != 0) {
        if (err_buf && err_cap) {
            snprintf(err_buf, err_cap, "libusb_init failed: %s (%d)",
                     u->api.strerror(r), r);
        }
        iuh_libusb_unload(&u->api);
        return false;
    }
    return true;
}

void at_usb_exit(at_usb_ctx_t *u) {
    if (!u) return;
    if (u->ctx && u->api.exit) {
        u->api.exit(u->ctx);
    }
    iuh_libusb_unload(&u->api);
    memset(u, 0, sizeof(*u));
}

bool at_usb_ensure_host(bool quiet) {
    iuh_hpm_t *hpm = NULL;
    if (iuh_hpm_open(&hpm, 0) != IUH_OK) {
        /* Lightning iPhones or devices without AppleHPMARMSPMI: skip silently. */
        return false;
    }
    iuh_status_t st;
    bool swapped = false;
    if (iuh_hpm_get_status(hpm, &st) == IUH_OK) {
        if (st.plug_present && st.data_role == IUH_DATA_ROLE_DEVICE) {
            if (!quiet) {
                fprintf(stderr, "[android-tools] USB-C port is in Device (UFP) mode; swapping to Host (DFP)...\n");
            }
            if (iuh_swap_to_host(hpm, NULL) == IUH_OK) {
                swapped = true;
            }
        }
    }
    iuh_hpm_close(hpm);
    return swapped;
}

static bool probe_device(at_usb_ctx_t *u, libusb_device *dev, uint8_t proto,
                         at_usb_info_t *info) {
    struct libusb_device_descriptor desc;
    if (u->api.get_device_descriptor(dev, &desc) != 0) return false;

    struct libusb_config_descriptor *cfg = NULL;
    if (u->api.get_active_config_descriptor(dev, &cfg) != 0 || !cfg) return false;

    bool found = false;
    memset(info, 0, sizeof(*info));

    for (uint8_t i = 0; i < cfg->bNumInterfaces && !found; i++) {
        const struct libusb_interface *iface = &cfg->interface[i];
        for (int a = 0; a < iface->num_altsetting && !found; a++) {
            const struct libusb_interface_descriptor *alt = &iface->altsetting[a];
            if (alt->bInterfaceClass != AT_USB_CLASS_VENDOR ||
                alt->bInterfaceSubClass != AT_USB_SUBCLASS_ADB ||
                alt->bInterfaceProtocol != proto) {
                continue;
            }

            uint8_t ep_in = 0, ep_out = 0;
            uint16_t max_pkt = 512;
            for (uint8_t e = 0; e < alt->bNumEndpoints; e++) {
                const struct libusb_endpoint_descriptor *ep = &alt->endpoint[e];
                if ((ep->bmAttributes & 0x03) != 0x02) continue; /* Bulk only */
                if (ep->bEndpointAddress & 0x80) {
                    if (!ep_in) ep_in = ep->bEndpointAddress;
                } else {
                    if (!ep_out) {
                        ep_out = ep->bEndpointAddress;
                        if (ep->wMaxPacketSize > 0) max_pkt = ep->wMaxPacketSize;
                    }
                }
            }
            if (ep_in && ep_out) {
                info->vid = desc.idVendor;
                info->pid = desc.idProduct;
                info->bus = u->api.get_bus_number(dev);
                info->addr = u->api.get_device_address(dev);
                info->iface_num = alt->bInterfaceNumber;
                info->ep_in = ep_in;
                info->ep_out = ep_out;
                info->max_packet_size = max_pkt;
                found = true;
            }
        }
    }
    u->api.free_config_descriptor(cfg);
    if (!found) return false;

    libusb_device_handle *h = NULL;
    if (u->api.open(dev, &h) == 0 && h) {
        if (desc.iSerialNumber) {
            int n = u->api.get_string_descriptor_ascii(
                h, desc.iSerialNumber, (unsigned char *)info->serial, sizeof(info->serial) - 1);
            if (n > 0) info->serial[n] = '\0';
        }
        if (desc.iProduct) {
            int n = u->api.get_string_descriptor_ascii(
                h, desc.iProduct, (unsigned char *)info->product, sizeof(info->product) - 1);
            if (n > 0) info->product[n] = '\0';
        }
        if (desc.iManufacturer) {
            int n = u->api.get_string_descriptor_ascii(
                h, desc.iManufacturer, (unsigned char *)info->manufacturer, sizeof(info->manufacturer) - 1);
            if (n > 0) info->manufacturer[n] = '\0';
        }
        u->api.close(h);
    }

    if (info->serial[0] == '\0') {
        snprintf(info->serial, sizeof(info->serial), "%04x:%04x@%u/%u",
                 info->vid, info->pid, info->bus, info->addr);
    }
    return true;
}

int at_usb_list(at_usb_ctx_t *u, uint8_t proto, at_usb_info_t *out, int max_out) {
    libusb_device **devs = NULL;
    ssize_t cnt = u->api.get_device_list(u->ctx, &devs);
    if (cnt < 0 || !devs) return 0;

    int found = 0;
    for (ssize_t i = 0; i < cnt && found < max_out; i++) {
        at_usb_info_t info;
        if (probe_device(u, devs[i], proto, &info)) {
            out[found++] = info;
        }
    }
    u->api.free_device_list(devs, 1);
    return found;
}

static int try_open_once(at_usb_ctx_t *u, uint8_t proto, const char *serial,
                         at_usb_dev_t *out_dev, char *err_buf, size_t err_cap) {
    libusb_device **devs = NULL;
    ssize_t cnt = u->api.get_device_list(u->ctx, &devs);
    if (cnt < 0 || !devs) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "libusb_get_device_list failed");
        return -1;
    }

    libusb_device *matched_dev = NULL;
    at_usb_info_t matched_info;
    int match_count = 0;

    for (ssize_t i = 0; i < cnt; i++) {
        at_usb_info_t info;
        if (!probe_device(u, devs[i], proto, &info)) continue;
        if (serial && serial[0] != '\0') {
            if (strcmp(info.serial, serial) == 0) {
                matched_dev = devs[i];
                matched_info = info;
                match_count = 1;
                break;
            }
        } else {
            if (match_count == 0) {
                matched_dev = devs[i];
                matched_info = info;
            }
            match_count++;
        }
    }

    if (match_count == 0) {
        u->api.free_device_list(devs, 1);
        if (err_buf && err_cap) {
            if (serial) snprintf(err_buf, err_cap, "device '%s' not found", serial);
            else        snprintf(err_buf, err_cap, "no devices found");
        }
        return -2; /* Not found */
    }
    if (!serial && match_count > 1) {
        u->api.free_device_list(devs, 1);
        if (err_buf && err_cap) {
            snprintf(err_buf, err_cap, "more than one device (%d); specify one with -s <serial>",
                     match_count);
        }
        return -3; /* Ambiguous */
    }

    libusb_device_handle *h = NULL;
    int r = u->api.open(matched_dev, &h);
    u->api.free_device_list(devs, 1);
    if (r != 0 || !h) {
        if (err_buf && err_cap) {
            snprintf(err_buf, err_cap, "libusb_open(%04x:%04x) failed: %s (%d)",
                     matched_info.vid, matched_info.pid, u->api.strerror(r), r);
        }
        return -1;
    }

    if (u->api.set_auto_detach_kernel_driver) {
        u->api.set_auto_detach_kernel_driver(h, 1);
    }

    r = u->api.claim_interface(h, matched_info.iface_num);
    if (r != 0) {
        if (err_buf && err_cap) {
            snprintf(err_buf, err_cap, "libusb_claim_interface(%u) failed: %s (%d)",
                     matched_info.iface_num, u->api.strerror(r), r);
        }
        u->api.close(h);
        return -1;
    }

    memset(out_dev, 0, sizeof(*out_dev));
    out_dev->u = u;
    out_dev->handle = h;
    out_dev->info = matched_info;
    out_dev->claimed = true;
    return 0;
}

int at_usb_open(at_usb_ctx_t *u, uint8_t proto, const char *serial,
                bool auto_host, bool quiet, at_usb_dev_t *out_dev,
                char *err_buf, size_t err_cap) {
    int rc = try_open_once(u, proto, serial, out_dev, err_buf, err_cap);
    if (rc == 0 || rc == -3) return rc;

    if (auto_host && rc == -2) {
        if (at_usb_ensure_host(quiet)) {
            for (int attempt = 0; attempt < 25; attempt++) {
                usleep(150 * 1000);
                rc = try_open_once(u, proto, serial, out_dev, err_buf, err_cap);
                if (rc == 0 || rc == -3) return rc;
            }
        }
    }
    return rc;
}

void at_usb_close(at_usb_dev_t *dev) {
    if (!dev || !dev->u || !dev->handle) return;
    if (dev->claimed) {
        dev->u->api.release_interface(dev->handle, dev->info.iface_num);
    }
    dev->u->api.close(dev->handle);
    memset(dev, 0, sizeof(*dev));
}

int at_usb_write_exact(at_usb_dev_t *dev, const void *buf, size_t len,
                       unsigned int timeout_ms, bool send_zlp) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;

    /*
     * On iOS, IOUSBHostUserClient rejects or corrupts bulk OUT transfers
     * backed by read-only __TEXT/__cstring pages (e.g. C string literals like
     * "sync:" or "unroot:"). Always stage into a writable bounce buffer.
     */
    uint8_t stack_buf[4096];
    uint8_t *heap_buf = NULL;
    size_t bounce_cap = sizeof(stack_buf);
    uint8_t *bounce = stack_buf;

    if (len > sizeof(stack_buf)) {
        size_t want = len < 65536 ? len : 65536;
        heap_buf = (uint8_t *)malloc(want);
        if (heap_buf) {
            bounce = heap_buf;
            bounce_cap = want;
        }
    }

    int ret = 0;
    while (sent < len) {
        size_t chunk = len - sent;
        if (chunk > bounce_cap) chunk = bounce_cap;
        memcpy(bounce, p + sent, chunk);
        int xfer = 0;
        int r = dev->u->api.bulk_transfer(dev->handle, dev->info.ep_out,
                                          bounce, (int)chunk, &xfer, timeout_ms);
        if (r == IUH_LIBUSB_ERROR_PIPE) {
            dev->u->api.clear_halt(dev->handle, dev->info.ep_out);
            ret = -1;
            break;
        }
        if (r != 0 && !(r == IUH_LIBUSB_ERROR_TIMEOUT && xfer > 0)) {
            ret = r;
            break;
        }
        if (xfer <= 0) {
            ret = IUH_LIBUSB_ERROR_IO;
            break;
        }
        sent += (size_t)xfer;
    }

    free(heap_buf);
    if (ret != 0) return ret;

    if (send_zlp && len > 0 && dev->info.max_packet_size > 0 &&
        (len % dev->info.max_packet_size) == 0) {
        int xfer = 0;
        dev->u->api.bulk_transfer(dev->handle, dev->info.ep_out,
                                  NULL, 0, &xfer, timeout_ms);
    }
    return 0;
}

int at_usb_read(at_usb_dev_t *dev, void *buf, size_t cap, int *out_len,
                unsigned int timeout_ms) {
    int xfer = 0;
    int r = dev->u->api.bulk_transfer(dev->handle, dev->info.ep_in,
                                      (unsigned char *)buf, (int)cap,
                                      &xfer, timeout_ms);
    if (r == IUH_LIBUSB_ERROR_PIPE) {
        dev->u->api.clear_halt(dev->handle, dev->info.ep_in);
    }
    if (out_len) *out_len = xfer;
    if (r == IUH_LIBUSB_ERROR_TIMEOUT && xfer > 0) return 0;
    return r;
}

int at_usb_read_exact(at_usb_dev_t *dev, void *buf, size_t len,
                      unsigned int timeout_ms) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        size_t chunk = len - got;
        if (chunk > 65536) chunk = 65536;
        int xfer = 0;
        int r = at_usb_read(dev, p + got, chunk, &xfer, timeout_ms);
        if (r != 0) return r;
        if (xfer <= 0) return IUH_LIBUSB_ERROR_IO;
        got += (size_t)xfer;
    }
    return 0;
}

static bool get_roothide_prefix(char *out, size_t cap) {
    char exe[PATH_MAX];
    uint32_t sz = sizeof(exe);
    if (_NSGetExecutablePath(exe, &sz) != 0) return false;
    const char *marker = strstr(exe, "/.jbroot-");
    if (!marker) return false;
    const char *slash = strchr(marker + 1, '/');
    if (!slash) return false;
    size_t len = (size_t)(slash - exe);
    if (len >= cap) return false;
    memcpy(out, exe, len);
    out[len] = '\0';
    return true;
}

void at_resolve_local_path(const char *path, bool for_write, char *out, size_t out_cap) {
    if (!path || !out || out_cap == 0) return;
    snprintf(out, out_cap, "%s", path);
    if (path[0] != '/') return;

    char jbroot[PATH_MAX];
    if (!get_roothide_prefix(jbroot, sizeof(jbroot))) return;
    if (strncmp(path, jbroot, strlen(jbroot)) == 0) return;
    if (strncmp(path, "/rootfs/", 8) == 0) return;

    char cand[PATH_MAX];
    snprintf(cand, sizeof(cand), "%s%s", jbroot, path);

    if (!for_write) {
        if (access(cand, R_OK) == 0) {
            snprintf(out, out_cap, "%s", cand);
        }
        return;
    }

    /* For write: if cand itself or its parent directory exists inside jbroot, use cand. */
    struct stat st;
    if (stat(cand, &st) == 0) {
        snprintf(out, out_cap, "%s", cand);
        return;
    }
    char parent[PATH_MAX];
    snprintf(parent, sizeof(parent), "%s", cand);
    const char *dir = dirname(parent);
    if (dir && stat(dir, &st) == 0 && S_ISDIR(st.st_mode)) {
        snprintf(out, out_cap, "%s", cand);
    }
}
