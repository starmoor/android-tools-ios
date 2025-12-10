#include "adb/adb_sync.h"
#include "adb/adb_json.h"

#include <dirent.h>
#include <errno.h>
#include <libgen.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define SYNC_DATA_MAX     65536u
#define SIDELOAD_BLK_SIZE 65536u

typedef struct __attribute__((packed)) {
    char     id[4];
    uint32_t error;
    uint64_t dev;
    uint64_t ino;
    uint32_t mode;
    uint32_t nlink;
    uint32_t uid;
    uint32_t gid;
    uint64_t size;
    int64_t  atime;
    int64_t  mtime;
    int64_t  ctime;
} sync_stat_v2_t;

typedef struct __attribute__((packed)) {
    char     id[4];
    uint32_t error;
    uint64_t dev;
    uint64_t ino;
    uint32_t mode;
    uint32_t nlink;
    uint32_t uid;
    uint32_t gid;
    uint64_t size;
    int64_t  atime;
    int64_t  mtime;
    int64_t  ctime;
    uint32_t namelen;
} sync_dent_v2_t;

typedef struct __attribute__((packed)) {
    char     id[4];
    uint32_t mode;
    uint32_t flags;
} sync_send_v2_setup_t;

typedef struct __attribute__((packed)) {
    char     id[4];
    uint32_t flags;
} sync_recv_v2_setup_t;

typedef struct {
    adb_conn_t  *conn;
    adb_stream_t st;
    uint8_t     *buf;
    size_t       len;
    size_t       pos;
} sync_ctx_t;

static int sync_open(adb_conn_t *conn, sync_ctx_t *sc) {
    memset(sc, 0, sizeof(*sc));
    sc->conn = conn;
    int rc = adb_stream_open(conn, "sync:", &sc->st, 10000);
    if (rc != 0) {
        fprintf(stderr, "adb: failed to open sync: service (rc=%d)\n", rc);
        return -1;
    }
    return 0;
}

static void sync_close(sync_ctx_t *sc) {
    free(sc->buf);
    sc->buf = NULL;
    adb_stream_close(sc->conn, &sc->st);
}

static int sync_read_exact(sync_ctx_t *sc, void *dst, size_t need) {
    uint8_t *out = (uint8_t *)dst;
    size_t got = 0;
    while (got < need) {
        if (sc->pos < sc->len) {
            size_t avail = sc->len - sc->pos;
            size_t take = (need - got < avail) ? (need - got) : avail;
            memcpy(out + got, sc->buf + sc->pos, take);
            sc->pos += take;
            got += take;
            continue;
        }
        free(sc->buf);
        sc->buf = NULL;
        sc->len = sc->pos = 0;
        int n = adb_stream_read(sc->conn, &sc->st, &sc->buf, 15000);
        if (n <= 0) return -1;
        sc->len = (size_t)n;
    }
    return 0;
}

static int sync_send_req(sync_ctx_t *sc, const char id[4], const void *data, uint32_t len) {
    uint8_t hdr[8];
    memcpy(hdr, id, 4);
    memcpy(hdr + 4, &len, 4);
    if (len == 0) {
        return adb_stream_write(sc->conn, &sc->st, hdr, 8, 15000);
    }
    uint8_t *pkt = (uint8_t *)malloc(8 + len);
    if (!pkt) return -1;
    memcpy(pkt, hdr, 8);
    memcpy(pkt + 8, data, len);
    int rc = adb_stream_write(sc->conn, &sc->st, pkt, 8 + len, 15000);
    free(pkt);
    return rc;
}

static bool sync_stat_remote(sync_ctx_t *sc, const char *path,
                             uint32_t *mode, uint64_t *size, int64_t *mtime) {
    if (sc->conn->features & ADB_FEAT_STAT_V2) {
        if (sync_send_req(sc, "STA2", path, (uint32_t)strlen(path)) != 0) return false;
        sync_stat_v2_t st2;
        if (sync_read_exact(sc, &st2, sizeof(st2)) != 0) return false;
        if (memcmp(st2.id, "STA2", 4) != 0 || st2.error != 0) return false;
        *mode = st2.mode;
        *size = st2.size;
        *mtime = st2.mtime;
        return true;
    }

    if (sync_send_req(sc, "STAT", path, (uint32_t)strlen(path)) != 0) return false;
    uint8_t resp[16];
    if (sync_read_exact(sc, resp, sizeof(resp)) != 0) return false;
    if (memcmp(resp, "STAT", 4) != 0) return false;
    uint32_t m = 0, s = 0, t = 0;
    memcpy(&m, resp + 4, 4);
    memcpy(&s, resp + 8, 4);
    memcpy(&t, resp + 12, 4);
    *mode = m;
    *size = s;
    *mtime = (int64_t)t;
    return (m != 0 || s != 0 || t != 0);
}

static double now_sec(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec + (double)tv.tv_usec / 1e6;
}

static void strip_trailing_slashes(char *p) {
    size_t n = strlen(p);
    while (n > 1 && p[n - 1] == '/') {
        p[--n] = '\0';
    }
}

static void path_join(const char *dir, const char *name, char *out, size_t cap) {
    size_t dlen = strlen(dir);
    if (dlen > 0 && dir[dlen - 1] == '/') {
        snprintf(out, cap, "%s%s", dir, name);
    } else {
        snprintf(out, cap, "%s/%s", dir, name);
    }
}

static int mkdir_p(const char *path, mode_t mode) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
    strip_trailing_slashes(tmp);

    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        struct stat st;
        if (stat(tmp, &st) == 0 && S_ISDIR(st.st_mode)) return 0;
        return -1;
    }
    return 0;
}

/* --- Push (file & recursive directory) --- */

static int run_remote_mkdir_cmd(adb_conn_t *conn, const char *cmd) {
    adb_stream_t st;
    if (adb_stream_open(conn, cmd, &st, 10000) != 0) return -1;
    for (;;) {
        uint8_t *data = NULL;
        int n = adb_stream_read(conn, &st, &data, 5000);
        free(data);
        if (n <= 0) break;
    }
    adb_stream_close(conn, &st);
    return 0;
}

static size_t append_shell_quoted(char *dst, size_t cap, size_t pos, const char *s) {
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

typedef struct {
    char  **paths;
    size_t  count;
    size_t  cap;
} str_list_t;

static void str_list_push(str_list_t *list, const char *s) {
    if (list->count == list->cap) {
        size_t ncap = (list->cap == 0) ? 16 : list->cap * 2;
        char **np = (char **)realloc(list->paths, ncap * sizeof(char *));
        if (!np) return;
        list->paths = np;
        list->cap = ncap;
    }
    list->paths[list->count] = strdup(s);
    if (list->paths[list->count]) list->count++;
}

static void str_list_free(str_list_t *list) {
    for (size_t i = 0; i < list->count; i++) free(list->paths[i]);
    free(list->paths);
    list->paths = NULL;
    list->count = list->cap = 0;
}

static void collect_remote_dirs(const char *local_dir, const char *remote_dir, str_list_t *out) {
    str_list_push(out, remote_dir);
    DIR *dp = opendir(local_dir);
    if (!dp) return;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char child_local[PATH_MAX];
        char child_remote[PATH_MAX];
        path_join(local_dir, de->d_name, child_local, sizeof(child_local));
        path_join(remote_dir, de->d_name, child_remote, sizeof(child_remote));
        struct stat st;
        if (lstat(child_local, &st) == 0 && S_ISDIR(st.st_mode)) {
            collect_remote_dirs(child_local, child_remote, out);
        }
    }
    closedir(dp);
}

static void create_remote_dirs(adb_conn_t *conn, const char *local_dir, const char *remote_dir) {
    str_list_t dirs = {0};
    collect_remote_dirs(local_dir, remote_dir, &dirs);

    char cmd[3800];
    size_t i = 0;
    while (i < dirs.count) {
        size_t pos = (size_t)snprintf(cmd, sizeof(cmd), "shell:mkdir -p");
        size_t start_i = i;
        while (i < dirs.count) {
            size_t next = append_shell_quoted(cmd, sizeof(cmd) - 1, pos, dirs.paths[i]);
            if (next >= sizeof(cmd) - 1) {
                if (i == start_i) i++; /* Single path too long, skip */
                break;
            }
            pos = next;
            i++;
        }
        cmd[pos] = '\0';
        run_remote_mkdir_cmd(conn, cmd);
    }
    str_list_free(&dirs);
}

static int sync_push_file(sync_ctx_t *sc, const char *local_file, const char *remote_file,
                          const struct stat *st, uint8_t *buf,
                          uint64_t *total_bytes, uint64_t *file_count) {
    FILE *fp = fopen(local_file, "rb");
    if (!fp) {
        fprintf(stderr, "adb: cannot open '%s': %s\n", local_file, strerror(errno));
        return 1;
    }

    uint32_t perms = (uint32_t)(st->st_mode & 07777);
    if (perms == 0) perms = 0644;

    if (sc->conn->features & ADB_FEAT_SENDRECV_V2) {
        if (sync_send_req(sc, "SND2", remote_file, (uint32_t)strlen(remote_file)) != 0) {
            fprintf(stderr, "adb: SND2 path failed for '%s'\n", remote_file);
            fclose(fp);
            return 1;
        }
        sync_send_v2_setup_t setup;
        memcpy(setup.id, "SND2", 4);
        setup.mode = perms;
        setup.flags = 0; /* uncompressed */
        if (adb_stream_write(sc->conn, &sc->st, &setup, sizeof(setup), 15000) != 0) {
            fprintf(stderr, "adb: SND2 setup failed for '%s'\n", remote_file);
            fclose(fp);
            return 1;
        }
    } else {
        char send_spec[PATH_MAX + 32];
        snprintf(send_spec, sizeof(send_spec), "%s,%u", remote_file, perms);
        if (sync_send_req(sc, "SEND", send_spec, (uint32_t)strlen(send_spec)) != 0) {
            fprintf(stderr, "adb: SEND failed for '%s'\n", remote_file);
            fclose(fp);
            return 1;
        }
    }

    int rc = 0;
    for (;;) {
        size_t n = fread(buf, 1, SYNC_DATA_MAX, fp);
        if (n == 0) break;
        if (sync_send_req(sc, "DATA", buf, (uint32_t)n) != 0) {
            fprintf(stderr, "adb: DATA transfer failed for '%s'\n", local_file);
            rc = 1;
            break;
        }
        *total_bytes += n;
    }
    fclose(fp);
    if (rc != 0) return rc;

    uint32_t mtime = (uint32_t)st->st_mtime;
    uint8_t done_pkt[8];
    memcpy(done_pkt, "DONE", 4);
    memcpy(done_pkt + 4, &mtime, 4);
    if (adb_stream_write(sc->conn, &sc->st, done_pkt, 8, 15000) != 0) {
        fprintf(stderr, "adb: DONE failed for '%s'\n", remote_file);
        return 1;
    }

    uint8_t resp[8];
    if (sync_read_exact(sc, resp, 8) != 0) {
        fprintf(stderr, "adb: failed reading push status for '%s'\n", remote_file);
        return 1;
    }
    if (memcmp(resp, "OKAY", 4) == 0) {
        (*file_count)++;
        return 0;
    }

    uint32_t elen = 0;
    memcpy(&elen, resp + 4, 4);
    char errmsg[256] = "unknown error";
    if (elen > 0 && elen < sizeof(errmsg)) {
        sync_read_exact(sc, errmsg, elen);
        errmsg[elen] = '\0';
    }
    fprintf(stderr, "adb: push '%s' failed: %s\n", remote_file, errmsg);
    return 1;
}

static int sync_push_dir(sync_ctx_t *sc, const char *local_dir, const char *remote_dir,
                         uint8_t *buf, uint64_t *total_bytes, uint64_t *file_count) {
    DIR *dp = opendir(local_dir);
    if (!dp) {
        fprintf(stderr, "adb: cannot open directory '%s': %s\n", local_dir, strerror(errno));
        return 1;
    }

    int rc = 0;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;

        char child_local[PATH_MAX];
        char child_remote[PATH_MAX];
        path_join(local_dir, de->d_name, child_local, sizeof(child_local));
        path_join(remote_dir, de->d_name, child_remote, sizeof(child_remote));

        struct stat st;
        if (lstat(child_local, &st) != 0) {
            fprintf(stderr, "adb: cannot stat '%s': %s\n", child_local, strerror(errno));
            rc = 1;
            break;
        }
        if (S_ISLNK(st.st_mode)) {
            /* Follow symlink only if it targets a regular file (avoid dir loops) */
            if (stat(child_local, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        }

        if (S_ISDIR(st.st_mode)) {
            rc = sync_push_dir(sc, child_local, child_remote, buf, total_bytes, file_count);
            if (rc != 0) break;
        } else if (S_ISREG(st.st_mode)) {
            rc = sync_push_file(sc, child_local, child_remote, &st, buf, total_bytes, file_count);
            if (rc != 0) break;
        }
    }

    closedir(dp);
    return rc;
}

int adb_sync_push(adb_conn_t *conn, const char *local_path, const char *remote_path) {
    char resolved_local[PATH_MAX];
    at_resolve_local_path(local_path, false, resolved_local, sizeof(resolved_local));
    strip_trailing_slashes(resolved_local);

    struct stat st;
    if (stat(resolved_local, &st) != 0) {
        fprintf(stderr, "adb: cannot stat '%s': %s\n", local_path, strerror(errno));
        return 1;
    }
    if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) {
        fprintf(stderr, "adb: '%s' is not a regular file or directory\n", local_path);
        return 1;
    }

    sync_ctx_t sc;
    if (sync_open(conn, &sc) != 0) return 1;

    uint8_t *buf = (uint8_t *)malloc(SYNC_DATA_MAX);
    if (!buf) {
        sync_close(&sc);
        return 1;
    }

    char clean_remote[PATH_MAX];
    snprintf(clean_remote, sizeof(clean_remote), "%s", remote_path);
    strip_trailing_slashes(clean_remote);

    char final_remote[PATH_MAX];
    uint32_t rmode = 0;
    uint64_t rsize = 0;
    int64_t rmtime = 0;
    bool remote_exists = sync_stat_remote(&sc, clean_remote, &rmode, &rsize, &rmtime);

    if (remote_exists && S_ISDIR(rmode)) {
        char tmp[PATH_MAX];
        snprintf(tmp, sizeof(tmp), "%s", resolved_local);
        path_join(clean_remote, basename(tmp), final_remote, sizeof(final_remote));
    } else if (S_ISDIR(st.st_mode) && remote_exists && !S_ISDIR(rmode)) {
        fprintf(stderr, "adb: cannot push directory '%s' onto non-directory '%s'\n",
                local_path, remote_path);
        free(buf);
        sync_close(&sc);
        return 1;
    } else {
        snprintf(final_remote, sizeof(final_remote), "%s", clean_remote);
    }

    double t0 = now_sec();
    uint64_t total_bytes = 0;
    uint64_t file_count = 0;
    int rc;

    if (S_ISDIR(st.st_mode)) {
        /* Pre-create remote directories via shell:mkdir -p to preserve empty dirs
         * and avoid adbd secure_mkdirs EPERM on non-root /data/local/tmp paths. */
        sync_close(&sc);
        create_remote_dirs(conn, resolved_local, final_remote);
        if (sync_open(conn, &sc) != 0) {
            free(buf);
            return 1;
        }
        rc = sync_push_dir(&sc, resolved_local, final_remote, buf, &total_bytes, &file_count);
    } else {
        rc = sync_push_file(&sc, resolved_local, final_remote, &st, buf, &total_bytes, &file_count);
    }

    if (rc == 0) {
        double dt = now_sec() - t0;
        double mbps = (dt > 0.0001) ? ((double)total_bytes / (1024.0 * 1024.0) / dt) : 0.0;
        printf("%s: %llu %s pushed. %.1f MB/s (%llu bytes in %.3fs)\n",
               local_path, (unsigned long long)file_count,
               (file_count == 1 ? "file" : "files"),
               mbps, (unsigned long long)total_bytes, dt);
    }

    free(buf);
    sync_close(&sc);
    return rc;
}

/* --- Pull (file & recursive directory) --- */

static int sync_pull_file(sync_ctx_t *sc, const char *remote_file, const char *local_file,
                          uint8_t *buf, uint64_t *total_bytes, uint64_t *file_count) {
    if (sc->conn->features & ADB_FEAT_SENDRECV_V2) {
        if (sync_send_req(sc, "RCV2", remote_file, (uint32_t)strlen(remote_file)) != 0) {
            fprintf(stderr, "adb: RCV2 path failed for '%s'\n", remote_file);
            return 1;
        }
        sync_recv_v2_setup_t setup;
        memcpy(setup.id, "RCV2", 4);
        setup.flags = 0; /* uncompressed */
        if (adb_stream_write(sc->conn, &sc->st, &setup, sizeof(setup), 15000) != 0) {
            fprintf(stderr, "adb: RCV2 setup failed for '%s'\n", remote_file);
            return 1;
        }
    } else {
        if (sync_send_req(sc, "RECV", remote_file, (uint32_t)strlen(remote_file)) != 0) {
            fprintf(stderr, "adb: RECV failed for '%s'\n", remote_file);
            return 1;
        }
    }

    FILE *fp = NULL;
    int rc = 0;

    for (;;) {
        uint8_t hdr[8];
        if (sync_read_exact(sc, hdr, 8) != 0) {
            fprintf(stderr, "adb: pull interrupted for '%s'\n", remote_file);
            rc = 1;
            break;
        }
        uint32_t len = 0;
        memcpy(&len, hdr + 4, 4);

        if (memcmp(hdr, "DATA", 4) == 0) {
            if (!fp) {
                fp = fopen(local_file, "wb");
                if (!fp) {
                    fprintf(stderr, "adb: cannot create '%s': %s\n", local_file, strerror(errno));
                    rc = 1;
                    break;
                }
            }
            if (len > SYNC_DATA_MAX) {
                fprintf(stderr, "adb: oversized DATA chunk (%u)\n", len);
                rc = 1;
                break;
            }
            if (sync_read_exact(sc, buf, len) != 0) {
                fprintf(stderr, "adb: pull data read failed for '%s'\n", remote_file);
                rc = 1;
                break;
            }
            if (fwrite(buf, 1, len, fp) != len) {
                fprintf(stderr, "adb: local write failed: %s\n", strerror(errno));
                rc = 1;
                break;
            }
            *total_bytes += len;
        } else if (memcmp(hdr, "DONE", 4) == 0) {
            if (!fp) {
                /* Empty 0-byte file */
                fp = fopen(local_file, "wb");
            }
            (*file_count)++;
            break;
        } else if (memcmp(hdr, "FAIL", 4) == 0) {
            char errmsg[256] = "remote error";
            if (len > 0 && len < sizeof(errmsg)) {
                sync_read_exact(sc, errmsg, len);
                errmsg[len] = '\0';
            }
            fprintf(stderr, "adb: pull '%s' failed: %s\n", remote_file, errmsg);
            rc = 1;
            break;
        } else {
            fprintf(stderr, "adb: unexpected sync packet\n");
            rc = 1;
            break;
        }
    }

    if (fp) fclose(fp);
    return rc;
}

typedef struct {
    char    *name;
    uint32_t mode;
} dent_item_t;

static int sync_pull_dir(sync_ctx_t *sc, const char *remote_dir, const char *local_dir,
                         uint8_t *buf, uint64_t *total_bytes, uint64_t *file_count) {
    if (mkdir_p(local_dir, 0755) != 0) {
        fprintf(stderr, "adb: cannot create directory '%s': %s\n", local_dir, strerror(errno));
        return 1;
    }

    bool use_ls_v2 = (sc->conn->features & ADB_FEAT_LS_V2) != 0;
    if (sync_send_req(sc, use_ls_v2 ? "LIS2" : "LIST", remote_dir, (uint32_t)strlen(remote_dir)) != 0) {
        fprintf(stderr, "adb: %s failed for '%s'\n", use_ls_v2 ? "LIS2" : "LIST", remote_dir);
        return 1;
    }

    /* Drain all DENT/DNT2 entries before issuing nested LIST/RECV on the same sync stream */
    dent_item_t *items = NULL;
    size_t count = 0, cap = 0;

    for (;;) {
        uint32_t mode = 0, namelen = 0;
        if (use_ls_v2) {
            sync_dent_v2_t d2;
            if (sync_read_exact(sc, &d2, sizeof(d2)) != 0) break;
            if (memcmp(d2.id, "DONE", 4) == 0) break;
            if (memcmp(d2.id, "DNT2", 4) != 0) break;
            mode = d2.mode;
            namelen = d2.namelen;
        } else {
            uint8_t hdr[20];
            if (sync_read_exact(sc, hdr, 20) != 0) break;
            if (memcmp(hdr, "DONE", 4) == 0) break;
            if (memcmp(hdr, "DENT", 4) != 0) break;
            memcpy(&mode, hdr + 4, 4);
            memcpy(&namelen, hdr + 16, 4);
        }

        char *name = (char *)malloc(namelen + 1);
        if (!name) break;
        if (sync_read_exact(sc, name, namelen) != 0) {
            free(name);
            break;
        }
        name[namelen] = '\0';

        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
            free(name);
            continue;
        }

        if (count == cap) {
            size_t ncap = (cap == 0) ? 32 : cap * 2;
            dent_item_t *nitems = (dent_item_t *)realloc(items, ncap * sizeof(dent_item_t));
            if (!nitems) {
                free(name);
                break;
            }
            items = nitems;
            cap = ncap;
        }
        items[count].name = name;
        items[count].mode = mode;
        count++;
    }

    int rc = 0;
    for (size_t i = 0; i < count; i++) {
        char child_remote[PATH_MAX];
        char child_local[PATH_MAX];
        path_join(remote_dir, items[i].name, child_remote, sizeof(child_remote));
        path_join(local_dir, items[i].name, child_local, sizeof(child_local));

        if (S_ISDIR(items[i].mode)) {
            rc = sync_pull_dir(sc, child_remote, child_local, buf, total_bytes, file_count);
        } else if (S_ISREG(items[i].mode)) {
            rc = sync_pull_file(sc, child_remote, child_local, buf, total_bytes, file_count);
        }
        if (rc != 0) break;
    }

    for (size_t i = 0; i < count; i++) free(items[i].name);
    free(items);
    return rc;
}

int adb_sync_pull(adb_conn_t *conn, const char *remote_path, const char *local_path) {
    sync_ctx_t sc;
    if (sync_open(conn, &sc) != 0) return 1;

    uint8_t *buf = (uint8_t *)malloc(SYNC_DATA_MAX);
    if (!buf) {
        sync_close(&sc);
        return 1;
    }

    char clean_remote[PATH_MAX];
    snprintf(clean_remote, sizeof(clean_remote), "%s", remote_path);
    strip_trailing_slashes(clean_remote);

    uint32_t rmode = 0;
    uint64_t rsize = 0;
    int64_t rmtime = 0;
    bool is_remote_dir = false;
    if (sync_stat_remote(&sc, clean_remote, &rmode, &rsize, &rmtime)) {
        is_remote_dir = S_ISDIR(rmode);
    }

    char rtmp[PATH_MAX];
    snprintf(rtmp, sizeof(rtmp), "%s", clean_remote);
    const char *rbase = basename(rtmp);

    char final_local[PATH_MAX];
    if (!local_path || !local_path[0]) {
        snprintf(final_local, sizeof(final_local), "%s", rbase);
    } else {
        char resolved[PATH_MAX];
        at_resolve_local_path(local_path, true, resolved, sizeof(resolved));
        strip_trailing_slashes(resolved);
        struct stat lst;
        if (stat(resolved, &lst) == 0) {
            if (S_ISDIR(lst.st_mode)) {
                path_join(resolved, rbase, final_local, sizeof(final_local));
            } else if (is_remote_dir) {
                fprintf(stderr, "adb: cannot pull directory '%s' onto non-directory '%s'\n",
                        remote_path, local_path);
                free(buf);
                sync_close(&sc);
                return 1;
            } else {
                snprintf(final_local, sizeof(final_local), "%s", resolved);
            }
        } else {
            snprintf(final_local, sizeof(final_local), "%s", resolved);
        }
    }

    double t0 = now_sec();
    uint64_t total_bytes = 0;
    uint64_t file_count = 0;
    int rc;

    if (is_remote_dir) {
        rc = sync_pull_dir(&sc, clean_remote, final_local, buf, &total_bytes, &file_count);
    } else {
        rc = sync_pull_file(&sc, clean_remote, final_local, buf, &total_bytes, &file_count);
    }

    if (rc == 0) {
        double dt = now_sec() - t0;
        double mbps = (dt > 0.0001) ? ((double)total_bytes / (1024.0 * 1024.0) / dt) : 0.0;
        printf("%s: %llu %s pulled. %.1f MB/s (%llu bytes in %.3fs)\n",
               remote_path, (unsigned long long)file_count,
               (file_count == 1 ? "file" : "files"),
               mbps, (unsigned long long)total_bytes, dt);
    }

    free(buf);
    sync_close(&sc);
    return rc;
}

/* --- ls --- */

static const char *mode_to_type(uint32_t mode) {
    if (S_ISDIR(mode))  return "dir";
    if (S_ISREG(mode))  return "file";
    if (S_ISLNK(mode))  return "link";
    if (S_ISCHR(mode))  return "char";
    if (S_ISBLK(mode))  return "block";
    if (S_ISFIFO(mode)) return "fifo";
    if (S_ISSOCK(mode)) return "sock";
    return "other";
}

int adb_sync_ls(adb_conn_t *conn, const char *remote_path, bool json_out) {
    sync_ctx_t sc;
    if (sync_open(conn, &sc) != 0) return 1;

    bool use_ls_v2 = (conn->features & ADB_FEAT_LS_V2) != 0;
    if (sync_send_req(&sc, use_ls_v2 ? "LIS2" : "LIST", remote_path, (uint32_t)strlen(remote_path)) != 0) {
        fprintf(stderr, "adb: %s failed\n", use_ls_v2 ? "LIS2" : "LIST");
        sync_close(&sc);
        return 1;
    }

    if (json_out) fputc('[', stdout);
    bool first = true;

    for (;;) {
        uint32_t mode = 0, namelen = 0;
        uint64_t size = 0;
        int64_t mtime = 0;
        if (use_ls_v2) {
            sync_dent_v2_t d2;
            if (sync_read_exact(&sc, &d2, sizeof(d2)) != 0) break;
            if (memcmp(d2.id, "DONE", 4) == 0) break;
            if (memcmp(d2.id, "DNT2", 4) != 0) break;
            mode = d2.mode;
            size = d2.size;
            mtime = d2.mtime;
            namelen = d2.namelen;
        } else {
            uint8_t hdr[20];
            if (sync_read_exact(&sc, hdr, 20) != 0) break;
            if (memcmp(hdr, "DONE", 4) == 0) break;
            if (memcmp(hdr, "DENT", 4) != 0) break;
            uint32_t s32 = 0, t32 = 0;
            memcpy(&mode, hdr + 4, 4);
            memcpy(&s32, hdr + 8, 4);
            memcpy(&t32, hdr + 12, 4);
            memcpy(&namelen, hdr + 16, 4);
            size = s32;
            mtime = (int64_t)t32;
        }

        char *name = (char *)malloc(namelen + 1);
        if (!name) break;
        if (sync_read_exact(&sc, name, namelen) != 0) {
            free(name);
            break;
        }
        name[namelen] = '\0';
        if (json_out) {
            if (!first) fputc(',', stdout);
            first = false;
            fputs("{\"name\":", stdout);
            adb_json_print_str(stdout, name);
            fprintf(stdout, ",\"type\":\"%s\",\"mode\":%u,\"size\":%llu,\"mtime\":%lld}",
                    mode_to_type(mode), mode,
                    (unsigned long long)size, (long long)mtime);
        } else {
            printf("%08x %08llx %08llx %s\n", mode,
                   (unsigned long long)size, (unsigned long long)mtime, name);
        }
        free(name);
    }

    if (json_out) fputs("]\n", stdout);
    sync_close(&sc);
    return 0;
}

/* --- Sideload (Android Recovery OTA, sideload-host v2 + legacy v1 fallback) --- */

static int sideload_read_exact(sync_ctx_t *sc, void *dst, size_t need,
                               volatile sig_atomic_t *stop_flag) {
    uint8_t *out = (uint8_t *)dst;
    size_t got = 0;
    while (got < need) {
        if (stop_flag && *stop_flag) return -1;
        if (sc->pos < sc->len) {
            size_t avail = sc->len - sc->pos;
            size_t take = (need - got < avail) ? (need - got) : avail;
            memcpy(out + got, sc->buf + sc->pos, take);
            sc->pos += take;
            got += take;
            continue;
        }
        free(sc->buf);
        sc->buf = NULL;
        sc->len = sc->pos = 0;
        /* Recovery may pause for tens of seconds while verifying/flashing */
        int n = adb_stream_read(sc->conn, &sc->st, &sc->buf, 1000);
        if (n == IUH_LIBUSB_ERROR_TIMEOUT) continue;
        if (n <= 0) return -1;
        sc->len = (size_t)n;
    }
    return 0;
}

int adb_sideload(adb_conn_t *conn, const char *local_path, volatile sig_atomic_t *stop_flag) {
    char resolved[PATH_MAX];
    at_resolve_local_path(local_path, false, resolved, sizeof(resolved));

    struct stat st;
    if (stat(resolved, &st) != 0) {
        fprintf(stderr, "adb: cannot stat '%s': %s\n", local_path, strerror(errno));
        return 1;
    }
    if (!S_ISREG(st.st_mode)) {
        fprintf(stderr, "adb: '%s' is not a regular file\n", local_path);
        return 1;
    }
    uint64_t file_size = (uint64_t)st.st_size;

    FILE *fp = fopen(resolved, "rb");
    if (!fp) {
        fprintf(stderr, "adb: cannot open '%s': %s\n", local_path, strerror(errno));
        return 1;
    }

    uint8_t *buf = (uint8_t *)malloc(SIDELOAD_BLK_SIZE);
    if (!buf) {
        fclose(fp);
        return 1;
    }

    sync_ctx_t sc;
    memset(&sc, 0, sizeof(sc));
    sc.conn = conn;

    char dest[128];
    snprintf(dest, sizeof(dest), "sideload-host:%llu:%u",
             (unsigned long long)file_size, SIDELOAD_BLK_SIZE);

    int open_rc = adb_stream_open(conn, dest, &sc.st, 15000);
    if (open_rc == -2) {
        /* Legacy pre-Android 5.0 recovery fallback: sideload:<size> */
        snprintf(dest, sizeof(dest), "sideload:%llu", (unsigned long long)file_size);
        if (adb_stream_open(conn, dest, &sc.st, 15000) != 0) {
            fprintf(stderr, "adb: sideload refused by device (is it in recovery sideload mode?)\n");
            free(buf);
            fclose(fp);
            return 1;
        }
        uint64_t sent = 0;
        int last_pct = -1;
        int rc = 0;
        for (;;) {
            if (stop_flag && *stop_flag) { rc = 1; break; }
            size_t n = fread(buf, 1, SIDELOAD_BLK_SIZE, fp);
            if (n == 0) break;
            if (adb_stream_write(conn, &sc.st, buf, n, 30000) != 0) {
                fprintf(stderr, "\nadb: sideload write failed\n");
                rc = 1;
                break;
            }
            sent += n;
            int pct = (file_size > 0) ? (int)(sent * 100 / file_size) : 100;
            if (pct != last_pct) {
                printf("\rserving: '%s'  (~%d%%)    ", local_path, pct);
                fflush(stdout);
                last_pct = pct;
            }
        }
        if (rc == 0) printf("\nTotal xfer: 1.00x\n");
        sync_close(&sc);
        free(buf);
        fclose(fp);
        return rc;
    }
    if (open_rc != 0) {
        fprintf(stderr, "adb: failed to open sideload-host service (rc=%d)\n", open_rc);
        free(buf);
        fclose(fp);
        return 1;
    }

    uint64_t bytes_sent = 0;
    int last_pct = -1;
    int rc = 0;

    for (;;) {
        char cmd[9];
        if (sideload_read_exact(&sc, cmd, 8, stop_flag) != 0) {
            fprintf(stderr, "\nadb: sideload connection closed unexpectedly\n");
            rc = 1;
            break;
        }
        cmd[8] = '\0';

        if (memcmp(cmd, "DONEDONE", 8) == 0) {
            double ratio = (file_size > 0) ? ((double)bytes_sent / (double)file_size) : 1.0;
            printf("\rTotal xfer: %.2fx                    \n", ratio);
            rc = 0;
            break;
        }
        if (memcmp(cmd, "FAILFAIL", 8) == 0) {
            fprintf(stderr, "\nadb: sideload failed on device\n");
            rc = 1;
            break;
        }

        char *end = NULL;
        uint64_t blk = strtoull(cmd, &end, 10);
        if (end == cmd) {
            fprintf(stderr, "\nadb: invalid sideload block request '%.8s'\n", cmd);
            rc = 1;
            break;
        }

        uint64_t offset = blk * (uint64_t)SIDELOAD_BLK_SIZE;
        if (offset >= file_size) {
            fprintf(stderr, "\nadb: sideload block %llu out of range\n", (unsigned long long)blk);
            rc = 1;
            break;
        }

        size_t to_send = (file_size - offset < SIDELOAD_BLK_SIZE)
                             ? (size_t)(file_size - offset)
                             : (size_t)SIDELOAD_BLK_SIZE;

        if (fseeko(fp, (off_t)offset, SEEK_SET) != 0 ||
            fread(buf, 1, to_send, fp) != to_send) {
            fprintf(stderr, "\nadb: failed reading '%s' at offset %llu\n",
                    local_path, (unsigned long long)offset);
            rc = 1;
            break;
        }

        if (adb_stream_write(conn, &sc.st, buf, to_send, 30000) != 0) {
            fprintf(stderr, "\nadb: sideload write failed\n");
            rc = 1;
            break;
        }

        bytes_sent += to_send;
        int pct = (file_size > 0) ? (int)(bytes_sent * 100 / file_size) : 100;
        if (pct > 100) pct = 100;
        if (pct != last_pct) {
            printf("\rserving: '%s'  (~%d%%)    ", local_path, pct);
            fflush(stdout);
            last_pct = pct;
        }
    }

    sync_close(&sc);
    free(buf);
    fclose(fp);
    return rc;
}
