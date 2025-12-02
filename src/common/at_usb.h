#ifndef AT_USB_H
#define AT_USB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "iuh/libusb_dyn.h"

#define AT_USB_CLASS_VENDOR   0xff
#define AT_USB_SUBCLASS_ADB   0x42
#define AT_USB_PROTO_ADB      0x01
#define AT_USB_PROTO_FASTBOOT 0x03

typedef struct {
    iuh_libusb_t    api;
    libusb_context *ctx;
} at_usb_ctx_t;

typedef struct {
    uint16_t vid;
    uint16_t pid;
    uint8_t  bus;
    uint8_t  addr;
    uint8_t  iface_num;
    uint8_t  ep_in;
    uint8_t  ep_out;
    uint16_t max_packet_size;
    char     serial[128];
    char     product[128];
    char     manufacturer[128];
} at_usb_info_t;

typedef struct {
    at_usb_ctx_t         *u;
    libusb_device_handle *handle;
    at_usb_info_t         info;
    bool                  claimed;
} at_usb_dev_t;

/* Initialize libusb (dynamically loaded via iuh_libusb_load). */
bool at_usb_init(at_usb_ctx_t *u, char *err_buf, size_t err_cap);
void at_usb_exit(at_usb_ctx_t *u);

/*
 * Check USB-C PD role via libiuh; if plugged in as Device (UFP),
 * swap Data Role to Host (DFP) while keeping Power Role unchanged.
 * Returns true if a role swap was performed.
 */
bool at_usb_ensure_host(bool quiet);

/* Enumerate USB devices matching (0xff, 0x42, proto). Returns count found. */
int at_usb_list(at_usb_ctx_t *u, uint8_t proto, at_usb_info_t *out, int max_out);

/*
 * Open a USB device matching proto (and optional serial; NULL opens the first
 * device, or fails if multiple devices exist without serial).
 * If auto_host is true and no device is found, triggers USB-C PD Host swap and
 * waits up to 3.5 seconds for enumeration.
 */
int at_usb_open(at_usb_ctx_t *u, uint8_t proto, const char *serial,
                bool auto_host, bool quiet, at_usb_dev_t *out_dev,
                char *err_buf, size_t err_cap);

void at_usb_close(at_usb_dev_t *dev);

int at_usb_write_exact(at_usb_dev_t *dev, const void *buf, size_t len,
                       unsigned int timeout_ms, bool send_zlp);
int at_usb_read(at_usb_dev_t *dev, void *buf, size_t cap, int *out_len,
                unsigned int timeout_ms);
int at_usb_read_exact(at_usb_dev_t *dev, void *buf, size_t len,
                      unsigned int timeout_ms);

/*
 * Resolve a local filesystem path transparently on roothide jailbreaks
 * (where the user's shell sees /tmp and /var/mobile inside .jbroot-*).
 */
void at_resolve_local_path(const char *path, bool for_write, char *out, size_t out_cap);

#endif /* AT_USB_H */
