/*
 * 读取设备短信库（sqlite3），使用内置 sqlite 源码静态编译，
 * 不依赖设备上是否安装了 sqlite 动态库。
 */
#include "smsdb.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sqlite3.h"

struct sw_smsdb {
    char error[160];
};

static void set_error(sw_smsdb_t *db, const char *text) {
    if (db)
        snprintf(db->error, sizeof(db->error), "%s", text ? text : "");
}

sw_smsdb_t *sw_smsdb_create(void) {
    sw_smsdb_t *db = (sw_smsdb_t *)calloc(1, sizeof(*db));
    if (db)
        db->error[0] = 0;
    return db;
}

void sw_smsdb_destroy(sw_smsdb_t *db) {
    free(db);
}

int sw_smsdb_ready(const sw_smsdb_t *db) {
    return db != NULL;
}

const char *sw_smsdb_error(const sw_smsdb_t *db) {
    return db ? db->error : "短信库未初始化";
}

static void copy_column_text(sqlite3_stmt *stmt, int index,
                             char *out, size_t outsz) {
    const unsigned char *text;

    if (!outsz)
        return;
    text = sqlite3_column_text(stmt, index);
    if (!text) {
        out[0] = 0;
        return;
    }
    strncpy(out, (const char *)text, outsz - 1);
    out[outsz - 1] = 0;
}

static int hex_digit(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* 部分机型（如中兴 U10L）把短信正文以 UCS2 大端十六进制串存储 */
static int is_ucs2_hex_n(const char *s, size_t len) {
    size_t i;

    if (len < 4 || (len % 4) != 0)
        return 0;
    for (i = 0; i < len; i++)
        if (hex_digit((unsigned char)s[i]) < 0)
            return 0;
    return 1;
}

static int is_ucs2_hex(const char *s) {
    return is_ucs2_hex_n(s, strlen(s));
}

static unsigned int hex_unit(const char *p) {
    return (unsigned int)((hex_digit((unsigned char)p[0]) << 12) |
                          (hex_digit((unsigned char)p[1]) << 8) |
                          (hex_digit((unsigned char)p[2]) << 4) |
                          hex_digit((unsigned char)p[3]));
}

static void ucs2_hex_to_utf8(const char *hex, char *out, size_t outsz) {
    size_t used = 0;
    size_t i = 0;
    size_t len = strlen(hex);

    if (!outsz)
        return;
    while (i + 3 < len && used + 4 < outsz) {
        unsigned int u = hex_unit(hex + i);
        i += 4;
        if (u >= 0xD800 && u <= 0xDBFF && i + 3 < len) {
            unsigned int lo = hex_unit(hex + i);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                i += 4;
            }
        }
        if (u < 0x80) {
            out[used++] = (char)u;
        } else if (u < 0x800) {
            out[used++] = (char)(0xC0 | (u >> 6));
            out[used++] = (char)(0x80 | (u & 0x3F));
        } else if (u < 0x10000) {
            out[used++] = (char)(0xE0 | (u >> 12));
            out[used++] = (char)(0x80 | ((u >> 6) & 0x3F));
            out[used++] = (char)(0x80 | (u & 0x3F));
        } else {
            out[used++] = (char)(0xF0 | (u >> 18));
            out[used++] = (char)(0x80 | ((u >> 12) & 0x3F));
            out[used++] = (char)(0x80 | ((u >> 6) & 0x3F));
            out[used++] = (char)(0x80 | (u & 0x3F));
        }
    }
    out[used] = 0;
}

static int open_database_flags(sw_smsdb_t *db, const char *path, int flags,
                               sqlite3 **out) {
    int rc;

    *out = NULL;
    if (!path || !path[0]) {
        set_error(db, "短信数据库路径为空");
        return -1;
    }
    rc = sqlite3_open_v2(path, out, flags, NULL);
    if (rc != SQLITE_OK || !*out) {
        set_error(db, "打开短信数据库失败（文件不存在或被占用）");
        if (*out) {
            sqlite3_close(*out);
            *out = NULL;
        }
        return -1;
    }
    sqlite3_busy_timeout(*out, 800);
    return 0;
}

static int open_database(sw_smsdb_t *db, const char *path, sqlite3 **out) {
    return open_database_flags(db, path, SQLITE_OPEN_READONLY, out);
}

long long sw_smsdb_max_id(sw_smsdb_t *db, const char *path) {
    static const char sql[] = "SELECT COALESCE(MAX(id),0) FROM sms";
    sqlite3 *handle = NULL;
    sqlite3_stmt *stmt = NULL;
    long long result = -1;

    if (!db || open_database(db, path, &handle) < 0)
        return -1;
    if (sqlite3_prepare_v2(handle, sql, -1, &stmt, NULL) != SQLITE_OK ||
        !stmt) {
        set_error(db, "读取短信表失败：sms 表不存在");
        sqlite3_close(handle);
        return -1;
    }
    if (sqlite3_step(stmt) == SQLITE_ROW)
        result = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    sqlite3_close(handle);
    return result;
}

static int prepare_fetch(sqlite3 *handle, long long after_id, int limit,
                         sqlite3_stmt **stmt, int *has_meta, int *has_cc) {
    /* 只取收件箱：Tag 2=已发送、3=未知、4=草稿（发送和草稿也会写入 sms 表） */
    static const char sql_full_cc[] =
        "SELECT id,Number,Tag,Content,Tp_Dcs,Year,Month,Day,Hour,Minute,Second,"
        "Cc_Total,Cc_Seq,Cc_Content "
        "FROM sms WHERE id > ?1 AND ind != '1' "
        "AND IFNULL(Tag,'') NOT IN ('2','3','4') ORDER BY id ASC LIMIT ?2";
    static const char sql_full[] =
        "SELECT id,Number,Tag,Content,Tp_Dcs,Year,Month,Day,Hour,Minute,Second "
        "FROM sms WHERE id > ?1 AND ind != '1' "
        "AND IFNULL(Tag,'') NOT IN ('2','3','4') ORDER BY id ASC LIMIT ?2";
    static const char sql_simple[] =
        "SELECT id,Number,Content FROM sms WHERE id > ?1 "
        "ORDER BY id ASC LIMIT ?2";
    sqlite3_stmt *prepared = NULL;

    *stmt = NULL;
    *has_meta = 1;
    *has_cc = 0;
    if (sqlite3_prepare_v2(handle, sql_full_cc, -1, &prepared, NULL) ==
            SQLITE_OK && prepared) {
        *stmt = prepared;
        *has_cc = 1;
    } else {
        if (prepared)
            sqlite3_finalize(prepared);
        prepared = NULL;
        if (sqlite3_prepare_v2(handle, sql_full, -1, &prepared, NULL) ==
                SQLITE_OK && prepared) {
            *stmt = prepared;
        } else {
            if (prepared)
                sqlite3_finalize(prepared);
            prepared = NULL;
            *has_meta = 0;
            if (sqlite3_prepare_v2(handle, sql_simple, -1, &prepared, NULL) !=
                    SQLITE_OK || !prepared) {
                if (prepared)
                    sqlite3_finalize(prepared);
                return -1;
            }
            *stmt = prepared;
        }
    }
    sqlite3_bind_int64(*stmt, 1, after_id);
    sqlite3_bind_int(*stmt, 2, limit > 0 ? limit : 20);
    return 0;
}

#define SW_CC_PARTS_MAX 16

/* 把 "1;2;3" 解析成序号数组，返回个数；非法返回 0 */
static int parse_cc_seq(const char *text, int total, int *seqs, int max) {
    int count = 0;
    const char *p = text;

    if (!text)
        return 0;
    while (*p) {
        char *end = NULL;
        long v;

        while (*p == ' ' || *p == '\t' || *p == ';')
            p++;
        if (!*p)
            break;
        v = strtol(p, &end, 10);
        if (end == p || v < 1 || v > total || count >= max)
            return 0;
        seqs[count++] = (int)v;
        p = end;
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p && *p != ';')
            return 0;
    }
    return count;
}

/* 按 ';' 切分 Cc_Content，只记录每段偏移和长度（不复制） */
static int split_cc_content(const char *text, int *offs, int *lens, int max) {
    int count = 0;
    const char *p = text;

    if (!text)
        return 0;
    for (;;) {
        const char *sep = strchr(p, ';');
        size_t n = sep ? (size_t)(sep - p) : strlen(p);

        if (count >= max)
            return 0;
        offs[count] = (int)(p - text);
        lens[count] = (int)n;
        count++;
        if (!sep)
            break;
        p = sep + 1;
    }
    return count;
}

static void fill_row(sqlite3_stmt *stmt, int has_meta, int has_cc,
                     sw_sms_t *out) {
    memset(out, 0, sizeof(*out));
    out->id = sqlite3_column_int64(stmt, 0);
    copy_column_text(stmt, 1, out->number, sizeof(out->number));
    if (has_meta) {
        char year[8] = "", month[8] = "", day[8] = "";
        char hour[8] = "", minute[8] = "", second[8] = "";
        char dcs[8] = "";

        copy_column_text(stmt, 5, year, sizeof(year));
        copy_column_text(stmt, 6, month, sizeof(month));
        copy_column_text(stmt, 7, day, sizeof(day));
        copy_column_text(stmt, 8, hour, sizeof(hour));
        copy_column_text(stmt, 9, minute, sizeof(minute));
        copy_column_text(stmt, 10, second, sizeof(second));
        if (year[0]) {
            int y = atoi(year);
            if (y > 0 && y < 100)
                y += 2000;
            if (y > 1970) {
                snprintf(out->date, sizeof(out->date),
                         "%04d-%02d-%02d %02d:%02d:%02d",
                         y, atoi(month), atoi(day),
                         atoi(hour), atoi(minute), atoi(second));
            }
        }
        copy_column_text(stmt, 3, out->content, sizeof(out->content));
        copy_column_text(stmt, 4, dcs, sizeof(dcs));
        if (dcs[0] == '2' && is_ucs2_hex(out->content)) {
            char decoded[SW_SMS_CONTENT_MAX];

            ucs2_hex_to_utf8(out->content, decoded, sizeof(decoded));
            if (decoded[0])
                snprintf(out->content, sizeof(out->content), "%s", decoded);
        }
        /* 长短信：Content 在拼装期间可能只有刚收到的一段，
         * Cc_Content/Cc_Seq/Cc_Total 才是完整的分段原始数据。 */
        if (has_cc) {
            int total = sqlite3_column_int(stmt, 11);

            if (total > 1) {
                char ccbuf[SW_SMS_CONTENT_MAX];
                char hexbuf[SW_SMS_CONTENT_MAX];
                char seqbuf[64];
                int offs[SW_CC_PARTS_MAX], lens[SW_CC_PARTS_MAX];
                int seqs[SW_CC_PARTS_MAX];
                int seen[SW_CC_PARTS_MAX + 1];
                int content_parts, seq_parts, i, k, ok = 0;
                size_t used = 0;

                copy_column_text(stmt, 13, ccbuf, sizeof(ccbuf));
                copy_column_text(stmt, 12, seqbuf, sizeof(seqbuf));
                content_parts =
                    split_cc_content(ccbuf, offs, lens, SW_CC_PARTS_MAX);
                seq_parts =
                    parse_cc_seq(seqbuf, total, seqs, SW_CC_PARTS_MAX);
                if (total <= SW_CC_PARTS_MAX && content_parts == total &&
                    seq_parts == total) {
                    memset(seen, 0, sizeof(seen));
                    ok = 1;
                    for (i = 0; i < total; i++) {
                        if (lens[i] <= 0 || seen[seqs[i]]) {
                            ok = 0;
                            break;
                        }
                        seen[seqs[i]] = 1;
                    }
                }
                if (ok) {
                    out->content[0] = 0;
                    for (k = 1; k <= total && ok; k++) {
                        int idx = -1;
                        size_t n;

                        for (i = 0; i < total; i++) {
                            if (seqs[i] == k) {
                                idx = i;
                                break;
                            }
                        }
                        if (idx < 0) {
                            ok = 0;
                            break;
                        }
                        n = (size_t)lens[idx];
                        if (dcs[0] == '2' &&
                            is_ucs2_hex_n(ccbuf + offs[idx], n)) {
                            if (n >= sizeof(hexbuf)) {
                                ok = 0;
                                break;
                            }
                            memcpy(hexbuf, ccbuf + offs[idx], n);
                            hexbuf[n] = 0;
                            ucs2_hex_to_utf8(hexbuf, out->content + used,
                                             sizeof(out->content) - used);
                        } else {
                            if (used + n >= sizeof(out->content)) {
                                ok = 0;
                                break;
                            }
                            memcpy(out->content + used, ccbuf + offs[idx], n);
                            out->content[used + n] = 0;
                        }
                        used = strlen(out->content);
                    }
                }
                if (!ok) {
                    /* 分段没齐：保留 Content 当前值，等后续分段到达 */
                    out->incomplete = 1;
                    out->parts_have = (unsigned char)(
                        content_parts > 0 && content_parts <= 255 ?
                        content_parts : 0);
                    out->parts_total =
                        (unsigned char)(total > 255 ? 255 : total);
                }
            }
        }
    } else {
        copy_column_text(stmt, 2, out->content, sizeof(out->content));
    }
}

int sw_smsdb_fetch(sw_smsdb_t *db, const char *path, long long after_id,
                   int limit, sw_sms_t *out, int max) {
    sqlite3 *handle = NULL;
    sqlite3_stmt *stmt = NULL;
    int has_meta = 0;
    int has_cc = 0;
    int count = 0;
    int rc = SQLITE_DONE;

    if (!db || !out || max <= 0)
        return -1;
    if (open_database(db, path, &handle) < 0)
        return -1;
    if (prepare_fetch(handle, after_id, limit, &stmt, &has_meta, &has_cc) < 0) {
        set_error(db, "短信表结构不匹配（缺少 id/Number/Content 字段）");
        sqlite3_close(handle);
        return -1;
    }

    while (count < max) {
        rc = sqlite3_step(stmt);
        if (rc != SQLITE_ROW)
            break;
        fill_row(stmt, has_meta, has_cc, &out[count]);
        count++;
    }
    if (rc != SQLITE_DONE && rc != SQLITE_ROW)
        set_error(db, "读取短信记录失败");
    sqlite3_finalize(stmt);
    sqlite3_close(handle);
    return count;
}

/* 按 ID 读取单条短信；返回 1 找到、0 不存在、-1 出错 */
int sw_smsdb_get(sw_smsdb_t *db, const char *path, long long id,
                 sw_sms_t *out) {
    static const char sql_full_cc[] =
        "SELECT id,Number,Tag,Content,Tp_Dcs,Year,Month,Day,Hour,Minute,Second,"
        "Cc_Total,Cc_Seq,Cc_Content FROM sms WHERE id = ?1";
    static const char sql_full[] =
        "SELECT id,Number,Tag,Content,Tp_Dcs,Year,Month,Day,Hour,Minute,Second "
        "FROM sms WHERE id = ?1";
    static const char sql_simple[] =
        "SELECT id,Number,Content FROM sms WHERE id = ?1";
    sqlite3 *handle = NULL;
    sqlite3_stmt *stmt = NULL;
    int has_meta = 1;
    int has_cc = 0;
    int rc;

    if (!db || !out)
        return -1;
    memset(out, 0, sizeof(*out));
    if (open_database(db, path, &handle) < 0)
        return -1;
    if (sqlite3_prepare_v2(handle, sql_full_cc, -1, &stmt, NULL) == SQLITE_OK &&
        stmt) {
        has_cc = 1;
    } else {
        if (stmt)
            sqlite3_finalize(stmt);
        stmt = NULL;
        if (sqlite3_prepare_v2(handle, sql_full, -1, &stmt, NULL) !=
                SQLITE_OK || !stmt) {
            if (stmt)
                sqlite3_finalize(stmt);
            stmt = NULL;
            has_meta = 0;
            if (sqlite3_prepare_v2(handle, sql_simple, -1, &stmt, NULL) !=
                    SQLITE_OK || !stmt) {
                if (stmt)
                    sqlite3_finalize(stmt);
                sqlite3_close(handle);
                return -1;
            }
        }
    }
    sqlite3_bind_int64(stmt, 1, id);
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW)
        fill_row(stmt, has_meta, has_cc, out);
    sqlite3_finalize(stmt);
    sqlite3_close(handle);
    if (rc == SQLITE_ROW)
        return 1;
    if (rc == SQLITE_DONE)
        return 0;
    return -1;
}

/*
 * 栈式淘汰：只保留最新 keep 条，并且只删除已经转发过的记录（id<=last_id），
 * 避免把还没推送的新短信删掉。
 */
int sw_smsdb_prune(sw_smsdb_t *db, const char *path, long long last_id,
                   int keep, int *deleted_out) {
    static const char sql[] =
        "DELETE FROM sms WHERE id <= ?1 AND id < "
        "(SELECT id FROM sms ORDER BY id DESC LIMIT 1 OFFSET ?2)";
    sqlite3 *handle = NULL;
    sqlite3_stmt *stmt = NULL;
    int rc;
    int deleted = 0;

    if (deleted_out)
        *deleted_out = 0;
    if (!db || keep <= 0)
        return 0;
    if (open_database_flags(db, path, SQLITE_OPEN_READWRITE, &handle) < 0)
        return -1;
    if (sqlite3_prepare_v2(handle, sql, -1, &stmt, NULL) != SQLITE_OK ||
        !stmt) {
        set_error(db, "清理旧短信失败：无法执行删除");
        sqlite3_close(handle);
        return -1;
    }
    sqlite3_bind_int64(stmt, 1, last_id);
    sqlite3_bind_int(stmt, 2, keep - 1);
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) {
        deleted = sqlite3_changes(handle);
    } else {
        set_error(db, "清理旧短信失败（数据库只读或被占用）");
    }
    sqlite3_finalize(stmt);
    sqlite3_close(handle);
    if (rc != SQLITE_DONE)
        return -1;
    if (deleted_out)
        *deleted_out = deleted;
    return 0;
}
