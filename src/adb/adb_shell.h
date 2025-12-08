#ifndef ADB_SHELL_H
#define ADB_SHELL_H

#include <signal.h>
#include <stddef.h>
#include "adb/adb_proto.h"

/* Run an interactive PTY shell (shell_v2 with SIGWINCH/exit-code, or legacy shell: fallback). */
int adb_shell_interactive(adb_conn_t *conn, volatile sig_atomic_t *stop_flag);

/* Run a non-interactive shell command (shell_v2 raw with stdout/stderr split & exit code,
 * or legacy shell: fallback). Returns remote exit code (0..255) or 1 on transport error. */
int adb_shell_exec(adb_conn_t *conn, const char *cmd, volatile sig_atomic_t *stop_flag);

/* Run a shell command and capture its stdout, stderr, and exit code.
 * Non-NULL output buffers are heap-allocated, NUL-terminated, and must be freed by caller.
 * Returns 0 on transport success (check *out_exit_code for remote status), -1 on transport error. */
int adb_shell_exec_capture(adb_conn_t *conn, const char *cmd,
                           char **out_stdout, size_t *out_stdout_len,
                           char **out_stderr, size_t *out_stderr_len,
                           int *out_exit_code);

/* Append a POSIX single-quoted string (preceded by a space) to dst[pos..cap-1].
 * Returns new pos, or >= cap if truncated. */
size_t adb_shell_quote_append(char *dst, size_t cap, size_t pos, const char *s);

#endif /* ADB_SHELL_H */
