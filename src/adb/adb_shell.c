#include "adb/adb_shell.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#define SHELL_V2_ID_STDIN       0u
#define SHELL_V2_ID_STDOUT      1u
#define SHELL_V2_ID_STDERR      2u
#define SHELL_V2_ID_EXIT        3u
#define SHELL_V2_ID_CLOSE_STDIN 4u
#define SHELL_V2_ID_WINDOW_SIZE 5u

static volatile sig_atomic_t g_winch = 0;

static void on_sigwinch(int sig) {
    (void)sig;
    g_winch = 1;
}

size_t adb_shell_quote_append(char *dst, size_t cap, size_t pos, const char *s) {
    if (pos + 3 >= cap) return cap;
    dst[pos++] = ' ';
    dst[pos++] = '\'';
    for (const char *p = s; *p; p++) {
        if (*p == '\'') {
            if (pos + 4 >= cap) return cap;
            memcpy(dst + pos, "'\\''", 4);
            pos += 4;
        } else {
            if (pos + 1 >= cap) return cap;
            dst[pos++] = *p;
        }
    }
    if (pos + 1 >= cap) return cap;
    dst[pos++] = '\'';
    dst[pos] = '\0';
    return pos;
}

/* --- Dynamic buffer for capture mode --- */

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
} dyn_buf_t;

static void dyn_buf_append(dyn_buf_t *b, const uint8_t *src, size_t n) {
    if (!b || n == 0) return;
    if (b->len + n + 1 > b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 4096;
        while (ncap < b->len + n + 1) ncap *= 2;
        char *np = (char *)realloc(b->data, ncap);
        if (!np) return;
        b->data = np;
        b->cap = ncap;
    }
    memcpy(b->data + b->len, src, n);
    b->len += n;
    b->data[b->len] = '\0';
}

/* --- shell_v2 framing parser --- */

typedef struct {
    uint8_t   hdr[5];
    size_t    hdr_pos;
    uint8_t   cur_id;
    uint32_t  cur_rem;
    int       exit_code;
    bool      has_exit;
    bool      capture;
    dyn_buf_t out_buf;
    dyn_buf_t err_buf;
} shell_v2_parser_t;

static void write_all_fd(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        off += (size_t)n;
    }
}

static void shell_v2_feed(shell_v2_parser_t *p, const uint8_t *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        if (p->cur_rem == 0) {
            size_t need = 5 - p->hdr_pos;
            size_t take = (len - off < need) ? (len - off) : need;
            memcpy(p->hdr + p->hdr_pos, data + off, take);
            p->hdr_pos += take;
            off += take;
            if (p->hdr_pos < 5) break;

            p->cur_id = p->hdr[0];
            uint32_t plen = 0;
            memcpy(&plen, p->hdr + 1, 4);
            p->cur_rem = plen;
            p->hdr_pos = 0;
            continue;
        }

        size_t take = (len - off < p->cur_rem) ? (len - off) : (size_t)p->cur_rem;
        if (p->cur_id == SHELL_V2_ID_STDOUT) {
            if (p->capture) dyn_buf_append(&p->out_buf, data + off, take);
            else            write_all_fd(STDOUT_FILENO, data + off, take);
        } else if (p->cur_id == SHELL_V2_ID_STDERR) {
            if (p->capture) dyn_buf_append(&p->err_buf, data + off, take);
            else            write_all_fd(STDERR_FILENO, data + off, take);
        } else if (p->cur_id == SHELL_V2_ID_EXIT && take > 0 && !p->has_exit) {
            p->exit_code = (int)data[off];
            p->has_exit = true;
        }
        off += take;
        p->cur_rem -= (uint32_t)take;
    }
}

/* --- Interactive shell (v2 + legacy fallback) --- */

typedef struct {
    adb_conn_t            *conn;
    adb_stream_t          *st;
    volatile sig_atomic_t *stop_flag;
    bool                   v2;
    shell_v2_parser_t      parser;
    pthread_mutex_t        mu;
    pthread_cond_t         cv;
    bool                   can_write;
    bool                   closed;
} shell_io_t;

static void *shell_reader_thread(void *arg) {
    shell_io_t *io = (shell_io_t *)arg;
    while (!(*io->stop_flag)) {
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
                if (io->v2) {
                    shell_v2_feed(&io->parser, data, msg.data_length);
                } else {
                    write_all_fd(STDOUT_FILENO, data, msg.data_length);
                }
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

static int shell_io_send_raw(shell_io_t *io, const void *buf, uint32_t len) {
    pthread_mutex_lock(&io->mu);
    while (!io->can_write && !io->closed && !(*io->stop_flag)) {
        pthread_cond_wait(&io->cv, &io->mu);
    }
    if (io->closed || *io->stop_flag) {
        pthread_mutex_unlock(&io->mu);
        return -1;
    }
    io->can_write = false;
    pthread_mutex_unlock(&io->mu);

    return adb_send_msg(io->conn, A_WRTE, io->st->local_id, io->st->remote_id, buf, len, 5000);
}

static int shell_io_send_v2(shell_io_t *io, uint8_t id, const void *data, uint32_t len) {
    uint8_t stack_pkt[4104];
    uint8_t *pkt = stack_pkt;
    uint8_t *heap_pkt = NULL;
    uint32_t total = 5u + len;

    if (total > sizeof(stack_pkt)) {
        heap_pkt = (uint8_t *)malloc(total);
        if (!heap_pkt) return -1;
        pkt = heap_pkt;
    }
    pkt[0] = id;
    memcpy(pkt + 1, &len, 4);
    if (len > 0 && data) {
        memcpy(pkt + 5, data, len);
    }
    int rc = shell_io_send_raw(io, pkt, total);
    free(heap_pkt);
    return rc;
}

static void send_window_size(shell_io_t *io) {
    struct winsize ws;
    if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) != 0) return;
    if (ws.ws_row == 0 && ws.ws_col == 0) return;
    char sz[64];
    int n = snprintf(sz, sizeof(sz), "%ux%u,%ux%u",
                     ws.ws_row, ws.ws_col, ws.ws_xpixel, ws.ws_ypixel);
    if (n > 0) {
        shell_io_send_v2(io, SHELL_V2_ID_WINDOW_SIZE, sz, (uint32_t)n);
    }
}

static void build_v2_pty_dest(char *dst, size_t cap) {
    const char *term = getenv("TERM");
    if (term && term[0]) {
        char safe_term[64];
        size_t j = 0;
        for (size_t i = 0; term[i] && j + 1 < sizeof(safe_term); i++) {
            char c = term[i];
            if (c == ',' || c == ':' || c == ' ') continue;
            safe_term[j++] = c;
        }
        safe_term[j] = '\0';
        if (j > 0) {
            snprintf(dst, cap, "shell,v2,TERM=%s,pty:", safe_term);
            return;
        }
    }
    snprintf(dst, cap, "shell,v2,pty:");
}

int adb_shell_interactive(adb_conn_t *conn, volatile sig_atomic_t *stop_flag) {
    adb_stream_t st;
    bool use_v2 = (conn->features & ADB_FEAT_SHELL_V2) != 0;

    if (use_v2) {
        char dest[128];
        build_v2_pty_dest(dest, sizeof(dest));
        int rc = adb_stream_open(conn, dest, &st, 10000);
        if (rc == -2) {
            use_v2 = false;
        } else if (rc != 0) {
            fprintf(stderr, "adb: failed to open shell_v2 interactive session\n");
            return 1;
        }
    }
    if (!use_v2) {
        if (adb_stream_open(conn, "shell:", &st, 10000) != 0) {
            fprintf(stderr, "adb: failed to open interactive shell\n");
            return 1;
        }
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

    void (*prev_winch)(int) = SIG_DFL;
    if (use_v2) {
        g_winch = 0;
        prev_winch = signal(SIGWINCH, on_sigwinch);
    }

    shell_io_t io;
    memset(&io, 0, sizeof(io));
    io.conn = conn;
    io.st = &st;
    io.stop_flag = stop_flag;
    io.v2 = use_v2;
    io.can_write = true;
    pthread_mutex_init(&io.mu, NULL);
    pthread_cond_init(&io.cv, NULL);

    pthread_t th;
    pthread_create(&th, NULL, shell_reader_thread, &io);

    if (use_v2 && isatty(STDIN_FILENO)) {
        send_window_size(&io);
    }

    bool stdin_closed = false;
    uint8_t buf[1024];
    while (!(*stop_flag)) {
        pthread_mutex_lock(&io.mu);
        bool done = io.closed;
        pthread_mutex_unlock(&io.mu);
        if (done) break;

        if (use_v2 && g_winch) {
            g_winch = 0;
            send_window_size(&io);
        }

        if (stdin_closed) {
            usleep(50 * 1000);
            continue;
        }

        struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN };
        int pr = poll(&pfd, 1, 100);
        if (pr <= 0) continue;
        if (!(pfd.revents & POLLIN)) {
            if (pfd.revents & (POLLHUP | POLLERR)) {
                if (use_v2) {
                    shell_io_send_v2(&io, SHELL_V2_ID_CLOSE_STDIN, NULL, 0);
                    stdin_closed = true;
                    continue;
                }
                break;
            }
            continue;
        }

        ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
        if (n <= 0) {
            if (use_v2) {
                shell_io_send_v2(&io, SHELL_V2_ID_CLOSE_STDIN, NULL, 0);
                stdin_closed = true;
                continue;
            }
            break;
        }

        int wrc = use_v2 ? shell_io_send_v2(&io, SHELL_V2_ID_STDIN, buf, (uint32_t)n)
                         : shell_io_send_raw(&io, buf, (uint32_t)n);
        if (wrc != 0) break;
    }

    adb_stream_close(conn, &st);
    *stop_flag = 1;
    pthread_join(th, NULL);
    pthread_cond_destroy(&io.cv);
    pthread_mutex_destroy(&io.mu);

    if (use_v2) {
        signal(SIGWINCH, prev_winch);
    }
    if (raw_tty) {
        tcsetattr(STDIN_FILENO, TCSANOW, &orig_tio);
    }

    return (use_v2 && io.parser.has_exit) ? io.parser.exit_code : 0;
}

/* --- Non-interactive command execution --- */

int adb_shell_exec(adb_conn_t *conn, const char *cmd, volatile sig_atomic_t *stop_flag) {
    adb_stream_t st;
    bool use_v2 = (conn->features & ADB_FEAT_SHELL_V2) != 0;

    char dest[4096];
    if (use_v2) {
        snprintf(dest, sizeof(dest), "shell,v2,raw:%s", cmd ? cmd : "");
        int rc = adb_stream_open(conn, dest, &st, 10000);
        if (rc == -2) {
            use_v2 = false;
        } else if (rc != 0) {
            fprintf(stderr, "adb: failed to open '%s'\n", dest);
            return 1;
        }
    }
    if (!use_v2) {
        snprintf(dest, sizeof(dest), "shell:%s", cmd ? cmd : "");
        if (adb_stream_open(conn, dest, &st, 10000) != 0) {
            fprintf(stderr, "adb: failed to open '%s'\n", dest);
            return 1;
        }
    }

    if (use_v2 && !isatty(STDIN_FILENO)) {
        /* If stdin is piped/redirected, forward it in parallel with reading stdout/stderr. */
        shell_io_t io;
        memset(&io, 0, sizeof(io));
        io.conn = conn;
        io.st = &st;
        io.stop_flag = stop_flag;
        io.v2 = true;
        io.can_write = true;
        pthread_mutex_init(&io.mu, NULL);
        pthread_cond_init(&io.cv, NULL);

        pthread_t th;
        pthread_create(&th, NULL, shell_reader_thread, &io);

        bool stdin_eof = false;
        uint8_t buf[4096];
        while (!(*stop_flag)) {
            pthread_mutex_lock(&io.mu);
            bool done = io.closed;
            pthread_mutex_unlock(&io.mu);
            if (done) break;

            if (stdin_eof) {
                usleep(20 * 1000);
                continue;
            }

            struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN };
            int pr = poll(&pfd, 1, 50);
            if (pr <= 0) continue;
            if (pfd.revents & POLLIN) {
                ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
                if (n > 0) {
                    if (shell_io_send_v2(&io, SHELL_V2_ID_STDIN, buf, (uint32_t)n) != 0) break;
                } else {
                    shell_io_send_v2(&io, SHELL_V2_ID_CLOSE_STDIN, NULL, 0);
                    stdin_eof = true;
                }
            } else if (pfd.revents & (POLLHUP | POLLERR)) {
                shell_io_send_v2(&io, SHELL_V2_ID_CLOSE_STDIN, NULL, 0);
                stdin_eof = true;
            }
        }

        adb_stream_close(conn, &st);
        pthread_join(th, NULL);
        pthread_cond_destroy(&io.cv);
        pthread_mutex_destroy(&io.mu);
        return io.parser.has_exit ? io.parser.exit_code : 0;
    }

    shell_v2_parser_t parser;
    memset(&parser, 0, sizeof(parser));

    while (!(*stop_flag)) {
        uint8_t *data = NULL;
        int n = adb_stream_read(conn, &st, &data, 500);
        if (n == IUH_LIBUSB_ERROR_TIMEOUT) continue;
        if (n < 0) {
            free(data);
            adb_stream_close(conn, &st);
            return 1;
        }
        if (n == 0) {
            free(data);
            break;
        }
        if (data && n > 0) {
            if (use_v2) {
                shell_v2_feed(&parser, data, (size_t)n);
            } else {
                write_all_fd(STDOUT_FILENO, data, (size_t)n);
            }
        }
        free(data);
    }

    adb_stream_close(conn, &st);
    return (use_v2 && parser.has_exit) ? parser.exit_code : 0;
}

int adb_shell_exec_capture(adb_conn_t *conn, const char *cmd,
                           char **out_stdout, size_t *out_stdout_len,
                           char **out_stderr, size_t *out_stderr_len,
                           int *out_exit_code) {
    if (out_stdout) *out_stdout = NULL;
    if (out_stdout_len) *out_stdout_len = 0;
    if (out_stderr) *out_stderr = NULL;
    if (out_stderr_len) *out_stderr_len = 0;
    if (out_exit_code) *out_exit_code = 0;

    adb_stream_t st;
    bool use_v2 = (conn->features & ADB_FEAT_SHELL_V2) != 0;

    char dest[4096];
    if (use_v2) {
        snprintf(dest, sizeof(dest), "shell,v2,raw:%s", cmd ? cmd : "");
        int rc = adb_stream_open(conn, dest, &st, 10000);
        if (rc == -2) {
            use_v2 = false;
        } else if (rc != 0) {
            return -1;
        }
    }
    if (!use_v2) {
        snprintf(dest, sizeof(dest), "shell:%s", cmd ? cmd : "");
        if (adb_stream_open(conn, dest, &st, 10000) != 0) {
            return -1;
        }
    }

    shell_v2_parser_t parser;
    memset(&parser, 0, sizeof(parser));
    parser.capture = true;

    for (;;) {
        uint8_t *data = NULL;
        int n = adb_stream_read(conn, &st, &data, 15000);
        if (n < 0) {
            free(data);
            adb_stream_close(conn, &st);
            free(parser.out_buf.data);
            free(parser.err_buf.data);
            return -1;
        }
        if (n == 0) {
            free(data);
            break;
        }
        if (data && n > 0) {
            if (use_v2) {
                shell_v2_feed(&parser, data, (size_t)n);
            } else {
                dyn_buf_append(&parser.out_buf, data, (size_t)n);
            }
        }
        free(data);
    }
    adb_stream_close(conn, &st);

    if (out_stdout) {
        *out_stdout = parser.out_buf.data ? parser.out_buf.data : strdup("");
        if (out_stdout_len) *out_stdout_len = parser.out_buf.len;
    } else {
        free(parser.out_buf.data);
    }
    if (out_stderr) {
        *out_stderr = parser.err_buf.data ? parser.err_buf.data : strdup("");
        if (out_stderr_len) *out_stderr_len = parser.err_buf.len;
    } else {
        free(parser.err_buf.data);
    }
    if (out_exit_code) {
        *out_exit_code = (use_v2 && parser.has_exit) ? parser.exit_code : 0;
    }
    return 0;
}
