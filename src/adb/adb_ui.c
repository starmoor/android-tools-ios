#include "adb/adb_extra.h"
#include "adb/adb_json.h"
#include "adb/adb_shell.h"
#include "common/at_usb.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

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

static int ui_capture_xml(adb_conn_t *conn, char **out_xml, size_t *out_len) {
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
    *out_xml = xml;
    *out_len = xml_len;
    return 0;
}

/* --- Lightweight XML <node ...> parser for `adb ui find` --- */

typedef struct {
    char text[512];
    char id[256];
    char desc[512];
    char cls[256];
    char bounds[64];
    bool clickable;
    bool enabled;
    int x1, y1, x2, y2;
    int cx, cy;
    bool has_bounds;
} ui_node_t;

static void append_utf8(char *out, size_t cap, size_t *pos, unsigned int cp) {
    if (cp < 0x80) {
        if (*pos + 1 < cap) out[(*pos)++] = (char)cp;
    } else if (cp < 0x800) {
        if (*pos + 2 < cap) {
            out[(*pos)++] = (char)(0xC0 | (cp >> 6));
            out[(*pos)++] = (char)(0x80 | (cp & 0x3F));
        }
    } else if (cp < 0x10000) {
        if (*pos + 3 < cap) {
            out[(*pos)++] = (char)(0xE0 | (cp >> 12));
            out[(*pos)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[(*pos)++] = (char)(0x80 | (cp & 0x3F));
        }
    } else if (cp <= 0x10FFFF) {
        if (*pos + 4 < cap) {
            out[(*pos)++] = (char)(0xF0 | (cp >> 18));
            out[(*pos)++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            out[(*pos)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[(*pos)++] = (char)(0x80 | (cp & 0x3F));
        }
    }
}

static void xml_unescape(const char *src, size_t slen, char *dst, size_t cap) {
    size_t pos = 0;
    for (size_t i = 0; i < slen && pos + 1 < cap; i++) {
        if (src[i] == '&') {
            const char *semi = memchr(src + i, ';', slen - i);
            if (semi && semi > src + i + 1 && (size_t)(semi - (src + i)) <= 10) {
                size_t elen = (size_t)(semi - (src + i + 1));
                const char *ent = src + i + 1;
                if (elen == 3 && memcmp(ent, "amp", 3) == 0) {
                    dst[pos++] = '&';
                    i = (size_t)(semi - src);
                    continue;
                }
                if (elen == 2 && memcmp(ent, "lt", 2) == 0) {
                    dst[pos++] = '<';
                    i = (size_t)(semi - src);
                    continue;
                }
                if (elen == 2 && memcmp(ent, "gt", 2) == 0) {
                    dst[pos++] = '>';
                    i = (size_t)(semi - src);
                    continue;
                }
                if (elen == 4 && memcmp(ent, "quot", 4) == 0) {
                    dst[pos++] = '"';
                    i = (size_t)(semi - src);
                    continue;
                }
                if (elen == 4 && memcmp(ent, "apos", 4) == 0) {
                    dst[pos++] = '\'';
                    i = (size_t)(semi - src);
                    continue;
                }
                if (ent[0] == '#' && elen >= 2) {
                    char num[16];
                    if (elen - 1 < sizeof(num)) {
                        memcpy(num, ent + 1, elen - 1);
                        num[elen - 1] = '\0';
                        unsigned long cp = (num[0] == 'x' || num[0] == 'X')
                                               ? strtoul(num + 1, NULL, 16)
                                               : strtoul(num, NULL, 10);
                        if (cp > 0) {
                            append_utf8(dst, cap, &pos, (unsigned int)cp);
                            i = (size_t)(semi - src);
                            continue;
                        }
                    }
                }
            }
        }
        dst[pos++] = src[i];
    }
    dst[pos] = '\0';
}

static bool str_matches(const char *haystack, const char *needle, bool exact) {
    if (!needle) return true;
    if (!haystack || !haystack[0]) return false;
    if (exact) return strcmp(haystack, needle) == 0;

    size_t nlen = strlen(needle);
    if (nlen == 0) return true;
    for (const char *p = haystack; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

static const char *parse_node_tag(const char *p, ui_node_t *node) {
    memset(node, 0, sizeof(*node));
    while (*p && *p != '>') {
        while (*p && (isspace((unsigned char)*p) || *p == '/')) p++;
        if (*p == '>' || !*p) break;

        const char *kstart = p;
        while (*p && *p != '=' && *p != '>' && !isspace((unsigned char)*p)) p++;
        size_t klen = (size_t)(p - kstart);

        while (*p && isspace((unsigned char)*p)) p++;
        if (*p != '=') {
            while (*p && *p != '>' && !isspace((unsigned char)*p)) p++;
            continue;
        }
        p++; /* skip '=' */
        while (*p && isspace((unsigned char)*p)) p++;

        char quote = (*p == '"' || *p == '\'') ? *p++ : '\0';
        const char *vstart = p;
        if (quote) {
            while (*p && *p != quote) p++;
        } else {
            while (*p && *p != '>' && !isspace((unsigned char)*p)) p++;
        }
        size_t vlen = (size_t)(p - vstart);
        if (quote && *p == quote) p++;

        if (klen == 4 && memcmp(kstart, "text", 4) == 0) {
            xml_unescape(vstart, vlen, node->text, sizeof(node->text));
        } else if (klen == 11 && memcmp(kstart, "resource-id", 11) == 0) {
            xml_unescape(vstart, vlen, node->id, sizeof(node->id));
        } else if (klen == 12 && memcmp(kstart, "content-desc", 12) == 0) {
            xml_unescape(vstart, vlen, node->desc, sizeof(node->desc));
        } else if (klen == 5 && memcmp(kstart, "class", 5) == 0) {
            xml_unescape(vstart, vlen, node->cls, sizeof(node->cls));
        } else if (klen == 6 && memcmp(kstart, "bounds", 6) == 0) {
            xml_unescape(vstart, vlen, node->bounds, sizeof(node->bounds));
            if (sscanf(node->bounds, "[%d,%d][%d,%d]",
                       &node->x1, &node->y1, &node->x2, &node->y2) == 4) {
                node->cx = (node->x1 + node->x2) / 2;
                node->cy = (node->y1 + node->y2) / 2;
                node->has_bounds = true;
            }
        } else if (klen == 9 && memcmp(kstart, "clickable", 9) == 0) {
            node->clickable = (vlen == 4 && memcmp(vstart, "true", 4) == 0);
        } else if (klen == 7 && memcmp(kstart, "enabled", 7) == 0) {
            node->enabled = (vlen == 4 && memcmp(vstart, "true", 4) == 0);
        }
    }
    return (*p == '>') ? p + 1 : p;
}

static int ui_find(adb_conn_t *conn, int argc, char **argv, bool json_out) {
    const char *q_any = NULL;
    const char *q_text = NULL;
    const char *q_id = NULL;
    const char *q_desc = NULL;
    const char *q_class = NULL;
    bool only_clickable = false;
    bool exact = false;
    bool show_all = false;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--text") == 0 && i + 1 < argc) {
            q_text = argv[++i];
        } else if (strcmp(argv[i], "--id") == 0 && i + 1 < argc) {
            q_id = argv[++i];
        } else if (strcmp(argv[i], "--desc") == 0 && i + 1 < argc) {
            q_desc = argv[++i];
        } else if (strcmp(argv[i], "--class") == 0 && i + 1 < argc) {
            q_class = argv[++i];
        } else if (strcmp(argv[i], "--clickable") == 0) {
            only_clickable = true;
        } else if (strcmp(argv[i], "--exact") == 0) {
            exact = true;
        } else if (strcmp(argv[i], "--all") == 0) {
            show_all = true;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "adb ui find: unknown option '%s'\n", argv[i]);
            return 2;
        } else if (!q_any) {
            q_any = argv[i];
        } else {
            fprintf(stderr, "adb ui find: unexpected argument '%s'\n", argv[i]);
            return 2;
        }
    }

    if (!show_all && !only_clickable && !q_any && !q_text && !q_id && !q_desc && !q_class) {
        fprintf(stderr,
                "Usage: adb ui find [--text <s>] [--id <s>] [--desc <s>] [--class <s>] "
                "[--clickable] [--exact] [--all] [<query>]\n");
        return 2;
    }

    char *xml = NULL;
    size_t xml_len = 0;
    int rc = ui_capture_xml(conn, &xml, &xml_len);
    if (rc != 0) return rc;

    if (json_out) fputc('[', stdout);
    size_t match_count = 0;

    const char *p = xml;
    while ((p = strstr(p, "<node")) != NULL) {
        p += 5;
        if (!isspace((unsigned char)*p)) continue;

        ui_node_t node;
        p = parse_node_tag(p, &node);

        if (only_clickable && !node.clickable) continue;
        if (q_text && !str_matches(node.text, q_text, exact)) continue;
        if (q_id && !str_matches(node.id, q_id, exact)) continue;
        if (q_desc && !str_matches(node.desc, q_desc, exact)) continue;
        if (q_class && !str_matches(node.cls, q_class, exact)) continue;
        if (q_any) {
            if (!str_matches(node.text, q_any, exact) &&
                !str_matches(node.desc, q_any, exact) &&
                !str_matches(node.id, q_any, exact)) {
                continue;
            }
        }

        if (json_out) {
            if (match_count > 0) fputc(',', stdout);
            fputs("{\"text\":", stdout);
            adb_json_print_str(stdout, node.text);
            fputs(",\"id\":", stdout);
            adb_json_print_str(stdout, node.id);
            fputs(",\"desc\":", stdout);
            adb_json_print_str(stdout, node.desc);
            fputs(",\"class\":", stdout);
            adb_json_print_str(stdout, node.cls);
            fprintf(stdout, ",\"clickable\":%s,\"enabled\":%s",
                    node.clickable ? "true" : "false",
                    node.enabled ? "true" : "false");
            if (node.has_bounds) {
                fprintf(stdout, ",\"bounds\":[%d,%d,%d,%d],\"center\":[%d,%d]",
                        node.x1, node.y1, node.x2, node.y2, node.cx, node.cy);
            }
            fputc('}', stdout);
        } else {
            if (node.has_bounds) {
                printf("(%d, %d)\t%s", node.cx, node.cy, node.bounds);
            } else {
                printf("(-, -)\t[]");
            }
            if (node.text[0]) printf("\ttext=\"%s\"", node.text);
            if (node.desc[0]) printf("\tdesc=\"%s\"", node.desc);
            if (node.id[0])   printf("\tid=\"%s\"", node.id);
            if (node.cls[0])  printf("\tclass=\"%s\"", node.cls);
            if (node.clickable) fputs("\t[clickable]", stdout);
            fputc('\n', stdout);
        }
        match_count++;
    }

    if (json_out) fputs("]\n", stdout);
    free(xml);
    return (match_count > 0 || show_all) ? 0 : 1;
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
                "  adb ui dump [out.xml]\n"
                "  adb ui find [--text <s>] [--id <s>] [--desc <s>] [--class <s>] "
                "[--clickable] [--exact] [--all] [<query>]\n");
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
        char *xml = NULL;
        size_t xml_len = 0;
        int rc = ui_capture_xml(conn, &xml, &xml_len);
        if (rc != 0) return rc;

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
    if (strcmp(sub, "find") == 0) {
        return ui_find(conn, argc - 1, argv + 1, json_out);
    }

    fprintf(stderr, "adb ui: unknown subcommand '%s'\n", sub);
    return 2;
}
