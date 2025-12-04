#include "adb/adb_proto.h"
#include "adb/adb_sync.h"
#include "common/at_usb.h"

#include <arpa/inet.h>
#include <errno.h>
#include <libgen.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <termios.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void print_usage(void) {
    printf(
        "adb (android-tools-ios %s) - Wired USB-C & TCP Android Debug Bridge for iOS\n\n"
        "Usage: adb [options] <command> [args...]\n\n"
        "Options:\n"
        "  -s <serial|host:port>   Target specific USB serial or TCP endpoint\n"
        "  -d                      USB device only\n"
        "  --no-auto-host          Do not auto-swap USB-C port to Host (DFP)\n"
        "  -q                      Suppress status messages\n"
        "  -v, --version           Print version\n"
        "  -h, --help              Show this help\n\n"
        "Commands:\n"
        "  devices [-l]                  List connected USB ADB devices\n"
        "  wait-for-device               Wait until a USB ADB device appears\n"
        "  shell [command...]            Interactive shell or run remote command\n"
        "  exec-out <command...>         Run remote command without PTY (binary-safe)\n"
        "  push <local> <remote>         Copy local file/directory to device\n"
        "  pull <remote> [local]         Copy remote file/directory to local\n"
        "  ls <remote>                   List remote directory entries\n"
        "  install [-r|-t|-g|-d] <apk>   Push and install an APK\n"
        "  uninstall [-k] <package>      Uninstall a package\n"
        "  sideload <ota.zip>            Sideload OTA package in recovery mode\n"
        "  logcat [args...]              Stream device logs\n"
        "  reboot [mode]                 Reboot (bootloader|recovery|fastboot|sideload)\n"
        "  remount [-R]                  Remount system/vendor partitions read-write\n"
        "  tcpip <port>                  Restart adbd listening on TCP port\n"
        "  usb                           Restart adbd listening on USB\n"
        "  root / unroot                 Restart adbd with/without root privileges\n"
        "  get-state / get-serialno      Print device state or serial number\n"
        "  connect <host[:port]>         Test TCP ADB connection (use -s host:port after)\n"
        "  forward tcp:<loc> tcp:<rem>   Forward local TCP port to device (Ctrl-C stops)\n",
        AT_VERSION);
}

static bool is_tcp_serial(const char *s) {
    if (!s) return false;
    const char *colon = strchr(s, ':');
    if (!colon) return false;
    /* Exclude VID:PID@bus/addr fallback format */
    if (strchr(colon + 1, '@') != NULL) return false;
    return true;
}

static int connect_target(at_usb_ctx_t *u, const char *serial, bool usb_only,
                          bool auto_host, bool quiet, adb_conn_t *conn) {
    char err[256] = {0};
    int rc;
    if (!usb_only && is_tcp_serial(serial)) {
        rc = adb_connect_tcp(serial, quiet, conn, err, sizeof(err));
    } else {
        rc = adb_connect_usb(u, serial, auto_host, quiet, conn, err, sizeof(err));
    }
    if (rc != 0) {
        fprintf(stderr, "adb: %s\n", err[0] ? err : "connection failed");
        return -1;
    }
    return 0;
}

/* --- Non-interactive service runner (shell:cmd, exec:cmd, reboot:, etc.) --- */

static int run_simple_service(adb_conn_t *conn, const char *dest, bool print_output) {
    adb_stream_t st;
    int rc = adb_stream_open(conn, dest, &st, 10000);
    if (rc != 0) {
        fprintf(stderr, "adb: failed to open '%s'\n", dest);
        return 1;
    }
    while (!g_stop) {
        uint8_t *data = NULL;
        int n = adb_stream_read(conn, &st, &data, 500);
        if (n == IUH_LIBUSB_ERROR_TIMEOUT) continue;
        if (n < 0) {
            free(data);
            return 1;
        }
        if (n == 0) {
            free(data);
            break;
        }
        if (print_output && data && n > 0) {
            fwrite(data, 1, (size_t)n, stdout);
            fflush(stdout);
        }
        free(data);
    }
    adb_stream_close(conn, &st);
    return 0;
}

/* --- Interactive PTY Shell --- */

typedef struct {
    adb_conn_t     *conn;
    adb_stream_t   *st;
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    bool            can_write;
    bool            closed;
} shell_io_t;

static void *shell_reader_thread(void *arg) {
    shell_io_t *io = (shell_io_t *)arg;
    while (!g_stop) {
        adb_msg_t msg;
        uint8_t *data = NULL;
        int rc = adb_recv_msg(io->conn, &msg, &data, 250);
        if (rc == IUH_LIBUSB_ERROR_TIMEOUT) continue;
        if (rc != 0) {
            free(data);
            break;
        }
        if (msg.arg1 != io->st->local_id) {
            free(data);
            continue;
        }
        if (msg.command == A_WRTE) {
            if (data && msg.data_length > 0) {
                (void)write(STDOUT_FILENO, data, msg.data_length);
            }
            free(data);
            adb_send_msg(io->conn, A_OKAY, io->st->local_id, io->st->remote_id, NULL, 0, 5000);
        } else if (msg.command == A_OKAY) {
            free(data);
            pthread_mutex_lock(&io->mu);
            io->can_write = true;
            pthread_cond_signal(&io->cv);
            pthread_mutex_unlock(&io->mu);
        } else if (msg.command == A_CLSE) {
            free(data);
            adb_send_msg(io->conn, A_CLSE, io->st->local_id, io->st->remote_id, NULL, 0, 2000);
            break;
        } else {
            free(data);
        }
    }
    pthread_mutex_lock(&io->mu);
    io->closed = true;
    io->can_write = true;
    pthread_cond_broadcast(&io->cv);
    pthread_mutex_unlock(&io->mu);
    return NULL;
}

static int run_interactive_shell(adb_conn_t *conn) {
    adb_stream_t st;
    if (adb_stream_open(conn, "shell:", &st, 10000) != 0) {
        fprintf(stderr, "adb: failed to open interactive shell\n");
        return 1;
    }

    struct termios orig_tio;
    bool raw_tty = false;
    if (isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &orig_tio) == 0) {
        struct termios raw = orig_tio;
        cfmakeraw(&raw);
        if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0) {
            raw_tty = true;
        }
    }

    shell_io_t io;
    memset(&io, 0, sizeof(io));
    io.conn = conn;
    io.st = &st;
    io.can_write = true;
    pthread_mutex_init(&io.mu, NULL);
    pthread_cond_init(&io.cv, NULL);

    pthread_t th;
    pthread_create(&th, NULL, shell_reader_thread, &io);

    uint8_t buf[1024];
    while (!g_stop) {
        pthread_mutex_lock(&io.mu);
        bool done = io.closed;
        pthread_mutex_unlock(&io.mu);
        if (done) break;

        struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN };
        int pr = poll(&pfd, 1, 100);
        if (pr <= 0) continue;
        if (!(pfd.revents & POLLIN)) {
            if (pfd.revents & (POLLHUP | POLLERR)) break;
            continue;
        }

        ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
        if (n <= 0) break;

        pthread_mutex_lock(&io.mu);
        while (!io.can_write && !io.closed && !g_stop) {
            pthread_cond_wait(&io.cv, &io.mu);
        }
        if (io.closed || g_stop) {
            pthread_mutex_unlock(&io.mu);
            break;
        }
        io.can_write = false;
        pthread_mutex_unlock(&io.mu);

        if (adb_send_msg(conn, A_WRTE, st.local_id, st.remote_id, buf, (uint32_t)n, 5000) != 0) {
            break;
        }
    }

    adb_stream_close(conn, &st);
    g_stop = 1;
    pthread_join(th, NULL);
    pthread_cond_destroy(&io.cv);
    pthread_mutex_destroy(&io.mu);

    if (raw_tty) {
        tcsetattr(STDIN_FILENO, TCSANOW, &orig_tio);
    }
    return 0;
}

/* --- Foreground TCP Forwarder (adb forward tcp:<local> tcp:<remote>) --- */

static int run_forward(adb_conn_t *conn, const char *local_spec, const char *remote_spec) {
    if (strncmp(local_spec, "tcp:", 4) != 0) {
        fprintf(stderr, "adb: local forward spec must start with tcp:\n");
        return 1;
    }
    int lport = atoi(local_spec + 4);
    if (lport <= 0 || lport > 65535) {
        fprintf(stderr, "adb: invalid local port '%s'\n", local_spec);
        return 1;
    }

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        perror("socket");
        return 1;
    }
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)lport);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(srv, 4) != 0) {
        fprintf(stderr, "adb: cannot listen on 127.0.0.1:%d: %s\n", lport, strerror(errno));
        close(srv);
        return 1;
    }

    printf("Forwarding 127.0.0.1:%d -> %s (press Ctrl-C to stop)\n", lport, remote_spec);
    fflush(stdout);

    while (!g_stop) {
        struct pollfd pfd = { .fd = srv, .events = POLLIN };
        if (poll(&pfd, 1, 200) <= 0) continue;

        int cli = accept(srv, NULL, NULL);
        if (cli < 0) continue;

        adb_stream_t st;
        if (adb_stream_open(conn, remote_spec, &st, 5000) != 0) {
            close(cli);
            continue;
        }

        uint8_t buf[16384];
        while (!g_stop && st.open) {
            struct pollfd cpfd = { .fd = cli, .events = POLLIN };
            if (poll(&cpfd, 1, 20) > 0 && (cpfd.revents & POLLIN)) {
                ssize_t n = recv(cli, buf, sizeof(buf), 0);
                if (n <= 0) break;
                if (adb_stream_write(conn, &st, buf, (size_t)n, 5000) != 0) break;
            }
            uint8_t *rdata = NULL;
            int rn = adb_stream_read(conn, &st, &rdata, 20);
            if (rn > 0 && rdata) {
                size_t sent = 0;
                while (sent < (size_t)rn) {
                    ssize_t w = send(cli, rdata + sent, (size_t)rn - sent, 0);
                    if (w <= 0) break;
                    sent += (size_t)w;
                }
                free(rdata);
            } else {
                free(rdata);
                if (rn == 0 || (rn < 0 && rn != IUH_LIBUSB_ERROR_TIMEOUT)) break;
            }
        }
        adb_stream_close(conn, &st);
        close(cli);
    }

    close(srv);
    return 0;
}

/* --- Command Builders --- */

static void join_args(int argc, char **argv, char *out, size_t cap) {
    size_t pos = 0;
    out[0] = '\0';
    for (int i = 0; i < argc; i++) {
        int n = snprintf(out + pos, cap - pos, "%s%s", (i > 0 ? " " : ""), argv[i]);
        if (n < 0 || (size_t)n >= cap - pos) break;
        pos += (size_t)n;
    }
}

int main(int argc, char **argv) {
    const char *serial = getenv("ANDROID_SERIAL");
    bool usb_only = false;
    bool auto_host = true;
    bool quiet = false;

    int i = 1;
    while (i < argc && argv[i][0] == '-') {
        if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            serial = argv[++i];
        } else if (strcmp(argv[i], "-d") == 0) {
            usb_only = true;
        } else if (strcmp(argv[i], "-e") == 0) {
            /* Accepted for CLI compatibility */
        } else if (strcmp(argv[i], "--no-auto-host") == 0) {
            auto_host = false;
        } else if (strcmp(argv[i], "-q") == 0) {
            quiet = true;
        } else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--version") == 0) {
            printf("android-tools-ios adb %s\n", AT_VERSION);
            return 0;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage();
            return 0;
        } else {
            fprintf(stderr, "adb: unknown option '%s'\n", argv[i]);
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

    if (strcmp(cmd, "version") == 0) {
        printf("android-tools-ios adb %s\n", AT_VERSION);
        return 0;
    }
    if (strcmp(cmd, "help") == 0) {
        print_usage();
        return 0;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    at_usb_ctx_t u;
    bool need_usb = !(cmd && strcmp(cmd, "connect") == 0) &&
                    !(!usb_only && is_tcp_serial(serial));
    if (need_usb) {
        char err[256] = {0};
        if (!at_usb_init(&u, err, sizeof(err))) {
            fprintf(stderr, "adb: %s\n", err);
            return 1;
        }
    }

    /* --- devices [-l] --- */
    if (strcmp(cmd, "devices") == 0) {
        bool long_fmt = (cmd_argc > 0 && strcmp(cmd_argv[0], "-l") == 0);
        at_usb_info_t list[16];
        int n = at_usb_list(&u, AT_USB_PROTO_ADB, list, 16);
        if (n == 0 && auto_host && at_usb_ensure_host(quiet)) {
            for (int k = 0; k < 20 && n == 0; k++) {
                usleep(150 * 1000);
                n = at_usb_list(&u, AT_USB_PROTO_ADB, list, 16);
            }
        }
        printf("List of devices attached\n");
        for (int k = 0; k < n; k++) {
            if (long_fmt) {
                printf("%-22s device usb:%u-%u vid:%04x pid:%04x",
                       list[k].serial, list[k].bus, list[k].addr,
                       list[k].vid, list[k].pid);
                if (list[k].product[0]) printf(" product:%s", list[k].product);
                printf("\n");
            } else {
                printf("%s\tdevice\n", list[k].serial);
            }
        }
        printf("\n");
        at_usb_exit(&u);
        return 0;
    }

    /* --- wait-for-device --- */
    if (strcmp(cmd, "wait-for-device") == 0) {
        if (auto_host) at_usb_ensure_host(quiet);
        while (!g_stop) {
            at_usb_info_t list[16];
            int n = at_usb_list(&u, AT_USB_PROTO_ADB, list, 16);
            for (int k = 0; k < n; k++) {
                if (!serial || strcmp(list[k].serial, serial) == 0) {
                    at_usb_exit(&u);
                    return 0;
                }
            }
            usleep(250 * 1000);
        }
        at_usb_exit(&u);
        return 1;
    }

    /* --- connect <host[:port]> --- */
    if (strcmp(cmd, "connect") == 0) {
        if (cmd_argc < 1) {
            fprintf(stderr, "Usage: adb connect <host[:port]>\n");
            return 2;
        }
        adb_conn_t conn;
        char err[256] = {0};
        if (adb_connect_tcp(cmd_argv[0], quiet, &conn, err, sizeof(err)) != 0) {
            fprintf(stderr, "adb: %s\n", err);
            return 1;
        }
        printf("connected to %s (%s)\n", conn.serial, conn.banner);
        printf("Use: adb -s %s <command>\n", conn.serial);
        adb_disconnect(&conn);
        return 0;
    }

    /* --- Commands requiring an active ADB connection --- */
    adb_conn_t conn;
    if (connect_target(&u, serial, usb_only, auto_host, quiet, &conn) != 0) {
        if (need_usb) at_usb_exit(&u);
        return 1;
    }

    int rc = 0;

    if (strcmp(cmd, "shell") == 0) {
        if (cmd_argc == 0 && isatty(STDIN_FILENO)) {
            rc = run_interactive_shell(&conn);
        } else {
            char dest[4096];
            char joined[4000];
            join_args(cmd_argc, cmd_argv, joined, sizeof(joined));
            snprintf(dest, sizeof(dest), "shell:%s", joined);
            rc = run_simple_service(&conn, dest, true);
        }
    } else if (strcmp(cmd, "exec-out") == 0) {
        if (cmd_argc < 1) {
            fprintf(stderr, "Usage: adb exec-out <command...>\n");
            rc = 2;
        } else {
            char dest[4096];
            char joined[4000];
            join_args(cmd_argc, cmd_argv, joined, sizeof(joined));
            snprintf(dest, sizeof(dest), "exec:%s", joined);
            rc = run_simple_service(&conn, dest, true);
        }
    } else if (strcmp(cmd, "push") == 0) {
        if (cmd_argc < 2) {
            fprintf(stderr, "Usage: adb push <local> <remote>\n");
            rc = 2;
        } else {
            rc = adb_sync_push(&conn, cmd_argv[0], cmd_argv[1]);
        }
    } else if (strcmp(cmd, "pull") == 0) {
        if (cmd_argc < 1) {
            fprintf(stderr, "Usage: adb pull <remote> [local]\n");
            rc = 2;
        } else {
            rc = adb_sync_pull(&conn, cmd_argv[0], cmd_argc >= 2 ? cmd_argv[1] : NULL);
        }
    } else if (strcmp(cmd, "ls") == 0) {
        if (cmd_argc < 1) {
            fprintf(stderr, "Usage: adb ls <remote>\n");
            rc = 2;
        } else {
            rc = adb_sync_ls(&conn, cmd_argv[0]);
        }
    } else if (strcmp(cmd, "install") == 0) {
        char pm_flags[256] = "";
        const char *apk = NULL;
        for (int k = 0; k < cmd_argc; k++) {
            if (cmd_argv[k][0] == '-') {
                strncat(pm_flags, cmd_argv[k], sizeof(pm_flags) - strlen(pm_flags) - 2);
                strncat(pm_flags, " ", sizeof(pm_flags) - strlen(pm_flags) - 1);
            } else {
                apk = cmd_argv[k];
            }
        }
        if (!apk) {
            fprintf(stderr, "Usage: adb install [-r] [-t] [-g] [-d] <file.apk>\n");
            rc = 2;
        } else {
            char tmp_copy[PATH_MAX];
            snprintf(tmp_copy, sizeof(tmp_copy), "%s", apk);
            char remote_apk[PATH_MAX];
            snprintf(remote_apk, sizeof(remote_apk), "/data/local/tmp/%s", basename(tmp_copy));
            rc = adb_sync_push(&conn, apk, remote_apk);
            if (rc == 0) {
                char dest[PATH_MAX + 320];
                snprintf(dest, sizeof(dest), "shell:pm install %s'%s'; rm -f '%s'",
                         pm_flags, remote_apk, remote_apk);
                rc = run_simple_service(&conn, dest, true);
            }
        }
    } else if (strcmp(cmd, "uninstall") == 0) {
        if (cmd_argc < 1) {
            fprintf(stderr, "Usage: adb uninstall [-k] <package>\n");
            rc = 2;
        } else {
            char joined[512], dest[600];
            join_args(cmd_argc, cmd_argv, joined, sizeof(joined));
            snprintf(dest, sizeof(dest), "shell:pm uninstall %s", joined);
            rc = run_simple_service(&conn, dest, true);
        }
    } else if (strcmp(cmd, "sideload") == 0) {
        if (cmd_argc < 1) {
            fprintf(stderr, "Usage: adb sideload <ota.zip>\n");
            rc = 2;
        } else {
            rc = adb_sideload(&conn, cmd_argv[0], &g_stop);
        }
    } else if (strcmp(cmd, "logcat") == 0) {
        char joined[2048], dest[2100];
        join_args(cmd_argc, cmd_argv, joined, sizeof(joined));
        snprintf(dest, sizeof(dest), "shell:logcat %s", joined);
        rc = run_simple_service(&conn, dest, true);
    } else if (strcmp(cmd, "reboot") == 0) {
        char dest[128];
        snprintf(dest, sizeof(dest), "reboot:%s", cmd_argc >= 1 ? cmd_argv[0] : "");
        rc = run_simple_service(&conn, dest, true);
    } else if (strcmp(cmd, "remount") == 0) {
        char dest[128];
        if (cmd_argc >= 1) {
            char joined[96];
            join_args(cmd_argc, cmd_argv, joined, sizeof(joined));
            snprintf(dest, sizeof(dest), "remount:%s", joined);
        } else {
            snprintf(dest, sizeof(dest), "remount:");
        }
        rc = run_simple_service(&conn, dest, true);
    } else if (strcmp(cmd, "tcpip") == 0) {
        if (cmd_argc < 1) {
            fprintf(stderr, "Usage: adb tcpip <port>\n");
            rc = 2;
        } else {
            char dest[64];
            snprintf(dest, sizeof(dest), "tcpip:%s", cmd_argv[0]);
            rc = run_simple_service(&conn, dest, true);
        }
    } else if (strcmp(cmd, "usb") == 0) {
        rc = run_simple_service(&conn, "usb:", true);
    } else if (strcmp(cmd, "root") == 0) {
        rc = run_simple_service(&conn, "root:", true);
    } else if (strcmp(cmd, "unroot") == 0) {
        rc = run_simple_service(&conn, "unroot:", true);
    } else if (strcmp(cmd, "get-state") == 0) {
        const char *colon = strchr(conn.banner, ':');
        if (colon && colon > conn.banner) {
            printf("%.*s\n", (int)(colon - conn.banner), conn.banner);
        } else {
            printf("device\n");
        }
    } else if (strcmp(cmd, "get-serialno") == 0) {
        printf("%s\n", conn.serial);
    } else if (strcmp(cmd, "forward") == 0) {
        if (cmd_argc < 2) {
            fprintf(stderr, "Usage: adb forward tcp:<local> tcp:<remote>\n");
            rc = 2;
        } else {
            rc = run_forward(&conn, cmd_argv[0], cmd_argv[1]);
        }
    } else {
        fprintf(stderr, "adb: unknown command '%s' (try 'adb --help')\n", cmd);
        rc = 2;
    }

    adb_disconnect(&conn);
    if (need_usb) at_usb_exit(&u);
    return rc;
}
