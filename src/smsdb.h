#ifndef SMSWEBHOOK_SMSDB_H
#define SMSWEBHOOK_SMSDB_H

#include <stddef.h>

#define SW_SMS_NUMBER_MAX 40
#define SW_SMS_DATE_MAX 40
#define SW_SMS_CONTENT_MAX 2048

typedef struct {
    long long id;
    char number[SW_SMS_NUMBER_MAX];
    char date[SW_SMS_DATE_MAX];
    char content[SW_SMS_CONTENT_MAX];
    /* 长短信分段状态：incomplete=1 表示 Cc_Content 里分段未收全，
     * 此时 content 仍是 sms.Content 当前值（可能只有一段）。 */
    unsigned char incomplete;
    unsigned char parts_have;
    unsigned char parts_total;
} sw_sms_t;

typedef struct sw_smsdb sw_smsdb_t;

sw_smsdb_t *sw_smsdb_create(void);
void sw_smsdb_destroy(sw_smsdb_t *db);
int sw_smsdb_ready(const sw_smsdb_t *db);
const char *sw_smsdb_error(const sw_smsdb_t *db);
long long sw_smsdb_max_id(sw_smsdb_t *db, const char *path);
int sw_smsdb_fetch(sw_smsdb_t *db, const char *path, long long after_id,
                   int limit, sw_sms_t *out, int max);

/* 按 ID 读取单条短信；返回 1 找到、0 不存在、-1 出错。 */
int sw_smsdb_get(sw_smsdb_t *db, const char *path, long long id,
                 sw_sms_t *out);

/* 只保留最新 keep 条已转发短信，返回删除条数；keep<=0 表示不清理。 */
int sw_smsdb_prune(sw_smsdb_t *db, const char *path, long long last_id,
                   int keep, int *deleted_out);

#endif
