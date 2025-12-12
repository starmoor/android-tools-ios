#include "adb/adb_extra.h"
#include "adb/adb_json.h"
#include "adb/adb_shell.h"
#include "common/at_usb.h"

#include <ctype.h>
#include <errno.h>
#include <libgen.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* --- screenshot [out.png|-] --- */

int adb_cmd_screenshot(adb_conn_t *conn, int argc, char **argv, bool json_out,
                       volatile sig_atomic_t *stop_flag) {
    char default_name[64];
    const char *out_arg = (argc >= 1) ? argv[0] : NULL;
    bool to_stdout = (out_arg && strcmp(out_arg, "-") == 0);

    if (!out_arg) {
        time_t now = time(NULL);
        struct tm tm_now;
        localtime_r(&now, &tm_now);
        snprintf(default_name, sizeof(default_name),
                 "screenshot_%04d%02d%02d_%02d%02d%02d.png",
                 tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
                 tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
        out_arg = default_name;
    }

    char resolved[PATH_MAX];
    FILE *fp = stdout;
    if (!to_stdout) {
        at_resolve_local_path(out_arg, true, resolved, sizeof(resolved));
        fp = fopen(resolved, "wb");
        if (!fp) {
            fprintf(stderr, "adb: cannot create '%s': %s\n", out_arg, strerror(errno));
            return 1;
        }
    }

    adb_stream_t st;
    if (adb_stream_open(conn, "exec:screencap -p", &st, 10000) != 0) {
        fprintf(stderr, "adb: failed to open exec:screencap -p\n");
        if (!to_stdout) fclose(fp);
        return 1;
    }

    uint64_t total_bytes = 0;
    int rc = 0;
    while (!(*stop_flag)) {
        uint8_t *data = NULL;
        int n = adb_stream_read(conn, &st, &data, 10000);
        if (n == IUH_LIBUSB_ERROR_TIMEOUT) {
            free(data);
            continue;
        }
        if (n < 0) {
            free(data);
            rc = 1;
            break;
        }
        if (n == 0) {
            free(data);
            break;
        }
        if (fwrite(data, 1, (size_t)n, fp) != (size_t)n) {
            fprintf(stderr, "adb: write failed: %s\n", strerror(errno));
            free(data);
            rc = 1;
            break;
        }
        total_bytes += (uint64_t)n;
        free(data);
    }

    adb_stream_close(conn, &st);
    if (!to_stdout) {
        fclose(fp);
    } else {
        fflush(stdout);
    }

    if (rc != 0 || total_bytes == 0) {
        if (total_bytes == 0 && rc == 0) {
            fprintf(stderr, "adb: screenshot returned 0 bytes\n");
            rc = 1;
        }
        if (!to_stdout) unlink(resolved);
        return rc;
    }

    if (!to_stdout) {
        if (json_out) {
            fputs("{\"path\":", stdout);
            adb_json_print_str(stdout, out_arg);
            fprintf(stdout, ",\"bytes\":%llu}\n", (unsigned long long)total_bytes);
        } else {
            printf("Saved screenshot to %s (%llu bytes)\n",
                   out_arg, (unsigned long long)total_bytes);
        }
    }
    return 0;
}

/* --- open <url> --- */

int adb_cmd_open(adb_conn_t *conn, int argc, char **argv,
                 volatile sig_atomic_t *stop_flag) {
    if (argc < 1) {
        fprintf(stderr, "Usage: adb open <url>\n");
        return 2;
    }
    char cmd[4096];
    size_t pos = (size_t)snprintf(cmd, sizeof(cmd), "am start -a android.intent.action.VIEW -d");
    pos = adb_shell_quote_append(cmd, sizeof(cmd), pos, argv[0]);
    if (pos >= sizeof(cmd)) {
        fprintf(stderr, "adb: URL too long\n");
        return 2;
    }
    return adb_shell_exec(conn, cmd, stop_flag);
}

/* --- app list|launch|stop --- */

static int app_list(adb_conn_t *conn, int argc, char **argv, bool json_out) {
    char cmd[1024];
    size_t pos = (size_t)snprintf(cmd, sizeof(cmd), "pm list packages");
    bool with_path = false;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-f") == 0) with_path = true;
        if (argv[i][0] == '-') {
            int n = snprintf(cmd + pos, sizeof(cmd) - pos, " %s", argv[i]);
            if (n < 0 || (size_t)n >= sizeof(cmd) - pos) break;
            pos += (size_t)n;
        } else {
            pos = adb_shell_quote_append(cmd, sizeof(cmd), pos, argv[i]);
            if (pos >= sizeof(cmd)) break;
        }
    }

    char *out = NULL;
    char *err = NULL;
    int exit_code = 0;
    if (adb_shell_exec_capture(conn, cmd, &out, NULL, &err, NULL, &exit_code) != 0) {
        fprintf(stderr, "adb: app list failed\n");
        return 1;
    }
    if (err && err[0]) fputs(err, stderr);
    free(err);

    if (json_out) fputc('[', stdout);
    bool first = true;

    char *saveptr = NULL;
    for (char *line = strtok_r(out, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == ' ')) {
            line[--len] = '\0';
        }
        if (strncmp(line, "package:", 8) != 0) continue;
        char *body = line + 8;
        const char *pkg = body;
        const char *path = NULL;

        if (with_path) {
            char *eq = strrchr(body, '=');
            if (eq) {
                *eq = '\0';
                path = body;
                pkg = eq + 1;
            }
        }
        if (!pkg[0]) continue;

        if (json_out) {
            if (!first) fputc(',', stdout);
            first = false;
            fputs("{\"package\":", stdout);
            adb_json_print_str(stdout, pkg);
            if (path) {
                fputs(",\"path\":", stdout);
                adb_json_print_str(stdout, path);
            }
            fputc('}', stdout);
        } else {
            if (path) printf("%s\t%s\n", pkg, path);
            else      printf("%s\n", pkg);
        }
    }

    if (json_out) fputs("]\n", stdout);
    free(out);
    return exit_code;
}

int adb_cmd_app(adb_conn_t *conn, int argc, char **argv, bool json_out,
                volatile sig_atomic_t *stop_flag) {
    if (argc < 1) {
        fprintf(stderr,
                "Usage:\n"
                "  adb app list [-3|-s|-f|-e|-d] [filter]\n"
                "  adb app launch <package>\n"
                "  adb app stop <package>\n");
        return 2;
    }

    const char *sub = argv[0];
    if (strcmp(sub, "list") == 0) {
        return app_list(conn, argc - 1, argv + 1, json_out);
    }
    if (strcmp(sub, "launch") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: adb app launch <package>\n");
            return 2;
        }
        char qpkg[512];
        size_t qpos = adb_shell_quote_append(qpkg, sizeof(qpkg), 0, argv[1]);
        if (qpos >= sizeof(qpkg)) return 2;
        char cmd[1536];
        snprintf(cmd, sizeof(cmd),
                 "_act=$(cmd package resolve-activity --brief%s 2>/dev/null | tail -n 1); "
                 "case \"$_act\" in */*) am start -n \"$_act\" ;; "
                 "*) monkey -p%s -c android.intent.category.LAUNCHER 1 ;; esac",
                 qpkg, qpkg);
        return adb_shell_exec(conn, cmd, stop_flag);
    }
    if (strcmp(sub, "stop") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: adb app stop <package>\n");
            return 2;
        }
        char cmd[512];
        size_t pos = (size_t)snprintf(cmd, sizeof(cmd), "am force-stop");
        pos = adb_shell_quote_append(cmd, sizeof(cmd), pos, argv[1]);
        if (pos >= sizeof(cmd)) return 2;
        return adb_shell_exec(conn, cmd, stop_flag);
    }

    fprintf(stderr, "adb app: unknown subcommand '%s'\n", sub);
    return 2;
}

/* --- ui tap|swipe|text|key|dump --- */

static const char *resolve_key_alias(const char *key) {
    static const struct { const char *alias; const char *keycode; } map[] = {
        { "home",      "KEYCODE_HOME" },
        { "back",      "KEYCODE_BACK" },
        { "power",     "KEYCODE_POWER" },
        { "enter",     "KEYCODE_ENTER" },
        { "del",       "KEYCODE_DEL" },
        { "backspace", "KEYCODE_DEL" },
        { "tab",       "KEYCODE_TAB" },
        { "space",     "KEYCODE_SPACE" },
        { "volup",     "KEYCODE_VOLUME_UP" },
        { "voldown",   "KEYCODE_VOLUME_DOWN" },
        { "mute",      "KEYCODE_VOLUME_MUTE" },
        { "menu",      "KEYCODE_MENU" },
        { "recent",    "KEYCODE_APP_SWITCH" },
        { "recents",   "KEYCODE_APP_SWITCH" },
        { "up",        "KEYCODE_DPAD_UP" },
        { "down",      "KEYCODE_DPAD_DOWN" },
        { "left",      "KEYCODE_DPAD_LEFT" },
        { "right",     "KEYCODE_DPAD_RIGHT" },
        { "wake",      "KEYCODE_WAKEUP" },
        { "sleep",     "KEYCODE_SLEEP" },
        { "esc",       "KEYCODE_ESCAPE" },
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (strcasecmp(key, map[i].alias) == 0) return map[i].keycode;
    }
    return key;
}

int adb_cmd_ui(adb_conn_t *conn, int argc, char **argv, bool json_out,
               volatile sig_atomic_t *stop_flag) {
    if (argc < 1) {
        fprintf(stderr,
                "Usage:\n"
                "  adb ui tap <x> <y>\n"
                "  adb ui swipe <x1> <y1> <x2> <y2> [duration_ms]\n"
                "  adb ui text <string...>\n"
                "  adb ui key <keycode|home|back|power|enter|volup|voldown|...>\n"
                "  adb ui dump [out.xml]\n");
        return 2;
    }

    const char *sub = argv[0];
    if (strcmp(sub, "tap") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: adb ui tap <x> <y>\n");
            return 2;
        }
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "input tap %s %s", argv[1], argv[2]);
        return adb_shell_exec(conn, cmd, stop_flag);
    }
    if (strcmp(sub, "swipe") == 0) {
        if (argc < 5) {
            fprintf(stderr, "Usage: adb ui swipe <x1> <y1> <x2> <y2> [duration_ms]\n");
            return 2;
        }
        char cmd[192];
        if (argc >= 6) {
            snprintf(cmd, sizeof(cmd), "input swipe %s %s %s %s %s",
                     argv[1], argv[2], argv[3], argv[4], argv[5]);
        } else {
            snprintf(cmd, sizeof(cmd), "input swipe %s %s %s %s",
                     argv[1], argv[2], argv[3], argv[4]);
        }
        return adb_shell_exec(conn, cmd, stop_flag);
    }
    if (strcmp(sub, "text") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: adb ui text <string...>\n");
            return 2;
        }
        /* Android `input text` treats %s as space. */
        char encoded[2048];
        size_t epos = 0;
        for (int i = 1; i < argc && epos + 4 < sizeof(encoded); i++) {
            if (i > 1) {
                encoded[epos++] = '%';
                encoded[epos++] = 's';
            }
            for (const char *p = argv[i]; *p && epos + 4 < sizeof(encoded); p++) {
                if (*p == ' ') {
                    encoded[epos++] = '%';
                    encoded[epos++] = 's';
                } else {
                    encoded[epos++] = *p;
                }
            }
        }
        encoded[epos] = '\0';

        char cmd[4096];
        size_t pos = (size_t)snprintf(cmd, sizeof(cmd), "input text");
        pos = adb_shell_quote_append(cmd, sizeof(cmd), pos, encoded);
        if (pos >= sizeof(cmd)) return 2;
        return adb_shell_exec(conn, cmd, stop_flag);
    }
    if (strcmp(sub, "key") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: adb ui key <keycode|alias>\n");
            return 2;
        }
        const char *kc = resolve_key_alias(argv[1]);
        char cmd[128];
        size_t pos = (size_t)snprintf(cmd, sizeof(cmd), "input keyevent");
        pos = adb_shell_quote_append(cmd, sizeof(cmd), pos, kc);
        if (pos >= sizeof(cmd)) return 2;
        return adb_shell_exec(conn, cmd, stop_flag);
    }
    if (strcmp(sub, "dump") == 0) {
        const char *dump_cmd =
            "uiautomator dump /data/local/tmp/_adb_ui_dump.xml >/dev/null "
            "&& cat /data/local/tmp/_adb_ui_dump.xml; "
            "_rc=$?; rm -f /data/local/tmp/_adb_ui_dump.xml; exit $_rc";
        char *xml = NULL;
        size_t xml_len = 0;
        char *err = NULL;
        int exit_code = 0;
        if (adb_shell_exec_capture(conn, dump_cmd, &xml, &xml_len, &err, NULL, &exit_code) != 0) {
            fprintf(stderr, "adb: ui dump failed\n");
            return 1;
        }
        if (err && err[0]) fputs(err, stderr);
        free(err);

        if (exit_code != 0 || xml_len == 0) {
            free(xml);
            return exit_code ? exit_code : 1;
        }

        if (argc >= 2) {
            char resolved[PATH_MAX];
            at_resolve_local_path(argv[1], true, resolved, sizeof(resolved));
            FILE *fp = fopen(resolved, "wb");
            if (!fp) {
                fprintf(stderr, "adb: cannot create '%s': %s\n", argv[1], strerror(errno));
                free(xml);
                return 1;
            }
            fwrite(xml, 1, xml_len, fp);
            fclose(fp);
            if (json_out) {
                fputs("{\"path\":", stdout);
                adb_json_print_str(stdout, argv[1]);
                fprintf(stdout, ",\"bytes\":%zu}\n", xml_len);
            } else {
                printf("Saved UI hierarchy to %s (%zu bytes)\n", argv[1], xml_len);
            }
        } else if (json_out) {
            fputs("{\"xml\":", stdout);
            adb_json_print_str(stdout, xml);
            fputs("}\n", stdout);
        } else {
            fwrite(xml, 1, xml_len, stdout);
            if (xml[xml_len - 1] != '\n') fputc('\n', stdout);
        }
        free(xml);
        return 0;
    }

    fprintf(stderr, "adb ui: unknown subcommand '%s'\n", sub);
    return 2;
}

/* --- install-multiple (Split APK streaming session install) --- */

static bool pm_flag_takes_arg(const char *flag) {
    return strcmp(flag, "-p") == 0 ||
           strcmp(flag, "--pkg") == 0 ||
           strcmp(flag, "--abi") == 0 ||
           strcmp(flag, "--user") == 0 ||
           strcmp(flag, "-i") == 0 ||
           strcmp(flag, "--install-location") == 0;
}

static void sanitize_split_name(const char *path, int idx, char *out, size_t cap) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
    const char *base = basename(tmp);
    size_t pos = (size_t)snprintf(out, cap, "%d_", idx);
    for (const char *p = base; *p && pos + 1 < cap; p++) {
        unsigned char c = (unsigned char)*p;
        if (isalnum(c) || c == '.' || c == '_' || c == '-') {
            out[pos++] = (char)c;
        } else {
            out[pos++] = '_';
        }
    }
    out[pos] = '\0';
}

static void abandon_install_session(adb_conn_t *conn, const char *session_id) {
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "pm install-abandon %s", session_id);
    adb_shell_exec_capture(conn, cmd, NULL, NULL, NULL, NULL, NULL);
}

int adb_cmd_install_multiple(adb_conn_t *conn, int argc, char **argv,
                             volatile sig_atomic_t *stop_flag) {
    char pm_flags[512] = "";
    size_t fpos = 0;

    const char *apks[128];
    char resolved_apks[128][PATH_MAX];
    uint64_t apk_sizes[128];
    int apk_count = 0;

    for (int i = 0; i < argc; i++) {
        if (argv[i][0] == '-') {
            int n = snprintf(pm_flags + fpos, sizeof(pm_flags) - fpos, " %s", argv[i]);
            if (n > 0 && (size_t)n < sizeof(pm_flags) - fpos) fpos += (size_t)n;
            if (pm_flag_takes_arg(argv[i]) && i + 1 < argc) {
                fpos = adb_shell_quote_append(pm_flags, sizeof(pm_flags), fpos, argv[++i]);
                if (fpos >= sizeof(pm_flags)) fpos = sizeof(pm_flags) - 1;
            }
        } else {
            if (apk_count >= 128) {
                fprintf(stderr, "adb: too many APK files (max 128)\n");
                return 2;
            }
            apks[apk_count++] = argv[i];
        }
    }

    if (apk_count == 0) {
        fprintf(stderr, "Usage: adb install-multiple [-r] [-t] [-g] [-d] [-p <pkg>] <apk1> [apk2...]\n");
        return 2;
    }

    uint64_t total_size = 0;
    for (int i = 0; i < apk_count; i++) {
        at_resolve_local_path(apks[i], false, resolved_apks[i], sizeof(resolved_apks[i]));
        struct stat st;
        if (stat(resolved_apks[i], &st) != 0) {
            fprintf(stderr, "adb: cannot stat '%s': %s\n", apks[i], strerror(errno));
            return 1;
        }
        if (!S_ISREG(st.st_mode)) {
            fprintf(stderr, "adb: '%s' is not a regular file\n", apks[i]);
            return 1;
        }
        apk_sizes[i] = (uint64_t)st.st_size;
        total_size += apk_sizes[i];
    }

    char create_cmd[768];
    snprintf(create_cmd, sizeof(create_cmd), "pm install-create%s -S %llu",
             pm_flags, (unsigned long long)total_size);

    char *out = NULL;
    char *err = NULL;
    int exit_code = 0;
    if (adb_shell_exec_capture(conn, create_cmd, &out, NULL, &err, NULL, &exit_code) != 0) {
        fprintf(stderr, "adb: pm install-create failed\n");
        return 1;
    }

    char session_id[32] = "";
    if (out) {
        const char *lb = strchr(out, '[');
        const char *rb = lb ? strchr(lb + 1, ']') : NULL;
        if (lb && rb && rb > lb + 1 && (size_t)(rb - lb - 1) < sizeof(session_id)) {
            memcpy(session_id, lb + 1, (size_t)(rb - lb - 1));
            session_id[rb - lb - 1] = '\0';
        }
    }
    if (!session_id[0] || exit_code != 0) {
        if (out && out[0]) fputs(out, stderr);
        if (err && err[0]) fputs(err, stderr);
        fprintf(stderr, "adb: failed to create install session\n");
        free(out);
        free(err);
        return 1;
    }
    free(out);
    free(err);

    uint8_t *buf = (uint8_t *)malloc(65536);
    if (!buf) {
        abandon_install_session(conn, session_id);
        return 1;
    }

    for (int i = 0; i < apk_count; i++) {
        if (*stop_flag) {
            free(buf);
            abandon_install_session(conn, session_id);
            return 1;
        }
        FILE *fp = fopen(resolved_apks[i], "rb");
        if (!fp) {
            fprintf(stderr, "adb: cannot open '%s': %s\n", apks[i], strerror(errno));
            free(buf);
            abandon_install_session(conn, session_id);
            return 1;
        }

        char split_name[128];
        sanitize_split_name(apks[i], i, split_name, sizeof(split_name));

        char dest[384];
        snprintf(dest, sizeof(dest), "exec:pm install-write -S %llu %s %s -",
                 (unsigned long long)apk_sizes[i], session_id, split_name);

        adb_stream_t st;
        if (adb_stream_open(conn, dest, &st, 15000) != 0) {
            fprintf(stderr, "adb: failed to open '%s'\n", dest);
            fclose(fp);
            free(buf);
            abandon_install_session(conn, session_id);
            return 1;
        }

        int wrc = 0;
        for (;;) {
            if (*stop_flag) { wrc = 1; break; }
            size_t n = fread(buf, 1, 65536, fp);
            if (n == 0) break;
            if (adb_stream_write(conn, &st, buf, n, 30000) != 0) {
                fprintf(stderr, "adb: streaming '%s' failed\n", apks[i]);
                wrc = 1;
                break;
            }
        }
        fclose(fp);

        char resp[512] = "";
        size_t rpos = 0;
        if (wrc == 0) {
            for (;;) {
                uint8_t *rdata = NULL;
                int rn = adb_stream_read(conn, &st, &rdata, 30000);
                if (rn <= 0) {
                    free(rdata);
                    break;
                }
                size_t copy_n = (rpos + (size_t)rn < sizeof(resp) - 1)
                                    ? (size_t)rn
                                    : (sizeof(resp) - 1 - rpos);
                if (copy_n > 0) {
                    memcpy(resp + rpos, rdata, copy_n);
                    rpos += copy_n;
                    resp[rpos] = '\0';
                }
                free(rdata);
            }
        }
        adb_stream_close(conn, &st);

        if (wrc != 0 || strstr(resp, "Success") == NULL) {
            if (resp[0]) fputs(resp, stderr);
            fprintf(stderr, "adb: install-write failed for '%s'\n", apks[i]);
            free(buf);
            abandon_install_session(conn, session_id);
            return 1;
        }
    }
    free(buf);

    char commit_cmd[128];
    snprintf(commit_cmd, sizeof(commit_cmd), "pm install-commit %s", session_id);
    int rc = adb_shell_exec(conn, commit_cmd, stop_flag);
    if (rc != 0) {
        abandon_install_session(conn, session_id);
    }
    return rc;
}
