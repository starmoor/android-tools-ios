#ifndef ADB_PROTO_H
#define ADB_PROTO_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "common/at_usb.h"

#define AT_VERSION "0.1.0"

#define A_SYNC 0x434e5953u
#define A_CNXN 0x4e584e43u
#define A_OPEN 0x4e45504fu
#define A_OKAY 0x59414b4fu
#define A_CLSE 0x45534c43u
#define A_WRTE 0x45545257u
#define A_AUTH 0x48545541u

#define A_VERSION       0x01000001u
#define ADB_MAX_PAYLOAD (256u * 1024u)
/* Initial receive window advertised to device when delayed_ack is negotiated (4 MB). */
#define ADB_DELAYED_ACK_BYTES (4u * 1024u * 1024u)

#define ADB_AUTH_TOKEN        1u
#define ADB_AUTH_SIGNATURE    2u
#define ADB_AUTH_RSAPUBLICKEY 3u

/* Negotiated peer feature flags (parsed from A_CNXN banner features=...) */
#define ADB_FEAT_SHELL_V2    (1u << 0)
#define ADB_FEAT_CMD         (1u << 1)
#define ADB_FEAT_STAT_V2     (1u << 2)
#define ADB_FEAT_LS_V2       (1u << 3)
#define ADB_FEAT_SENDRECV_V2 (1u << 4)
#define ADB_FEAT_DELAYED_ACK (1u << 5)

typedef struct {
    uint32_t command;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t data_length;
    uint32_t data_check;
    uint32_t magic;
} adb_msg_t;

typedef enum {
    ADB_TRANSPORT_USB = 0,
    ADB_TRANSPORT_TCP = 1,
} adb_transport_type_t;

typedef struct adb_rx_chunk {
    uint8_t             *data;
    size_t               len;
    struct adb_rx_chunk *next;
} adb_rx_chunk_t;

typedef struct adb_stream {
    uint32_t        local_id;
    uint32_t        remote_id;
    bool            open;
    int             open_state; /* 0=pending, 1=open, -2=refused */
    bool            eof;
    bool            delayed_ack;
    int64_t         available_send_bytes;
    bool            can_write;
    adb_rx_chunk_t *rx_head;
    adb_rx_chunk_t *rx_tail;
} adb_stream_t;

typedef struct {
    adb_transport_type_t type;
    at_usb_dev_t         usb;
    int                  sock_fd;
    uint32_t             max_payload;
    uint32_t             peer_version;
    uint32_t             features;
    uint32_t             next_local_id;
    char                 serial[128];
    char                 banner[512];
    pthread_mutex_t      write_mu;
    pthread_mutex_t      rx_mu;
    pthread_cond_t       rx_cv;
    adb_stream_t        *active_stream;
    pthread_t            reader_th;
    bool                 reader_running;
    volatile bool        stopping;
    int                  reader_err;
    bool                 connected;
} adb_conn_t;

int  adb_connect_usb(at_usb_ctx_t *u, const char *serial, bool auto_host,
                     bool quiet, adb_conn_t *conn, char *err_buf, size_t err_cap);
int  adb_connect_tcp(const char *host_port, bool quiet, adb_conn_t *conn,
                     char *err_buf, size_t err_cap);
void adb_disconnect(adb_conn_t *conn);

int  adb_send_msg(adb_conn_t *conn, uint32_t cmd, uint32_t arg0, uint32_t arg1,
                  const void *data, uint32_t len, unsigned int timeout_ms);
int  adb_recv_msg(adb_conn_t *conn, adb_msg_t *msg, uint8_t **out_data,
                  unsigned int timeout_ms);

int  adb_stream_open(adb_conn_t *conn, const char *dest, adb_stream_t *st,
                     unsigned int timeout_ms);
int  adb_stream_write(adb_conn_t *conn, adb_stream_t *st, const void *buf,
                      size_t len, unsigned int timeout_ms);
/* Read one A_WRTE packet for stream st. Caller must free(*out_data). Returns >0 bytes, 0 on CLSE, <0 on error. */
int  adb_stream_read(adb_conn_t *conn, adb_stream_t *st, uint8_t **out_data,
                     unsigned int timeout_ms);
void adb_stream_close(adb_conn_t *conn, adb_stream_t *st);

#endif /* ADB_PROTO_H */
