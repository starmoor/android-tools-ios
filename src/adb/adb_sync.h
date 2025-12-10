#ifndef ADB_SYNC_H
#define ADB_SYNC_H

#include <stdbool.h>
#include <signal.h>
#include <stdint.h>
#include "adb/adb_proto.h"

int adb_sync_push(adb_conn_t *conn, const char *local_path, const char *remote_path);
int adb_sync_pull(adb_conn_t *conn, const char *remote_path, const char *local_path);
int adb_sync_ls(adb_conn_t *conn, const char *remote_path, bool json_out);
int adb_sideload(adb_conn_t *conn, const char *local_path, volatile sig_atomic_t *stop_flag);

#endif /* ADB_SYNC_H */
