#ifndef ADB_EXTRA_H
#define ADB_EXTRA_H

#include <signal.h>
#include <stdbool.h>
#include "adb/adb_proto.h"

int adb_cmd_screenshot(adb_conn_t *conn, int argc, char **argv, bool json_out,
                       volatile sig_atomic_t *stop_flag);
int adb_cmd_open(adb_conn_t *conn, int argc, char **argv,
                 volatile sig_atomic_t *stop_flag);
int adb_cmd_app(adb_conn_t *conn, int argc, char **argv, bool json_out,
                volatile sig_atomic_t *stop_flag);
int adb_cmd_ui(adb_conn_t *conn, int argc, char **argv, bool json_out,
               volatile sig_atomic_t *stop_flag);
int adb_cmd_install_multiple(adb_conn_t *conn, int argc, char **argv,
                             volatile sig_atomic_t *stop_flag);

#endif /* ADB_EXTRA_H */
