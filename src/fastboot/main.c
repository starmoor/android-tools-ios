#include "common/at_usb.h"
#include "fastboot/fb_proto.h"

#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void print_usage(void) {
    printf(
        "fastboot (android-tools-ios %s) - Wired USB-C Fastboot for iOS\n\n"
        "Usage: fastboot [options] <command> [args...]\n\n"
        "Options:\n"
        "  -s <serial>          Target specific USB serial\n"
        "  --no-auto-host       Do not auto-swap USB-C port to Host (DFP)\n"
        "  -q                   Suppress status messages\n"
        "  -v, --version        Print version\n"
        "  -h, --help           Show this help\n\n"
        "Commands:\n"
        "  devices              List connected USB Fastboot devices\n"
        "  getvar <name|all>    Display bootloader variable\n"
        "  flash <part> <file>  Flash image to partition (supports raw & sparse)\n"
        "  boot <boot.img>      Download and boot kernel image\n"
        "  erase <partition>    Erase a flash partition\n"
        "  set_active <slot>    Set active A/B slot (a or b)\n"
        "  oem <args...>        Execute OEM-specific command\n"
        "  flashing <cmd>       Lock/unlock bootloader (unlock|lock|get_unlock_ability)\n"
        "  reboot [target]      Reboot (bootloader|recovery|fastboot)\n"
        "  continue             Continue normal boot\n",
        AT_VERSION);
}

static int run_simple_fb_cmd(at_usb_dev_t *dev, const char *cmd, const char *label,
                             unsigned int timeout_ms) {
    char resp[256] = {0};
    if (label) fprintf(stderr, "%s...\n", label);
    int rc = fb_command(dev, cmd, resp, sizeof(resp), timeout_ms);
    if (rc != 0) {
        fprintf(stderr, "FAILED (remote: '%s')\n", resp);
        return 1;
    }
    if (resp[0]) fprintf(stderr, "%s\n", resp);
    fprintf(stderr, "OKAY\n");
    return 0;
}

int main(int argc, char **argv) {
    const char *serial = getenv("ANDROID_SERIAL");
    bool auto_host = true;
    bool quiet = false;

    int i = 1;
    while (i < argc && argv[i][0] == '-') {
        if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            serial = argv[++i];
        } else if (strcmp(argv[i], "--no-auto-host") == 0) {
            auto_host = false;
        } else if (strcmp(argv[i], "-q") == 0) {
            quiet = true;
        } else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--version") == 0) {
            printf("android-tools-ios fastboot %s\n", AT_VERSION);
            return 0;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage();
            return 0;
        } else {
            fprintf(stderr, "fastboot: unknown option '%s'\n", argv[i]);
            return 2;
        }
        i++;
    }

    if (i >= argc) {
        print_usage();
        return 1;
    }

    const char *cmd = argv[i];
    int cmd_argc = argc - i - 1;
    char **cmd_argv = argv + i + 1;

    /* Avoid aborting mid-response when piped (e.g. fastboot getvar all | head) */
    signal(SIGPIPE, SIG_IGN);

    at_usb_ctx_t u;
    char err[256] = {0};
    if (!at_usb_init(&u, err, sizeof(err))) {
        fprintf(stderr, "fastboot: %s\n", err);
        return 1;
    }

    if (strcmp(cmd, "devices") == 0) {
        at_usb_info_t list[16];
        int n = at_usb_list(&u, AT_USB_PROTO_FASTBOOT, list, 16);
        if (n == 0 && auto_host && at_usb_ensure_host(quiet)) {
            for (int k = 0; k < 20 && n == 0; k++) {
                usleep(150 * 1000);
                n = at_usb_list(&u, AT_USB_PROTO_FASTBOOT, list, 16);
            }
        }
        for (int k = 0; k < n; k++) {
            printf("%s\tfastboot\n", list[k].serial);
        }
        at_usb_exit(&u);
        return 0;
    }

    at_usb_dev_t dev;
    if (at_usb_open(&u, AT_USB_PROTO_FASTBOOT, serial, auto_host, quiet,
                    &dev, err, sizeof(err)) != 0) {
        fprintf(stderr, "fastboot: %s\n", err);
        at_usb_exit(&u);
        return 1;
    }

    int rc = 0;

    if (strcmp(cmd, "getvar") == 0) {
        if (cmd_argc < 1) {
            fprintf(stderr, "Usage: fastboot getvar <name|all>\n");
            rc = 2;
        } else {
            char fcmd[256], resp[256] = {0};
            snprintf(fcmd, sizeof(fcmd), "getvar:%s", cmd_argv[0]);
            if (fb_command(&dev, fcmd, resp, sizeof(resp), 10000) == 0) {
                printf("%s: %s\n", cmd_argv[0], resp);
            } else {
                fprintf(stderr, "getvar:%s FAILED (%s)\n", cmd_argv[0], resp);
                rc = 1;
            }
        }
    } else if (strcmp(cmd, "flash") == 0) {
        if (cmd_argc < 2) {
            fprintf(stderr, "Usage: fastboot flash <partition> <file>\n");
            rc = 2;
        } else {
            rc = fb_flash_file(&dev, cmd_argv[0], cmd_argv[1]);
        }
    } else if (strcmp(cmd, "boot") == 0) {
        if (cmd_argc < 1) {
            fprintf(stderr, "Usage: fastboot boot <boot.img>\n");
            rc = 2;
        } else {
            rc = fb_boot_file(&dev, cmd_argv[0]);
        }
    } else if (strcmp(cmd, "erase") == 0) {
        if (cmd_argc < 1) {
            fprintf(stderr, "Usage: fastboot erase <partition>\n");
            rc = 2;
        } else {
            char fcmd[128], label[160];
            snprintf(fcmd, sizeof(fcmd), "erase:%s", cmd_argv[0]);
            snprintf(label, sizeof(label), "Erasing '%s'", cmd_argv[0]);
            rc = run_simple_fb_cmd(&dev, fcmd, label, 60000);
        }
    } else if (strcmp(cmd, "set_active") == 0) {
        if (cmd_argc < 1) {
            fprintf(stderr, "Usage: fastboot set_active <slot>\n");
            rc = 2;
        } else {
            char fcmd[64], label[96];
            snprintf(fcmd, sizeof(fcmd), "set_active:%s", cmd_argv[0]);
            snprintf(label, sizeof(label), "Setting current slot to '%s'", cmd_argv[0]);
            rc = run_simple_fb_cmd(&dev, fcmd, label, 15000);
        }
    } else if (strcmp(cmd, "oem") == 0) {
        if (cmd_argc < 1) {
            fprintf(stderr, "Usage: fastboot oem <args...>\n");
            rc = 2;
        } else {
            char fcmd[512] = "oem";
            for (int k = 0; k < cmd_argc; k++) {
                strncat(fcmd, " ", sizeof(fcmd) - strlen(fcmd) - 1);
                strncat(fcmd, cmd_argv[k], sizeof(fcmd) - strlen(fcmd) - 1);
            }
            rc = run_simple_fb_cmd(&dev, fcmd, NULL, 30000);
        }
    } else if (strcmp(cmd, "flashing") == 0) {
        if (cmd_argc < 1) {
            fprintf(stderr, "Usage: fastboot flashing <unlock|lock|get_unlock_ability>\n");
            rc = 2;
        } else {
            char fcmd[128];
            snprintf(fcmd, sizeof(fcmd), "flashing %s", cmd_argv[0]);
            rc = run_simple_fb_cmd(&dev, fcmd, NULL, 30000);
        }
    } else if (strcmp(cmd, "reboot") == 0) {
        char fcmd[64] = "reboot";
        if (cmd_argc >= 1) {
            if (strcmp(cmd_argv[0], "bootloader") == 0) {
                snprintf(fcmd, sizeof(fcmd), "reboot-bootloader");
            } else if (strcmp(cmd_argv[0], "recovery") == 0) {
                snprintf(fcmd, sizeof(fcmd), "reboot-recovery");
            } else if (strcmp(cmd_argv[0], "fastboot") == 0) {
                snprintf(fcmd, sizeof(fcmd), "reboot-fastboot");
            }
        }
        rc = run_simple_fb_cmd(&dev, fcmd, "Rebooting", 10000);
    } else if (strcmp(cmd, "continue") == 0) {
        rc = run_simple_fb_cmd(&dev, "continue", "Resuming boot", 10000);
    } else {
        fprintf(stderr, "fastboot: unknown command '%s' (try 'fastboot --help')\n", cmd);
        rc = 2;
    }

    at_usb_close(&dev);
    at_usb_exit(&u);
    return rc;
}
