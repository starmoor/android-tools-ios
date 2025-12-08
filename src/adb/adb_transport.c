#include "adb/adb_proto.h"
#include "common/at_rsa.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static uint32_t adb_checksum(const uint8_t *data, uint32_t len) {
    uint32_t sum = 0;
    for (uint32_t i = 0; i < len; i++) {
        sum += data[i];
    }
    return sum;
}

static int tcp_write_exact(int fd, const void *buf, size_t len, unsigned int timeout_ms) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        if (timeout_ms > 0) {
            struct pollfd pfd = { .fd = fd, .events = POLLOUT };
            int pr = poll(&pfd, 1, (int)timeout_ms);
            if (pr == 0) return IUH_LIBUSB_ERROR_TIMEOUT;
            if (pr < 0) {
                if (errno == EINTR) continue;
                return -1;
            }
        }
        ssize_t n = send(fd, p + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

static int tcp_read_exact(int fd, void *buf, size_t len, unsigned int timeout_ms) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        if (timeout_ms > 0) {
            struct pollfd pfd = { .fd = fd, .events = POLLIN };
            int pr = poll(&pfd, 1, (int)timeout_ms);
            if (pr == 0) return IUH_LIBUSB_ERROR_TIMEOUT;
            if (pr < 0) {
                if (errno == EINTR) continue;
                return -1;
            }
        }
        ssize_t n = recv(fd, p + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        got += (size_t)n;
    }
    return 0;
}

int adb_send_msg(adb_conn_t *conn, uint32_t cmd, uint32_t arg0, uint32_t arg1,
                 const void *data, uint32_t len, unsigned int timeout_ms) {
    adb_msg_t hdr;
    hdr.command = cmd;
    hdr.arg0 = arg0;
    hdr.arg1 = arg1;
    hdr.data_length = len;
    hdr.data_check = (len > 0 && data) ? adb_checksum((const uint8_t *)data, len) : 0;
    hdr.magic = cmd ^ 0xffffffffu;

    pthread_mutex_lock(&conn->write_mu);
    int rc = 0;
    if (conn->type == ADB_TRANSPORT_USB) {
        rc = at_usb_write_exact(&conn->usb, &hdr, sizeof(hdr), timeout_ms, false);
        if (rc == 0 && len > 0 && data) {
            rc = at_usb_write_exact(&conn->usb, data, len, timeout_ms, true);
        }
    } else {
        rc = tcp_write_exact(conn->sock_fd, &hdr, sizeof(hdr), timeout_ms);
        if (rc == 0 && len > 0 && data) {
            rc = tcp_write_exact(conn->sock_fd, data, len, timeout_ms);
        }
    }
    pthread_mutex_unlock(&conn->write_mu);
    return rc;
}

int adb_recv_msg(adb_conn_t *conn, adb_msg_t *msg, uint8_t **out_data,
                 unsigned int timeout_ms) {
    if (out_data) *out_data = NULL;
    int rc;
    if (conn->type == ADB_TRANSPORT_USB) {
        rc = at_usb_read_exact(&conn->usb, msg, sizeof(*msg), timeout_ms);
    } else {
        rc = tcp_read_exact(conn->sock_fd, msg, sizeof(*msg), timeout_ms);
    }
    if (rc != 0) return rc;

    if (msg->magic != (msg->command ^ 0xffffffffu)) {
        return -1;
    }
    if (msg->data_length > 1024u * 1024u) {
        return -1;
    }

    if (msg->data_length > 0) {
        uint8_t *buf = (uint8_t *)malloc(msg->data_length + 1);
        if (!buf) return -1;
        unsigned int payload_to = (timeout_ms > 0 && timeout_ms < 5000) ? 5000 : timeout_ms;
        if (conn->type == ADB_TRANSPORT_USB) {
            rc = at_usb_read_exact(&conn->usb, buf, msg->data_length, payload_to);
        } else {
            rc = tcp_read_exact(conn->sock_fd, buf, msg->data_length, payload_to);
        }
        if (rc != 0) {
            free(buf);
            return rc;
        }
        buf[msg->data_length] = '\0';
        if (out_data) *out_data = buf;
        else free(buf);
    }
    return 0;
}

static uint32_t parse_peer_features(const char *banner) {
    if (!banner) return 0;
    const char *p = strstr(banner, "features=");
    if (!p) return 0;
    p += 9; /* skip "features=" */

    uint32_t feats = 0;
    while (*p && *p != ';') {
        const char *start = p;
        while (*p && *p != ',' && *p != ';') p++;
        size_t len = (size_t)(p - start);
        if (len == 8 && memcmp(start, "shell_v2", 8) == 0) {
            feats |= ADB_FEAT_SHELL_V2;
        } else if (len == 3 && memcmp(start, "cmd", 3) == 0) {
            feats |= ADB_FEAT_CMD;
        } else if (len == 7 && memcmp(start, "stat_v2", 7) == 0) {
            feats |= ADB_FEAT_STAT_V2;
        } else if (len == 5 && memcmp(start, "ls_v2", 5) == 0) {
            feats |= ADB_FEAT_LS_V2;
        } else if (len == 11 && memcmp(start, "sendrecv_v2", 11) == 0) {
            feats |= ADB_FEAT_SENDRECV_V2;
        } else if (len == 11 && memcmp(start, "delayed_ack", 11) == 0) {
            feats |= ADB_FEAT_DELAYED_ACK;
        }
        if (*p == ',') p++;
    }
    return feats;
}

static int adb_handshake(adb_conn_t *conn, bool quiet, char *err_buf, size_t err_cap) {
    const char *host_banner = "host::features=cmd,stat_v2,shell_v2";
    if (adb_send_msg(conn, A_CNXN, A_VERSION, ADB_MAX_PAYLOAD,
                     host_banner, (uint32_t)(strlen(host_banner) + 1), 5000) != 0) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "failed to send CNXN");
        return -1;
    }

    at_rsa_key_t key;
    bool key_loaded = false;
    bool sent_sig = false;
    bool sent_pub = false;

    for (int step = 0; step < 8; step++) {
        adb_msg_t msg;
        uint8_t *data = NULL;
        unsigned int to = sent_pub ? 60000 : 10000;
        int rc = adb_recv_msg(conn, &msg, &data, to);
        if (rc != 0) {
            if (err_buf && err_cap) {
                if (sent_pub && rc == IUH_LIBUSB_ERROR_TIMEOUT) {
                    snprintf(err_buf, err_cap, "timed out waiting for authorization on device");
                } else {
                    snprintf(err_buf, err_cap, "handshake read failed (%d)", rc);
                }
            }
            if (key_loaded) at_rsa_free(&key);
            return -1;
        }

        if (msg.command == A_CNXN) {
            conn->peer_version = msg.arg0;
            conn->max_payload = (msg.arg1 > 0 && msg.arg1 < ADB_MAX_PAYLOAD)
                                    ? msg.arg1
                                    : ADB_MAX_PAYLOAD;
            if (data && msg.data_length > 0) {
                size_t copy_n = msg.data_length < sizeof(conn->banner) - 1
                                    ? msg.data_length
                                    : sizeof(conn->banner) - 1;
                memcpy(conn->banner, data, copy_n);
                conn->banner[copy_n] = '\0';
                conn->features = parse_peer_features(conn->banner);
            }
            free(data);
            if (key_loaded) at_rsa_free(&key);
            conn->connected = true;
            return 0;
        }

        if (msg.command == A_AUTH && msg.arg0 == ADB_AUTH_TOKEN) {
            if (!key_loaded) {
                if (!at_rsa_load_or_create(&key, err_buf, err_cap)) {
                    free(data);
                    return -1;
                }
                key_loaded = true;
            }

            if (!sent_sig) {
                uint8_t sig[512];
                size_t sig_len = sizeof(sig);
                if (!data || !at_rsa_sign_token(&key, data, msg.data_length,
                                                sig, &sig_len, err_buf, err_cap)) {
                    free(data);
                    at_rsa_free(&key);
                    return -1;
                }
                free(data);
                if (adb_send_msg(conn, A_AUTH, ADB_AUTH_SIGNATURE, 0,
                                 sig, (uint32_t)sig_len, 5000) != 0) {
                    if (err_buf && err_cap) snprintf(err_buf, err_cap, "failed to send AUTH signature");
                    at_rsa_free(&key);
                    return -1;
                }
                sent_sig = true;
                continue;
            }

            if (!sent_pub) {
                free(data);
                if (!quiet) {
                    fprintf(stderr, "[adb] Waiting for USB debugging authorization on Android device...\n");
                }
                if (adb_send_msg(conn, A_AUTH, ADB_AUTH_RSAPUBLICKEY, 0,
                                 key.pub_b64, (uint32_t)(strlen(key.pub_b64) + 1), 5000) != 0) {
                    if (err_buf && err_cap) snprintf(err_buf, err_cap, "failed to send AUTH public key");
                    at_rsa_free(&key);
                    return -1;
                }
                sent_pub = true;
                continue;
            }
        }

        /* Ignore stray CLSE/OKAY from a previous unclosed session */
        free(data);
    }

    if (key_loaded) at_rsa_free(&key);
    if (err_buf && err_cap) snprintf(err_buf, err_cap, "ADB handshake failed");
    return -1;
}

int adb_connect_usb(at_usb_ctx_t *u, const char *serial, bool auto_host,
                    bool quiet, adb_conn_t *conn, char *err_buf, size_t err_cap) {
    memset(conn, 0, sizeof(*conn));
    conn->type = ADB_TRANSPORT_USB;
    conn->sock_fd = -1;
    conn->max_payload = 4096;
    conn->next_local_id = 1;
    pthread_mutex_init(&conn->write_mu, NULL);

    if (at_usb_open(u, AT_USB_PROTO_ADB, serial, auto_host, quiet,
                    &conn->usb, err_buf, err_cap) != 0) {
        pthread_mutex_destroy(&conn->write_mu);
        return -1;
    }
    snprintf(conn->serial, sizeof(conn->serial), "%s", conn->usb.info.serial);

    if (adb_handshake(conn, quiet, err_buf, err_cap) != 0) {
        at_usb_close(&conn->usb);
        pthread_mutex_destroy(&conn->write_mu);
        return -1;
    }
    return 0;
}

int adb_connect_tcp(const char *host_port, bool quiet, adb_conn_t *conn,
                    char *err_buf, size_t err_cap) {
    memset(conn, 0, sizeof(*conn));
    conn->type = ADB_TRANSPORT_TCP;
    conn->sock_fd = -1;
    conn->max_payload = 4096;
    conn->next_local_id = 1;
    pthread_mutex_init(&conn->write_mu, NULL);

    char host[256] = {0};
    char port[16] = "5555";
    const char *colon = strrchr(host_port, ':');
    if (colon) {
        size_t hlen = (size_t)(colon - host_port);
        if (hlen >= sizeof(host)) hlen = sizeof(host) - 1;
        memcpy(host, host_port, hlen);
        host[hlen] = '\0';
        snprintf(port, sizeof(port), "%s", colon + 1);
    } else {
        snprintf(host, sizeof(host), "%s", host_port);
    }

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    int gai = getaddrinfo(host, port, &hints, &res);
    if (gai != 0 || !res) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "resolve %s:%s failed: %s", host, port, gai_strerror(gai));
        pthread_mutex_destroy(&conn->write_mu);
        return -1;
    }

    int fd = -1;
    for (struct addrinfo *rp = res; rp; rp = rp->ai_next) {
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, rp->ai_addr, rp->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "connect %s:%s failed: %s", host, port, strerror(errno));
        pthread_mutex_destroy(&conn->write_mu);
        return -1;
    }

    conn->sock_fd = fd;
    snprintf(conn->serial, sizeof(conn->serial), "%s:%s", host, port);

    if (adb_handshake(conn, quiet, err_buf, err_cap) != 0) {
        close(conn->sock_fd);
        conn->sock_fd = -1;
        pthread_mutex_destroy(&conn->write_mu);
        return -1;
    }
    return 0;
}

void adb_disconnect(adb_conn_t *conn) {
    if (!conn) return;
    if (conn->type == ADB_TRANSPORT_USB) {
        at_usb_close(&conn->usb);
    } else if (conn->sock_fd >= 0) {
        close(conn->sock_fd);
        conn->sock_fd = -1;
    }
    if (conn->connected) {
        pthread_mutex_destroy(&conn->write_mu);
    }
    conn->connected = false;
}

int adb_stream_open(adb_conn_t *conn, const char *dest, adb_stream_t *st,
                    unsigned int timeout_ms) {
    memset(st, 0, sizeof(*st));
    st->local_id = conn->next_local_id++;

    if (adb_send_msg(conn, A_OPEN, st->local_id, 0,
                     dest, (uint32_t)(strlen(dest) + 1), timeout_ms) != 0) {
        return -1;
    }

    for (int tries = 0; tries < 64; tries++) {
        adb_msg_t msg;
        uint8_t *data = NULL;
        int rc = adb_recv_msg(conn, &msg, &data, timeout_ms);
        free(data);
        if (rc != 0) return -1;

        if (msg.command == A_OKAY && msg.arg1 == st->local_id) {
            st->remote_id = msg.arg0;
            st->open = true;
            return 0;
        }
        if (msg.command == A_CLSE && msg.arg1 == st->local_id) {
            return -2; /* Service refused */
        }
    }
    return -1;
}

int adb_stream_write(adb_conn_t *conn, adb_stream_t *st, const void *buf,
                     size_t len, unsigned int timeout_ms) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        uint32_t chunk = (uint32_t)((len - sent > conn->max_payload)
                                        ? conn->max_payload
                                        : (len - sent));
        if (adb_send_msg(conn, A_WRTE, st->local_id, st->remote_id,
                         p + sent, chunk, timeout_ms) != 0) {
            return -1;
        }
        /* Wait for A_OKAY flow-control ack; buffer any interleaved A_WRTE */
        for (;;) {
            adb_msg_t msg;
            uint8_t *data = NULL;
            int rc = adb_recv_msg(conn, &msg, &data, timeout_ms);
            if (rc != 0) {
                free(data);
                return -1;
            }
            if (msg.command == A_OKAY && msg.arg1 == st->local_id) {
                free(data);
                break;
            }
            if (msg.command == A_WRTE && msg.arg1 == st->local_id) {
                adb_send_msg(conn, A_OKAY, st->local_id, st->remote_id, NULL, 0, 5000);
                if (data && msg.data_length > 0) {
                    uint8_t *nbuf = (uint8_t *)realloc(st->rx_buf, st->rx_len + msg.data_length);
                    if (nbuf) {
                        memcpy(nbuf + st->rx_len, data, msg.data_length);
                        st->rx_buf = nbuf;
                        st->rx_len += msg.data_length;
                    }
                }
                free(data);
                continue;
            }
            if (msg.command == A_CLSE && msg.arg1 == st->local_id) {
                free(data);
                st->open = false;
                return -1;
            }
            free(data);
        }
        sent += chunk;
    }
    return 0;
}

int adb_stream_read(adb_conn_t *conn, adb_stream_t *st, uint8_t **out_data,
                    unsigned int timeout_ms) {
    *out_data = NULL;
    if (st->rx_buf && st->rx_len > 0) {
        *out_data = st->rx_buf;
        int n = (int)st->rx_len;
        st->rx_buf = NULL;
        st->rx_len = 0;
        return n;
    }
    for (;;) {
        adb_msg_t msg;
        uint8_t *data = NULL;
        int rc = adb_recv_msg(conn, &msg, &data, timeout_ms);
        if (rc != 0) {
            free(data);
            return rc;
        }
        if (msg.arg1 != st->local_id) {
            free(data);
            continue;
        }
        if (msg.command == A_WRTE) {
            adb_send_msg(conn, A_OKAY, st->local_id, st->remote_id, NULL, 0, 5000);
            *out_data = data;
            return (int)msg.data_length;
        }
        if (msg.command == A_CLSE) {
            free(data);
            st->open = false;
            adb_send_msg(conn, A_CLSE, st->local_id, st->remote_id, NULL, 0, 2000);
            return 0;
        }
        free(data);
    }
}

void adb_stream_close(adb_conn_t *conn, adb_stream_t *st) {
    if (!conn || !st) return;
    free(st->rx_buf);
    st->rx_buf = NULL;
    st->rx_len = 0;
    if (!st->open) return;
    adb_send_msg(conn, A_CLSE, st->local_id, st->remote_id, NULL, 0, 2000);
    st->open = false;
}
