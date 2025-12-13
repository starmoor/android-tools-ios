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

/* --- app list|info|launch|stop|clear|grant|revoke --- */

static int strlist_add_unique(char ***list, size_t *count, size_t *cap, const char *val) {
    if (!val || !val[0]) return 0;
    for (size_t i = 0; i < *count; i++) {
        if (strcmp((*list)[i], val) == 0) return 0;
    }
    if (*count >= *cap) {
        size_t ncap = (*cap == 0) ? 16 : (*cap * 2);
        char **nlist = (char **)realloc(*list, ncap * sizeof(char *));
        if (!nlist) return -1;
        *list = nlist;
        *cap = ncap;
    }
    char *dup = strdup(val);
    if (!dup) return -1;
    (*list)[(*count)++] = dup;
    return 0;
}

static void strlist_free(char **list, size_t count) {
    for (size_t i = 0; i < count; i++) free(list[i]);
    free(list);
}

static void trim_right(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\r' || s[n - 1] == '\n' ||
                     s[n - 1] == ' '  || s[n - 1] == '\t')) {
        s[--n] = '\0';
    }
}

static const char *skip_ws(const char *s) {
    while (*s == ' ' || *s == '\t') s++;
    return s;
}

static void extract_kv_token(const char *line, const char *key, char *out, size_t cap) {
    size_t klen = strlen(key);
    const char *p = strstr(line, key);
    if (!p) return;
    p += klen;
    size_t i = 0;
    while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && i + 1 < cap) {
        out[i++] = *p++;
    }
    out[i] = '\0';
}

static void normalize_permission(const char *perm, char *out, size_t cap) {
    if (strchr(perm, '.') != NULL) {
        snprintf(out, cap, "%s", perm);
    } else {
        snprintf(out, cap, "android.permission.%s", perm);
    }
}

static int app_info(adb_conn_t *conn, const char *pkg, bool json_out) {
    char qpkg[512];
    size_t qpos = adb_shell_quote_append(qpkg, sizeof(qpkg), 0, pkg);
    if (qpos >= sizeof(qpkg)) return 2;

    char cmd[1280];
    snprintf(cmd, sizeof(cmd),
             "pm path%s 2>/dev/null; echo '__ADB_APP_INFO_SEP__'; dumpsys package%s",
             qpkg, qpkg);

    char *out = NULL;
    char *err = NULL;
    int exit_code = 0;
    if (adb_shell_exec_capture(conn, cmd, &out, NULL, &err, NULL, &exit_code) != 0) {
        fprintf(stderr, "adb: app info failed\n");
        return 1;
    }
    free(err);

    char **apks = NULL;
    size_t apk_count = 0, apk_cap = 0;
    char **granted = NULL;
    size_t granted_count = 0, granted_cap = 0;
    char **denied = NULL;
    size_t denied_count = 0, denied_cap = 0;

    char version_name[128] = "";
    char version_code[64] = "";
    char min_sdk[32] = "";
    char target_sdk[32] = "";
    char uid_str[32] = "";
    char data_dir[512] = "";
    char installer[256] = "";
    char first_install[64] = "";
    char last_update[64] = "";

    bool in_dumpsys = false;
    bool in_pkg_section = false;
    bool pkg_found = false;
    enum { PERM_NONE = 0, PERM_GRANTED_LEGACY, PERM_INSTALL, PERM_RUNTIME } perm_sec = PERM_NONE;

    char pkg_header[300];
    snprintf(pkg_header, sizeof(pkg_header), "Package [%s]", pkg);

    char *saveptr = NULL;
    for (char *line = strtok_r(out, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
        trim_right(line);
        if (!in_dumpsys) {
            if (strcmp(line, "__ADB_APP_INFO_SEP__") == 0) {
                in_dumpsys = true;
                continue;
            }
            if (strncmp(line, "package:", 8) == 0 && line[8]) {
                strlist_add_unique(&apks, &apk_count, &apk_cap, line + 8);
                pkg_found = true;
            }
            continue;
        }

        const char *trimmed = skip_ws(line);
        if (!in_pkg_section) {
            if (strncmp(trimmed, pkg_header, strlen(pkg_header)) == 0) {
                in_pkg_section = true;
                pkg_found = true;
            }
            continue;
        }

        /* Stop if we leave the primary Package [pkg] block. */
        if (strncmp(trimmed, "Hidden system packages:", 23) == 0 ||
            strncmp(trimmed, "Dexopt state:", 13) == 0 ||
            strncmp(trimmed, "Compiler stats:", 15) == 0 ||
            (strncmp(trimmed, "Package [", 9) == 0 &&
             strncmp(trimmed, pkg_header, strlen(pkg_header)) != 0)) {
            break;
        }

        /* Detect section indentation to exit permission subsections cleanly. */
        size_t indent = (size_t)(trimmed - line);
        if (perm_sec != PERM_NONE) {
            if (indent <= 4 || strstr(trimmed, "permissions:") != NULL ||
                strncmp(trimmed, "User ", 5) == 0 ||
                strncmp(trimmed, "overlay paths:", 14) == 0 ||
                strncmp(trimmed, "legacy overlay", 14) == 0 ||
                strncmp(trimmed, "queries", 7) == 0) {
                perm_sec = PERM_NONE;
            } else {
                const char *colon = strchr(trimmed, ':');
                if (colon) {
                    size_t plen = (size_t)(colon - trimmed);
                    if (plen > 0 && plen < 256) {
                        char pname[256];
                        memcpy(pname, trimmed, plen);
                        pname[plen] = '\0';
                        if (strstr(colon + 1, "granted=true") != NULL) {
                            strlist_add_unique(&granted, &granted_count, &granted_cap, pname);
                        } else if (strstr(colon + 1, "granted=false") != NULL) {
                            strlist_add_unique(&denied, &denied_count, &denied_cap, pname);
                        }
                    }
                } else if (perm_sec == PERM_GRANTED_LEGACY && strchr(trimmed, '.') != NULL) {
                    strlist_add_unique(&granted, &granted_count, &granted_cap, trimmed);
                }
                continue;
            }
        }

        if (strcmp(trimmed, "grantedPermissions:") == 0) {
            perm_sec = PERM_GRANTED_LEGACY;
            continue;
        }
        if (strcmp(trimmed, "install permissions:") == 0) {
            perm_sec = PERM_INSTALL;
            continue;
        }
        if (strcmp(trimmed, "runtime permissions:") == 0) {
            perm_sec = PERM_RUNTIME;
            continue;
        }

        if (!uid_str[0]) {
            extract_kv_token(trimmed, "userId=", uid_str, sizeof(uid_str));
            if (!uid_str[0]) extract_kv_token(trimmed, "appId=", uid_str, sizeof(uid_str));
        }
        if (!version_code[0] && strncmp(trimmed, "versionCode=", 12) == 0) {
            extract_kv_token(trimmed, "versionCode=", version_code, sizeof(version_code));
            extract_kv_token(trimmed, "minSdk=", min_sdk, sizeof(min_sdk));
            extract_kv_token(trimmed, "targetSdk=", target_sdk, sizeof(target_sdk));
        }
        if (!version_name[0] && strncmp(trimmed, "versionName=", 12) == 0) {
            snprintf(version_name, sizeof(version_name), "%s", trimmed + 12);
        }
        if (!data_dir[0] && strncmp(trimmed, "dataDir=", 8) == 0) {
            snprintf(data_dir, sizeof(data_dir), "%s", trimmed + 8);
        }
        if (!installer[0] && strncmp(trimmed, "installerPackageName=", 21) == 0) {
            if (strcmp(trimmed + 21, "null") != 0) {
                snprintf(installer, sizeof(installer), "%s", trimmed + 21);
            }
        }
        if (!first_install[0] && strncmp(trimmed, "firstInstallTime=", 17) == 0) {
            snprintf(first_install, sizeof(first_install), "%s", trimmed + 17);
        }
        if (!last_update[0] && strncmp(trimmed, "lastUpdateTime=", 15) == 0) {
            snprintf(last_update, sizeof(last_update), "%s", trimmed + 15);
        }
    }
    free(out);

    if (!pkg_found) {
        fprintf(stderr, "adb: package '%s' not found\n", pkg);
        strlist_free(apks, apk_count);
        strlist_free(granted, granted_count);
        strlist_free(denied, denied_count);
        return 1;
    }

    if (json_out) {
        fputs("{\"package\":", stdout);
        adb_json_print_str(stdout, pkg);
        fputs(",\"versionName\":", stdout);
        adb_json_print_str(stdout, version_name);
        if (version_code[0]) fprintf(stdout, ",\"versionCode\":%lld", strtoll(version_code, NULL, 10));
        if (min_sdk[0])      fprintf(stdout, ",\"minSdk\":%d", atoi(min_sdk));
        if (target_sdk[0])   fprintf(stdout, ",\"targetSdk\":%d", atoi(target_sdk));
        if (uid_str[0])      fprintf(stdout, ",\"uid\":%d", atoi(uid_str));
        if (data_dir[0]) {
            fputs(",\"dataDir\":", stdout);
            adb_json_print_str(stdout, data_dir);
        }
        if (installer[0]) {
            fputs(",\"installer\":", stdout);
            adb_json_print_str(stdout, installer);
        }
        if (first_install[0]) {
            fputs(",\"firstInstallTime\":", stdout);
            adb_json_print_str(stdout, first_install);
        }
        if (last_update[0]) {
            fputs(",\"lastUpdateTime\":", stdout);
            adb_json_print_str(stdout, last_update);
        }
        fputs(",\"apks\":[", stdout);
        for (size_t i = 0; i < apk_count; i++) {
            if (i > 0) fputc(',', stdout);
            adb_json_print_str(stdout, apks[i]);
        }
        fputs("],\"grantedPermissions\":[", stdout);
        for (size_t i = 0; i < granted_count; i++) {
            if (i > 0) fputc(',', stdout);
            adb_json_print_str(stdout, granted[i]);
        }
        fputs("],\"deniedPermissions\":[", stdout);
        for (size_t i = 0; i < denied_count; i++) {
            if (i > 0) fputc(',', stdout);
            adb_json_print_str(stdout, denied[i]);
        }
        fputs("]}\n", stdout);
    } else {
        printf("package: %s\n", pkg);
        if (version_name[0])  printf("versionName: %s\n", version_name);
        if (version_code[0])  printf("versionCode: %s\n", version_code);
        if (min_sdk[0])       printf("minSdk: %s\n", min_sdk);
        if (target_sdk[0])    printf("targetSdk: %s\n", target_sdk);
        if (uid_str[0])       printf("uid: %s\n", uid_str);
        if (data_dir[0])      printf("dataDir: %s\n", data_dir);
        if (installer[0])     printf("installer: %s\n", installer);
        if (first_install[0]) printf("firstInstallTime: %s\n", first_install);
        if (last_update[0])   printf("lastUpdateTime: %s\n", last_update);
        if (apk_count > 0) {
            printf("apks: (%zu)\n", apk_count);
            for (size_t i = 0; i < apk_count; i++) printf("  %s\n", apks[i]);
        }
        if (granted_count > 0) {
            printf("grantedPermissions: (%zu)\n", granted_count);
            for (size_t i = 0; i < granted_count; i++) printf("  %s\n", granted[i]);
        }
        if (denied_count > 0) {
            printf("deniedPermissions: (%zu)\n", denied_count);
            for (size_t i = 0; i < denied_count; i++) printf("  %s\n", denied[i]);
        }
    }

    strlist_free(apks, apk_count);
    strlist_free(granted, granted_count);
    strlist_free(denied, denied_count);
    return 0;
}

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
                "  adb app info <package>\n"
                "  adb app launch <package>\n"
                "  adb app stop <package>\n"
                "  adb app clear <package>\n"
                "  adb app grant <package> <permission>\n"
                "  adb app revoke <package> <permission>\n");
        return 2;
    }

    const char *sub = argv[0];
    if (strcmp(sub, "list") == 0) {
        return app_list(conn, argc - 1, argv + 1, json_out);
    }
    if (strcmp(sub, "info") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: adb app info <package>\n");
            return 2;
        }
        return app_info(conn, argv[1], json_out);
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
    if (strcmp(sub, "clear") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: adb app clear <package>\n");
            return 2;
        }
        char cmd[512];
        size_t pos = (size_t)snprintf(cmd, sizeof(cmd), "pm clear");
        pos = adb_shell_quote_append(cmd, sizeof(cmd), pos, argv[1]);
        if (pos >= sizeof(cmd)) return 2;
        return adb_shell_exec(conn, cmd, stop_flag);
    }
    if (strcmp(sub, "grant") == 0 || strcmp(sub, "revoke") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: adb app %s <package> <permission>\n", sub);
            return 2;
        }
        char full_perm[256];
        normalize_permission(argv[2], full_perm, sizeof(full_perm));
        char cmd[768];
        size_t pos = (size_t)snprintf(cmd, sizeof(cmd), "pm %s", sub);
        pos = adb_shell_quote_append(cmd, sizeof(cmd), pos, argv[1]);
        pos = adb_shell_quote_append(cmd, sizeof(cmd), pos, full_perm);
        if (pos >= sizeof(cmd)) return 2;
        return adb_shell_exec(conn, cmd, stop_flag);
    }

    fprintf(stderr, "adb app: unknown subcommand '%s'\n", sub);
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
