#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "config.h"
#include "httpd.h"
#include "mail.h"
#include "smsdb.h"
#include "webhook.h"
#include "webui.h"

#ifndef SW_LOG_PATH
#define SW_LOG_PATH "/tmp/smswebhook.log"
#endif
#ifndef SW_PID_PATH
#define SW_PID_PATH "/tmp/smswebhook.pid"
#endif
#ifndef SW_DAEMON_PID_PATH
#define SW_DAEMON_PID_PATH "/tmp/smswebhook.daemon.pid"
#endif
#define SW_LOG_LINES 200
#define SW_LOG_LINE_MAX 320
#define SW_LOG_MAX (256 * 1024)
#define SW_LOG_KEEP (128 * 1024)
#define SW_HIST_MAX 20
#define SW_FETCH_LIMIT 20
#define SW_MSG_MAX 4096
/* 长短信分段等待上限：超过仍未收全则按当前内容转发 */
#ifndef SW_INCOMPLETE_TIMEOUT_SEC
#define SW_INCOMPLETE_TIMEOUT_SEC 120
#endif

static volatile int g_stop = 0;
static sw_config_t g_cfg;
static const char *g_conf_path = SW_DEFAULT_CONF;
static pthread_mutex_t g_cfg_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_push_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
static sw_smsdb_t *g_db = NULL;
static time_t g_started = 0;
static long long g_started_mono = 0;

/* 单调时钟（秒）：设备联网后 NTP 会跳变墙钟，运行时长必须用它算 */
static long long mono_sec(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (long long)ts.tv_sec;
}

static pthread_mutex_t g_state_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_last_check[32];
static char g_last_push[32];
static char g_last_error[256];
static unsigned long g_pushed = 0;
static unsigned long g_failed = 0;
static unsigned long g_pruned = 0;
static long long g_db_max_id = -1;
static sw_sms_t g_hist[SW_HIST_MAX];
static int g_hist_count = 0;
static int g_hist_pos = 0;

static char g_log_lines[SW_LOG_LINES][SW_LOG_LINE_MAX];
static int g_log_count = 0;
static int g_log_pos = 0;

static void copy_str(char *dst, size_t dstsz, const char *src) {
    size_t len;

    if (!dstsz)
        return;
    if (!src)
        src = "";
    len = strlen(src);
    if (len >= dstsz)
        len = dstsz - 1;
    memcpy(dst, src, len);
    dst[len] = 0;
}

static void fmt_time(time_t t, char *out, size_t outsz) {
    struct tm tmv;
    struct tm *tmp = localtime_r(&t, &tmv);
    if (!tmp) {
        snprintf(out, outsz, "-");
        return;
    }
    strftime(out, outsz, "%Y-%m-%d %H:%M:%S", tmp);
}

static void log_append(const char *line) {
    pthread_mutex_lock(&g_state_lock);
    snprintf(g_log_lines[g_log_pos], SW_LOG_LINE_MAX, "%s", line);
    g_log_pos = (g_log_pos + 1) % SW_LOG_LINES;
    if (g_log_count < SW_LOG_LINES)
        g_log_count++;
    pthread_mutex_unlock(&g_state_lock);
}

/* 日志文件超过 256KB 时丢弃最早内容，只保留最近 128KB，并从整行开始 */
static void log_rotate_if_needed(size_t extra) {
    static char keepbuf[SW_LOG_KEEP + 1];
    struct stat st;
    char *nl;
    ssize_t n;
    off_t start;
    size_t keep;
    int fd;

    if (stat(SW_LOG_PATH, &st) != 0)
        return;
    if ((size_t)st.st_size + extra <= SW_LOG_MAX)
        return;
    fd = open(SW_LOG_PATH, O_RDONLY);
    if (fd < 0)
        return;
    start = (off_t)st.st_size - (off_t)SW_LOG_KEEP;
    if (start < 0)
        start = 0;
    if (lseek(fd, start, SEEK_SET) < 0) {
        close(fd);
        return;
    }
    n = read(fd, keepbuf, SW_LOG_KEEP);
    close(fd);
    if (n <= 0)
        return;
    keepbuf[n] = 0;
    if (start > 0) {
        nl = memchr(keepbuf, '\n', (size_t)n);
        if (nl) {
            size_t skip = (size_t)(nl - keepbuf) + 1;
            memmove(keepbuf, keepbuf + skip, (size_t)n - skip);
            n = (ssize_t)((size_t)n - skip);
        }
    }
    keep = (size_t)n;
    fd = open(SW_LOG_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return;
    if (keep > 0)
        (void)write(fd, keepbuf, keep);
    close(fd);
}

static void sw_log(const char *fmt, ...) {
    char text[280];
    char line[SW_LOG_LINE_MAX];
    char ts[24];
    va_list ap;
    int fd;
    ssize_t ignored;

    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    fmt_time(time(NULL), ts, sizeof(ts));
    snprintf(line, sizeof(line), "%s %s", ts, text);
    log_append(line);
    /* 直接用 write(2)：简化版动态链接设备 libc 时 stderr 指针绑定不可靠，fprintf 会空指针崩溃 */
    ignored = write(2, line, strlen(line));
    ignored = write(2, "\n", 1);
    pthread_mutex_lock(&g_log_lock);
    log_rotate_if_needed(strlen(line) + 1);
    fd = open(SW_LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) {
        ignored = write(fd, line, strlen(line));
        ignored = write(fd, "\n", 1);
        (void)ignored;
        close(fd);
    }
    pthread_mutex_unlock(&g_log_lock);
}

static void config_snapshot(sw_config_t *out) {
    pthread_mutex_lock(&g_cfg_lock);
    *out = g_cfg;
    pthread_mutex_unlock(&g_cfg_lock);
}

static void config_store(const sw_config_t *in) {
    pthread_mutex_lock(&g_cfg_lock);
    g_cfg = *in;
    pthread_mutex_unlock(&g_cfg_lock);
}

static void history_add(const sw_sms_t *sms) {
    pthread_mutex_lock(&g_state_lock);
    g_hist[g_hist_pos] = *sms;
    g_hist_pos = (g_hist_pos + 1) % SW_HIST_MAX;
    if (g_hist_count < SW_HIST_MAX)
        g_hist_count++;
    pthread_mutex_unlock(&g_state_lock);
}

static void mark_pushed(const sw_sms_t *sms, int *pushed_counter) {
    char now_text[32];

    if (pushed_counter)
        (*pushed_counter)++;
    history_add(sms);
    fmt_time(time(NULL), now_text, sizeof(now_text));
    pthread_mutex_lock(&g_state_lock);
    g_pushed++;
    snprintf(g_last_push, sizeof(g_last_push), "%s", now_text);
    pthread_mutex_unlock(&g_state_lock);
}

static void json_escape_to(char *out, size_t outsz, const char *in) {
    size_t used = 0;

    if (!outsz)
        return;
    if (!in)
        in = "";
    while (*in && used + 1 < outsz) {
        unsigned char c = (unsigned char)*in++;
        if (c == '"' || c == '\\') {
            if (used + 2 >= outsz)
                break;
            out[used++] = '\\';
            out[used++] = (char)c;
        } else if (c == '\n') {
            if (used + 2 >= outsz)
                break;
            out[used++] = '\\';
            out[used++] = 'n';
        } else if (c == '\r' || c < 0x20) {
            continue;
        } else {
            out[used++] = (char)c;
        }
    }
    out[used] = 0;
}

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
} strbuf_t;

static void sb_init(strbuf_t *sb, char *buf, size_t cap) {
    sb->buf = buf;
    sb->cap = cap;
    sb->len = 0;
    if (cap)
        buf[0] = 0;
}

static void sb_addf(strbuf_t *sb, const char *fmt, ...) {
    va_list ap;
    int n;

    if (!sb->cap || sb->len + 1 >= sb->cap)
        return;
    va_start(ap, fmt);
    n = vsnprintf(sb->buf + sb->len, sb->cap - sb->len, fmt, ap);
    va_end(ap);
    if (n > 0)
        sb->len += (size_t)n;
    if (sb->len >= sb->cap)
        sb->len = sb->cap - 1;
}

static void sb_add_json_string(strbuf_t *sb, const char *text) {
    char escaped[6144];
    json_escape_to(escaped, sizeof(escaped), text);
    sb_addf(sb, "\"%s\"", escaped);
}

/* 组装最终推送文本：前缀 + 正文 + 后缀 */
static void build_message(const sw_config_t *cfg, const char *body,
                          char *out, size_t outsz) {
    size_t used;

    if (!outsz)
        return;
    out[0] = 0;
    if (strlen(body) >= outsz)
        return;
    strcpy(out, body);
    used = strlen(out);
    if (cfg->tailtxt[0] && used + 2 + strlen(cfg->tailtxt) < outsz) {
        out[used++] = '\n';
        strcpy(out + used, cfg->tailtxt);
    }
}

static void replace_all(char *buf, size_t bufsz, const char *token,
                        const char *value) {
    size_t tl = strlen(token);
    size_t vl = strlen(value);
    char *p;

    if (!tl)
        return;
    while ((p = strstr(buf, token)) != NULL) {
        size_t rest = strlen(p + tl);
        if ((size_t)(p - buf) + vl + rest + 1 > bufsz)
            break;
        memmove(p + vl, p + tl, rest + 1);
        if (vl)
            memcpy(p, value, vl);
    }
}

static void render_subject(const char *tpl, const char *sender,
                           const char *stamp, const char *content,
                           char *out, size_t outsz) {
    if (!outsz)
        return;
    snprintf(out, outsz, "%s",
             tpl && tpl[0] ? tpl : "新短信提醒 - {{sender}}");
    replace_all(out, outsz, "{{sender}}",
                sender && sender[0] ? sender : "未知");
    replace_all(out, outsz, "{{timestamp}}",
                stamp && stamp[0] ? stamp : "未知");
    replace_all(out, outsz, "{{content}}", content ? content : "");
}

/* 单条短信重试上限：首次推送不计，失败后最多再重试 3 次 */
#define SW_PUSH_RETRY_MAX 3
/* 失败重试的固定间隔（秒），与轮询间隔无关 */
#define SW_RETRY_INTERVAL_SEC 10
/* 待重试队列上限 */
#define SW_PENDING_MAX 20
/* 已成功目标的位图：bit0-3 对应平台 1-4，bit4 为邮件 */
#define SW_MAIL_BIT 0x10u

typedef struct {
    long long id;
    unsigned done;
    int retries;
    int recorded;
    time_t next_try;
} sw_pending_t;

static sw_pending_t g_pending[SW_PENDING_MAX];
static volatile int g_pending_count = 0;

/* 长短信待补齐队列：分段未收全时不阻塞后续短信，按 ID 单独复查 */
#define SW_INCOMPLETE_MAX 20

typedef struct {
    long long id;
    long long since;
    unsigned char parts_have;
    unsigned char parts_total;
} sw_incomplete_t;

static sw_incomplete_t g_incomplete[SW_INCOMPLETE_MAX];
static volatile int g_incomplete_count = 0;

static int incomplete_find(long long id) {
    int i;

    for (i = 0; i < g_incomplete_count; i++) {
        if (g_incomplete[i].id == id)
            return i;
    }
    return -1;
}

/* 返回 1 表示新加入，0 表示已在队列中 */
static int incomplete_add(const sw_sms_t *sms) {
    sw_incomplete_t *p;
    int idx = incomplete_find(sms->id);

    if (idx >= 0)
        return 0;
    if (g_incomplete_count >= SW_INCOMPLETE_MAX) {
        memmove(&g_incomplete[0], &g_incomplete[1],
                sizeof(g_incomplete[0]) * (SW_INCOMPLETE_MAX - 1));
        g_incomplete_count = SW_INCOMPLETE_MAX - 1;
    }
    p = &g_incomplete[g_incomplete_count++];
    p->id = sms->id;
    p->since = mono_sec();
    p->parts_have = sms->parts_have;
    p->parts_total = sms->parts_total;
    return 1;
}

static void incomplete_remove(int idx) {
    if (idx < 0 || idx >= g_incomplete_count)
        return;
    memmove(&g_incomplete[idx], &g_incomplete[idx + 1],
            sizeof(g_incomplete[0]) * (g_incomplete_count - idx - 1));
    g_incomplete_count--;
}

static void incomplete_clear(void) {
    g_incomplete_count = 0;
}

/* 队列项处理完且没有更早的待补齐项时推进转发进度，避免主循环重复推送 */
static void incomplete_commit_progress(sw_config_t *cfg,
                                       const sw_incomplete_t *p, int idx) {
    int k;

    for (k = 0; k < g_incomplete_count; k++) {
        if (k != idx && g_incomplete[k].id < p->id)
            return;
    }
    if (p->id > cfg->last_id) {
        cfg->last_id = p->id;
        config_store(cfg);
        sw_config_save(cfg, g_conf_path);
    }
}

static int pending_find(long long id) {
    int i;

    for (i = 0; i < g_pending_count; i++) {
        if (g_pending[i].id == id)
            return i;
    }
    return -1;
}

static void pending_add(long long id, unsigned done, int recorded) {
    sw_pending_t *p;

    if (pending_find(id) >= 0)
        return;
    if (g_pending_count >= SW_PENDING_MAX) {
        /* 队列满时丢弃最旧的，避免无限增长 */
        memmove(&g_pending[0], &g_pending[1],
                sizeof(g_pending[0]) * (SW_PENDING_MAX - 1));
        g_pending_count = SW_PENDING_MAX - 1;
    }
    p = &g_pending[g_pending_count++];
    p->id = id;
    p->done = done;
    p->retries = 0;
    p->recorded = recorded;
    p->next_try = time(NULL) + SW_RETRY_INTERVAL_SEC;
}

static void pending_remove(int idx) {
    if (idx < 0 || idx >= g_pending_count)
        return;
    memmove(&g_pending[idx], &g_pending[idx + 1],
            sizeof(g_pending[0]) * (g_pending_count - idx - 1));
    g_pending_count--;
}

/* 是否有到期的待重试短信（下次重试时间在固定间隔之后） */
static int pending_due(void) {
    time_t now = time(NULL);
    int i;
    int due = 0;

    pthread_mutex_lock(&g_push_lock);
    for (i = 0; i < g_pending_count; i++) {
        if (g_pending[i].next_try <= now) {
            due = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_push_lock);
    return due;
}

static int push_all(const sw_config_t *cfg, const char *text,
                    const char *sender, const char *stamp,
                    const char *content, int web_only,
                    unsigned *done_mask,
                    int *sent_out, int *failed_out,
                    char *err, size_t errsz) {
    int sent = 0;
    int failed = 0;
    int any_enabled = 0;
    int unconfigured = 0;
    unsigned done = done_mask ? *done_mask : 0;
    int i;

    if (err && errsz)
        err[0] = 0;
    for (i = 0; i < SW_MAX_TARGETS; i++) {
        const sw_target_t *target = &cfg->targets[i];
        char final_text[SW_MSG_MAX];
        char message[256];

        if (!target->enabled)
            continue;
        any_enabled = 1;
        if (done & (1u << i))
            continue;   /* 之前已推送成功的目标不再重复发送 */
        if (!target->webhook[0] &&
            !(strcmp(target->platform, "telegram") == 0 && target->token[0])) {
            unconfigured++;
            continue;
        }
        build_message(cfg, text, final_text, sizeof(final_text));
        if (sw_webhook_send(target->webhook, target->platform, final_text,
                            target->secret, target->token, target->chat_id,
                            target->ctype, target->body,
                            target->verify ? target->vkey : NULL,
                            target->verify ? target->vval : NULL,
                            message, sizeof(message)) == 0) {
            sent++;
            done |= 1u << i;
            sw_log("[PUSH][%s] %s 推送成功", target->name,
                   sw_platform_label(target->platform));
        } else {
            failed++;
            snprintf(err, errsz, "%s: %s", target->name,
                     message[0] ? message : "发送失败");
            sw_log("[PUSH][%s] %s 推送失败: %s", target->name,
                   sw_platform_label(target->platform),
                   message[0] ? message : "发送失败");
        }
    }
    if (!web_only && cfg->mail_enabled) {
        any_enabled = 1;
        if (!(done & SW_MAIL_BIT)) {
            if (cfg->mail_host[0] && cfg->mail_from[0] && cfg->mail_to[0]) {
                char subject[256];
                char message[256];

                render_subject(cfg->mail_subject, sender, stamp, content,
                               subject, sizeof(subject));
                if (sw_mail_send(cfg->mail_host, cfg->mail_port,
                                 cfg->mail_security, cfg->mail_from,
                                 cfg->mail_password, cfg->mail_from,
                                 cfg->mail_from_name, cfg->mail_to,
                                 subject, text, message,
                                 sizeof(message)) == 0) {
                    sent++;
                    done |= SW_MAIL_BIT;
                    sw_log("[PUSH][邮件] 发送成功");
                } else {
                    failed++;
                    snprintf(err, errsz, "邮件: %s",
                             message[0] ? message : "发送失败");
                    sw_log("[PUSH][邮件] 发送失败: %s",
                           message[0] ? message : "发送失败");
                }
            } else {
                unconfigured++;
                sw_log("[PUSH][邮件] 已启用但配置不完整，已跳过");
            }
        }
    }
    if (done_mask)
        *done_mask = done;
    if (sent_out)
        *sent_out = sent;
    if (failed_out)
        *failed_out = failed;
    if (!any_enabled) {
        snprintf(err, errsz, web_only
                 ? "未启用 Webhook 推送，请先在 Webhook 推送卡片启用"
                 : "未启用任何推送方式，请先启用 Webhook 或邮件推送");
        return -1;
    }
    if (sent == 0 && failed == 0 && unconfigured > 0) {
        snprintf(err, errsz, web_only
                 ? "已启用 Webhook 推送，但尚未填写完整配置"
                 : "已启用推送方式，但尚未填写完整配置");
        return -1;
    }
    return failed ? -1 : 0;
}

static void build_sms_text(const sw_config_t *cfg, const sw_sms_t *sms,
                           char *out, size_t outsz) {
    char body[SW_MSG_MAX];
    char phone[96];
    int n;

    /* 未设置设备手机号时整行省略，避免推送里出现“手机号:未设置” */
    if (cfg->msisdn[0])
        snprintf(phone, sizeof(phone), "\n手机号:%s", cfg->msisdn);
    else
        phone[0] = 0;
    n = snprintf(body, sizeof(body),
                 "%s\n发件人:%s\n时间:%s%s%s%s",
                 sms->content,
                 sms->number[0] ? sms->number : "未知",
                 sms->date[0] ? sms->date : "未知",
                 phone,
                 cfg->headtxt[0] ? "\n" : "",
                 cfg->headtxt);
    if (n < 0 || n >= (int)sizeof(body)) {
        snprintf(out, outsz, "短信内容过长，已截断\n发件人:%s",
                 sms->number[0] ? sms->number : "未知");
        return;
    }
    build_message(cfg, body, out, outsz);
}

/* 仅转换 ASCII 大写字母：简化版动态链接设备 libc 时 ctype 表不可用 */
static unsigned char ascii_lower(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ? (unsigned char)(c + ('a' - 'A')) : c;
}

/* 忽略大小写的子串查找，中文按字节比较不受影响 */
static int ci_contains(const char *hay, const char *needle) {
    size_t n = strlen(needle);
    const char *p;

    if (!n)
        return 1;
    for (p = hay; *p; p++) {
        size_t i;

        for (i = 0; i < n; i++) {
            unsigned char a = (unsigned char)p[i];
            unsigned char b = (unsigned char)needle[i];

            if (!a)
                break;
            if (ascii_lower(a) != ascii_lower(b))
                break;
        }
        if (i == n)
            return 1;
    }
    return 0;
}

static char *trim_inplace(char *s) {
    char *end;

    while (*s == ' ' || *s == '\t')
        s++;
    end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t'))
        *--end = 0;
    return s;
}

/* 关键词过滤：英文逗号分组，组间“或”；组内 + 表示必须同时包含。
   留空则全部放行。 */
static int sms_filter_match(const char *text, const char *filter) {
    const char *p = filter;
    int has_rule = 0;

    if (!filter || !filter[0] || !text)
        return 1;
    while (*p) {
        char group[256];
        size_t glen = 0;
        char *q;
        char *term;
        int terms = 0;
        int ok = 1;

        while (*p && *p != ',') {
            if (glen + 1 < sizeof(group))
                group[glen++] = *p;
            p++;
        }
        group[glen] = 0;
        if (*p == ',')
            p++;

        term = group;
        q = group;
        for (;;) {
            int end = (*q == 0);

            if (*q == '+' || end) {
                char save = *q;

                *q = 0;
                term = trim_inplace(term);
                if (*term) {
                    terms++;
                    if (!ci_contains(text, term))
                        ok = 0;
                }
                if (end)
                    break;
                *q = save;
                q++;
                term = q;
            } else {
                q++;
            }
        }
        if (terms > 0) {
            has_rule = 1;
            if (ok)
                return 1;
        }
    }
    return has_rule ? 0 : 1;
}

static int do_check(int *pushed_out, char *err, size_t errsz) {
    sw_config_t cfg;
    sw_sms_t items[SW_FETCH_LIMIT];
    int count;
    int i;
    int pushed = 0;
    long long last_success = -1;
    char now_text[32];
    int rc = 0;

    if (pushed_out)
        *pushed_out = 0;
    if (err && errsz)
        err[0] = 0;

    pthread_mutex_lock(&g_push_lock);
    config_snapshot(&cfg);

    if (!sw_smsdb_ready(g_db)) {
        snprintf(err, errsz, "%s", sw_smsdb_error(g_db));
        pthread_mutex_lock(&g_state_lock);
        snprintf(g_last_error, sizeof(g_last_error), "%s", err);
        pthread_mutex_unlock(&g_state_lock);
        pthread_mutex_unlock(&g_push_lock);
        return -1;
    }

    fmt_time(time(NULL), now_text, sizeof(now_text));
    pthread_mutex_lock(&g_state_lock);
    snprintf(g_last_check, sizeof(g_last_check), "%s", now_text);
    pthread_mutex_unlock(&g_state_lock);

    /* 短信库被清空/重建后 ID 会从头计数，若仍用旧进度会永久漏转新短信 */
    {
        long long cur_max = sw_smsdb_max_id(g_db, cfg.sms_db);

        /* 每轮都刷新短信库最大 ID，供页面状态展示 */
        if (cur_max >= 0) {
            pthread_mutex_lock(&g_state_lock);
            g_db_max_id = cur_max;
            pthread_mutex_unlock(&g_state_lock);
            if (cfg.last_id > cur_max) {
                cfg.last_id = 0;
                incomplete_clear();
                config_store(&cfg);
                sw_config_save(&cfg, g_conf_path);
                sw_log("[CHECK] 检测到短信库已重建（最大 ID=%lld），已重置转发进度",
                       cur_max);
            }
        }
    }

    /* 仅首次运行跳过历史短信；之后即使短信库被清空也不再跳过 */
    if (cfg.last_id <= 0 && cfg.baseline && !cfg.baseline_done) {
        long long max_id = sw_smsdb_max_id(g_db, cfg.sms_db);
        cfg.baseline_done = 1;
        if (max_id > 0) {
            cfg.last_id = max_id;
            sw_log("[CHECK] 首次运行按设置跳过历史短信，基线 ID=%lld", max_id);
        } else {
            sw_log("[CHECK] 首次运行短信库为空，后续新短信将正常转发");
        }
        config_store(&cfg);
        sw_config_save(&cfg, g_conf_path);
        if (max_id > 0) {
            pthread_mutex_lock(&g_state_lock);
            g_db_max_id = max_id;
            pthread_mutex_unlock(&g_state_lock);
        }
    }

    count = sw_smsdb_fetch(g_db, cfg.sms_db, cfg.last_id, SW_FETCH_LIMIT,
                           items, SW_FETCH_LIMIT);
    if (count < 0) {
        snprintf(err, errsz, "%s", sw_smsdb_error(g_db));
        sw_log("[CHECK] 读取短信库失败: %s", err);
        pthread_mutex_lock(&g_state_lock);
        snprintf(g_last_error, sizeof(g_last_error), "%s", err);
        pthread_mutex_unlock(&g_state_lock);
        pthread_mutex_unlock(&g_push_lock);
        return -1;
    }

    pthread_mutex_lock(&g_state_lock);
    g_last_error[0] = 0;
    if (count > 0)
        g_db_max_id = items[count - 1].id;
    pthread_mutex_unlock(&g_state_lock);

    for (i = 0; i < count; i++) {
        char text[SW_MSG_MAX];
        char push_err[256] = "";
        unsigned done = 0;
        int sent = 0;
        int failed = 0;

        /* 长短信分段未收全：放入待补齐队列，先处理后面的短信，避免整批被一条卡住 */
        if (items[i].incomplete) {
            if (incomplete_add(&items[i]))
                sw_log("[CHECK] 短信 ID=%lld 分段未收全（%u/%u），"
                       "已加入待补齐队列，后续短信继续转发",
                       items[i].id, (unsigned)items[i].parts_have,
                       (unsigned)items[i].parts_total);
            continue;
        }
        /* 主循环先读到已补齐的记录：从队列移除，避免队列重复推送 */
        {
            int qi = incomplete_find(items[i].id);

            if (qi >= 0)
                incomplete_remove(qi);
        }

        if (!sms_filter_match(items[i].content, cfg.filter)) {
            sw_log("[FILTER] 短信 ID=%lld 未命中关键词，已跳过",
                   items[i].id);
            last_success = items[i].id;
            continue;
        }
        build_sms_text(&cfg, &items[i], text, sizeof(text));
        if (push_all(&cfg, text, items[i].number, items[i].date,
                     items[i].content, 0, &done, &sent, &failed, push_err,
                     sizeof(push_err)) == 0) {
            mark_pushed(&items[i], &pushed);
            pthread_mutex_lock(&g_state_lock);
            g_last_error[0] = 0;
            pthread_mutex_unlock(&g_state_lock);
            sw_log("[CHECK] 短信 ID=%lld 来自 %s 已转发 %d 个目标",
                   items[i].id,
                   items[i].number[0] ? items[i].number : "未知", sent);
        } else {
            /* 失败短信单独排队重试，不再阻塞后面的新短信 */
            pending_add(items[i].id, done, sent > 0 ? 1 : 0);
            if (sent > 0)
                mark_pushed(&items[i], &pushed);
            snprintf(err, errsz, "%s", push_err);
            pthread_mutex_lock(&g_state_lock);
            snprintf(g_last_error, sizeof(g_last_error), "%s", push_err);
            pthread_mutex_unlock(&g_state_lock);
            sw_log("[CHECK] 短信 ID=%lld 推送失败（%d 个目标成功），"
                   "已排队，%d 秒后重试: %s",
                   items[i].id, sent, SW_RETRY_INTERVAL_SEC, push_err);
            rc = -1;
        }
        /* 无论成功失败都推进进度，避免一条失败拖住后面的短信 */
        last_success = items[i].id;
    }

    if (last_success > cfg.last_id) {
        cfg.last_id = last_success;
        config_store(&cfg);
        sw_config_save(&cfg, g_conf_path);
    }
    if (cfg.keep_sms > 0 && cfg.last_id > 0) {
        static time_t prune_warn_at = 0;
        long long safe_id = cfg.last_id;
        int deleted = 0;
        int j;

        /* 排队待重试或待补齐的短信不能被清理，否则之后读不到内容 */
        for (j = 0; j < g_pending_count; j++) {
            if (g_pending[j].id - 1 < safe_id)
                safe_id = g_pending[j].id - 1;
        }
        for (j = 0; j < g_incomplete_count; j++) {
            if (g_incomplete[j].id - 1 < safe_id)
                safe_id = g_incomplete[j].id - 1;
        }
        if (safe_id > 0 &&
            sw_smsdb_prune(g_db, cfg.sms_db, safe_id, cfg.keep_sms,
                           &deleted) == 0) {
            if (deleted > 0) {
                pthread_mutex_lock(&g_state_lock);
                g_pruned += (unsigned long)deleted;
                pthread_mutex_unlock(&g_state_lock);
                sw_log("[PRUNE] 已清理 %d 条旧短信，保留最新 %d 条", deleted,
                       cfg.keep_sms);
            }
        } else if (time(NULL) - prune_warn_at >= 300) {
            prune_warn_at = time(NULL);
            sw_log("[PRUNE] 清理失败: %s", sw_smsdb_error(g_db));
        }
    }
    pthread_mutex_unlock(&g_push_lock);
    if (pushed_out)
        *pushed_out = pushed;
    return rc;
}

/* 只重试排队中失败的短信；已成功过的目标不会重复推送 */
static void do_retry_pass(void) {
    sw_config_t cfg;
    time_t now = time(NULL);
    int i = 0;

    pthread_mutex_lock(&g_push_lock);
    config_snapshot(&cfg);
    while (i < g_pending_count) {
        sw_pending_t *p = &g_pending[i];
        sw_sms_t sms;
        char text[SW_MSG_MAX];
        char push_err[256] = "";
        unsigned done;
        int sent = 0;
        int failed = 0;

        if (p->next_try > now) {
            i++;
            continue;
        }
        if (sw_smsdb_get(g_db, cfg.sms_db, p->id, &sms) <= 0) {
            sw_log("[RETRY] 短信 ID=%lld 已不在短信库，取消重试", p->id);
            pending_remove(i);
            continue;
        }
        done = p->done;
        build_sms_text(&cfg, &sms, text, sizeof(text));
        if (push_all(&cfg, text, sms.number, sms.date, sms.content, 0,
                     &done, &sent, &failed, push_err,
                     sizeof(push_err)) == 0) {
            if (!p->recorded)
                mark_pushed(&sms, NULL);
            sw_log("[RETRY] 短信 ID=%lld 重试成功", p->id);
            pending_remove(i);
            continue;
        }
        p->done = done;
        if (sent > 0 && !p->recorded) {
            p->recorded = 1;
            mark_pushed(&sms, NULL);
        }
        p->retries++;
        if (p->retries >= SW_PUSH_RETRY_MAX) {
            if (!p->recorded) {
                pthread_mutex_lock(&g_state_lock);
                g_failed++;
                snprintf(g_last_error, sizeof(g_last_error), "%s", push_err);
                pthread_mutex_unlock(&g_state_lock);
            }
            sw_log("[RETRY] 短信 ID=%lld 已重试 %d 次仍失败，放弃: %s",
                   p->id, p->retries, push_err);
            pending_remove(i);
            continue;
        }
        sw_log("[RETRY] 短信 ID=%lld 第 %d/%d 次重试失败，%d 秒后再试: %s",
               p->id, p->retries, SW_PUSH_RETRY_MAX,
               SW_RETRY_INTERVAL_SEC, push_err);
        p->next_try = now + SW_RETRY_INTERVAL_SEC;
        i++;
    }
    pthread_mutex_unlock(&g_push_lock);
}

/* 复查待补齐的长短信：齐了就转发，超过等待上限按当前内容兜底转发 */
static void do_incomplete_pass(void) {
    sw_config_t cfg;
    long long now_mono = mono_sec();
    int i = 0;

    if (g_incomplete_count <= 0)
        return;
    pthread_mutex_lock(&g_push_lock);
    config_snapshot(&cfg);
    while (i < g_incomplete_count) {
        sw_incomplete_t *p = &g_incomplete[i];
        sw_sms_t sms;
        char text[SW_MSG_MAX];
        char push_err[256] = "";
        unsigned done = 0;
        int sent = 0;
        int failed = 0;
        int rc;

        if (!sw_smsdb_ready(g_db)) {
            i++;
            continue;
        }
        rc = sw_smsdb_get(g_db, cfg.sms_db, p->id, &sms);
        if (rc <= 0) {
            sw_log("[CHECK] 短信 ID=%lld 已不在短信库，取消等待", p->id);
            incomplete_remove(i);
            continue;
        }
        if (sms.incomplete) {
            if (now_mono - p->since < SW_INCOMPLETE_TIMEOUT_SEC) {
                i++;
                continue;
            }
            sw_log("[CHECK] 短信 ID=%lld 等待 %d 秒仍未收全（%u/%u），"
                   "按当前内容转发",
                   p->id, SW_INCOMPLETE_TIMEOUT_SEC,
                   (unsigned)sms.parts_have, (unsigned)sms.parts_total);
        } else {
            sw_log("[CHECK] 短信 ID=%lld 分段已补齐，开始转发", p->id);
        }
        if (!sms_filter_match(sms.content, cfg.filter)) {
            sw_log("[FILTER] 短信 ID=%lld 未命中关键词，已跳过", p->id);
            incomplete_commit_progress(&cfg, p, i);
            incomplete_remove(i);
            continue;
        }
        build_sms_text(&cfg, &sms, text, sizeof(text));
        if (push_all(&cfg, text, sms.number, sms.date, sms.content, 0,
                     &done, &sent, &failed, push_err,
                     sizeof(push_err)) == 0) {
            mark_pushed(&sms, NULL);
            pthread_mutex_lock(&g_state_lock);
            g_last_error[0] = 0;
            pthread_mutex_unlock(&g_state_lock);
            sw_log("[CHECK] 短信 ID=%lld 来自 %s 已转发 %d 个目标",
                   p->id, sms.number[0] ? sms.number : "未知", sent);
        } else {
            pending_add(p->id, done, sent > 0 ? 1 : 0);
            if (sent > 0)
                mark_pushed(&sms, NULL);
            pthread_mutex_lock(&g_state_lock);
            snprintf(g_last_error, sizeof(g_last_error), "%s", push_err);
            pthread_mutex_unlock(&g_state_lock);
            sw_log("[CHECK] 短信 ID=%lld 推送失败（%d 个目标成功），"
                   "已排队重试: %s", p->id, sent, push_err);
        }
        incomplete_commit_progress(&cfg, p, i);
        incomplete_remove(i);
    }
    pthread_mutex_unlock(&g_push_lock);
}

static void build_test_text(const char *msisdn, char *text, size_t textsz) {    char now_text[32];

    fmt_time(time(NULL), now_text, sizeof(now_text));
    if (msisdn && msisdn[0])
        snprintf(text, textsz,
                 "【测试】这是一条来自短信转发服务的测试消息。\n设备时间:%s\n设备手机号:%s",
                 now_text, msisdn);
    else
        snprintf(text, textsz,
                 "【测试】这是一条来自短信转发服务的测试消息。\n设备时间:%s",
                 now_text);
}

/* ---------------- HTTP 接口 ---------------- */

static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(char *out, size_t outsz, const char *in, size_t inlen) {
    size_t used = 0;
    size_t i = 0;

    if (!outsz)
        return;
    while (i < inlen && used + 1 < outsz) {
        char c = in[i];
        if (c == '+') {
            out[used++] = ' ';
            i++;
        } else if (c == '%' && i + 2 < inlen &&
                   hexval((unsigned char)in[i + 1]) >= 0 &&
                   hexval((unsigned char)in[i + 2]) >= 0) {
            out[used++] = (char)((hexval((unsigned char)in[i + 1]) << 4) |
                                 hexval((unsigned char)in[i + 2]));
            i += 3;
        } else {
            out[used++] = c;
            i++;
        }
    }
    out[used] = 0;
}

static int form_value(const char *body, const char *key, char *out,
                      size_t outsz) {
    size_t key_len = strlen(key);
    const char *p = body;

    if (!body || !key)
        return 0;
    while (*p) {
        const char *amp = strchr(p, '&');
        const char *end = amp ? amp : p + strlen(p);
        const char *eq = (const char *)memchr(p, '=', (size_t)(end - p));

        if (eq && (size_t)(eq - p) == key_len &&
            strncmp(p, key, key_len) == 0) {
            url_decode(out, outsz, eq + 1, (size_t)(end - eq - 1));
            return 1;
        }
        if (!amp)
            break;
        p = amp + 1;
    }
    return 0;
}

static void api_status(int fd) {
    static char json[8192];
    strbuf_t sb;
    sw_config_t cfg;
    char last_check[32];
    char last_push[32];
    char last_error[256];
    char msisdn[64];
    char sms_db[256];
    char db_error[160];
    char started[32];
    unsigned long pushed;
    unsigned long failed;
    unsigned long pruned;
    long long last_id;
    long long db_max_id;
    int i;

    fmt_time(g_started, started, sizeof(started));
    config_snapshot(&cfg);
    pthread_mutex_lock(&g_state_lock);
    snprintf(last_check, sizeof(last_check), "%s", g_last_check);
    snprintf(last_push, sizeof(last_push), "%s", g_last_push);
    snprintf(last_error, sizeof(last_error), "%s", g_last_error);
    pushed = g_pushed;
    failed = g_failed;
    pruned = g_pruned;
    db_max_id = g_db_max_id;
    pthread_mutex_unlock(&g_state_lock);
    snprintf(msisdn, sizeof(msisdn), "%s", cfg.msisdn);
    snprintf(sms_db, sizeof(sms_db), "%s", cfg.sms_db);
    snprintf(db_error, sizeof(db_error), "%s",
             sw_smsdb_ready(g_db) ? "" : sw_smsdb_error(g_db));
    last_id = cfg.last_id;

    sb_init(&sb, json, sizeof(json));
    sb_addf(&sb, "{\"ok\":true,\"app\":\"smswebhook\",\"running\":1,\"version\":\"%s\",", SW_VERSION);
    sb_addf(&sb, "\"enabled\":%d,\"interval\":%d,\"listen_port\":%d,",
            cfg.enabled ? 1 : 0, cfg.interval, cfg.listen_port);
    sb_addf(&sb, "\"uptime\":%ld,\"started\":", (long)(g_started_mono > 0 ? (mono_sec() - g_started_mono) : (long)(time(NULL) - g_started)));
    sb_add_json_string(&sb, started);
    sb_addf(&sb, ",\"last_check\":");
    sb_add_json_string(&sb, last_check);
    sb_addf(&sb, ",\"last_push\":");
    sb_add_json_string(&sb, last_push);
    sb_addf(&sb, ",\"last_error\":");
    sb_add_json_string(&sb, last_error);
    sb_addf(&sb, ",\"pushed\":%lu,\"failed\":%lu,\"pruned\":%lu,", pushed,
            failed, pruned);
    sb_addf(&sb, "\"keep_sms\":%d,", cfg.keep_sms);
    sb_addf(&sb, "\"sms_db\":");
    sb_add_json_string(&sb, sms_db);
    sb_addf(&sb, ",\"db_ready\":%d,\"db_error\":",
            sw_smsdb_ready(g_db) ? 1 : 0);
    sb_add_json_string(&sb, db_error);
    sb_addf(&sb, ",\"db_max_id\":%lld,\"last_id\":%lld,\"msisdn\":",
            db_max_id, last_id);
    sb_add_json_string(&sb, msisdn);
    sb_addf(&sb, ",\"targets\":[");
    for (i = 0; i < SW_MAX_TARGETS; i++) {
        if (i)
            sb_addf(&sb, ",");
        sb_addf(&sb, "{\"name\":");
        sb_add_json_string(&sb, cfg.targets[i].name);
        sb_addf(&sb, ",\"platform\":\"%s\",\"enabled\":%d,\"configured\":%d}",
                cfg.targets[i].platform, cfg.targets[i].enabled ? 1 : 0,
                (cfg.targets[i].enabled &&
                 (cfg.targets[i].webhook[0] ||
                  (strcmp(cfg.targets[i].platform, "telegram") == 0 &&
                   cfg.targets[i].token[0]))) ? 1 : 0);
    }
    sb_addf(&sb, "]}");
    sw_httpd_reply_json(fd, 200, json);
}

static void api_config(int fd) {
    static char json[24576];
    strbuf_t sb;
    sw_config_t cfg;
    int i;

    config_snapshot(&cfg);
    sb_init(&sb, json, sizeof(json));
    sb_addf(&sb, "{\"ok\":true,\"enabled\":%d,\"interval\":%d,"
                 "\"keep_sms\":%d,\"listen_port\":%d,\"baseline\":%d,"
                 "\"sms_db\":",
            cfg.enabled ? 1 : 0, cfg.interval, cfg.keep_sms,
            cfg.listen_port, cfg.baseline ? 1 : 0);
    sb_add_json_string(&sb, cfg.sms_db);
    sb_addf(&sb, ",\"msisdn\":");
    sb_add_json_string(&sb, cfg.msisdn);
    sb_addf(&sb, ",\"headtxt\":");
    sb_add_json_string(&sb, cfg.headtxt);
    sb_addf(&sb, ",\"tailtxt\":");
    sb_add_json_string(&sb, cfg.tailtxt);
    sb_addf(&sb, ",\"filter\":");
    sb_add_json_string(&sb, cfg.filter);
    sb_addf(&sb, ",\"mail_enabled\":%d,\"mail_security\":",
            cfg.mail_enabled ? 1 : 0);
    sb_add_json_string(&sb, cfg.mail_security);
    sb_addf(&sb, ",\"mail_host\":");
    sb_add_json_string(&sb, cfg.mail_host);
    sb_addf(&sb, ",\"mail_port\":");
    sb_add_json_string(&sb, cfg.mail_port);
    sb_addf(&sb, ",\"mail_from\":");
    sb_add_json_string(&sb, cfg.mail_from);
    sb_addf(&sb, ",\"mail_from_name\":");
    sb_add_json_string(&sb, cfg.mail_from_name);
    sb_addf(&sb, ",\"mail_password\":");
    sb_add_json_string(&sb, cfg.mail_password);
    sb_addf(&sb, ",\"mail_to\":");
    sb_add_json_string(&sb, cfg.mail_to);
    sb_addf(&sb, ",\"mail_subject\":");
    sb_add_json_string(&sb, cfg.mail_subject);
    sb_addf(&sb, ",\"targets\":[");
    for (i = 0; i < SW_MAX_TARGETS; i++) {
        if (i)
            sb_addf(&sb, ",");
        sb_addf(&sb, "{\"name\":");
        sb_add_json_string(&sb, cfg.targets[i].name);
        sb_addf(&sb, ",\"platform\":\"%s\",\"enabled\":%d,\"webhook\":",
                cfg.targets[i].platform, cfg.targets[i].enabled ? 1 : 0);
        sb_add_json_string(&sb, cfg.targets[i].webhook);
        sb_addf(&sb, ",\"secret\":");
        sb_add_json_string(&sb, cfg.targets[i].secret);
        sb_addf(&sb, ",\"token\":");
        sb_add_json_string(&sb, cfg.targets[i].token);
        sb_addf(&sb, ",\"chat_id\":");
        sb_add_json_string(&sb, cfg.targets[i].chat_id);
        sb_addf(&sb, ",\"ctype\":");
        sb_add_json_string(&sb, cfg.targets[i].ctype);
        sb_addf(&sb, ",\"body\":");
        sb_add_json_string(&sb, cfg.targets[i].body);
        sb_addf(&sb, ",\"verify\":%d,\"vkey\":",
                cfg.targets[i].verify ? 1 : 0);
        sb_add_json_string(&sb, cfg.targets[i].vkey);
        sb_addf(&sb, ",\"vval\":");
        sb_add_json_string(&sb, cfg.targets[i].vval);
        sb_addf(&sb, ",\"added\":%d", cfg.targets[i].added ? 1 : 0);
        sb_addf(&sb, "}");
    }
    sb_addf(&sb, "]}");
    sw_httpd_reply_json(fd, 200, json);
}

static void api_save_config(int fd, const char *body) {
    sw_config_t cfg;
    char value[1024];
    char err[256] = "";
    char reply[768];
    int restart = 0;
    int i;
    int bad = 0;

    config_snapshot(&cfg);
    if (form_value(body, "enabled", value, sizeof(value)))
        cfg.enabled = atoi(value) ? 1 : 0;
    if (form_value(body, "baseline", value, sizeof(value)))
        cfg.baseline = atoi(value) ? 1 : 0;
    if (form_value(body, "interval", value, sizeof(value))) {
        int interval = atoi(value);
        if (interval < 3 || interval > 3600) {
            snprintf(err, sizeof(err), "轮询间隔需在 3-3600 秒之间");
            bad = 1;
        } else {
            cfg.interval = interval;
        }
    }
    if (!bad && form_value(body, "keep_sms", value, sizeof(value))) {
        int keep = atoi(value);
        if (keep < 0 || keep > 100000) {
            snprintf(err, sizeof(err), "保留条数需在 0-100000 之间");
            bad = 1;
        } else {
            cfg.keep_sms = keep;
        }
    }
    if (!bad && form_value(body, "listen_port", value, sizeof(value))) {
        int port = atoi(value);
        if (port < 1 || port > 65535) {
            snprintf(err, sizeof(err), "端口需在 1-65535 之间");
            bad = 1;
        } else {
            if (port != cfg.listen_port)
                restart = 1;
            cfg.listen_port = port;
        }
    }
    if (!bad && form_value(body, "sms_db", value, sizeof(value))) {
        if (value[0] != '/') {
            snprintf(err, sizeof(err), "短信库路径需使用绝对路径");
            bad = 1;
        } else {
            copy_str(cfg.sms_db, sizeof(cfg.sms_db), value);
        }
    }
    if (!bad && form_value(body, "msisdn", value, sizeof(value)))
        copy_str(cfg.msisdn, sizeof(cfg.msisdn), value);
    if (!bad && form_value(body, "headtxt", value, sizeof(value)))
        copy_str(cfg.headtxt, sizeof(cfg.headtxt), value);
    if (!bad && form_value(body, "tailtxt", value, sizeof(value)))
        copy_str(cfg.tailtxt, sizeof(cfg.tailtxt), value);
    if (!bad && form_value(body, "filter", value, sizeof(value)))
        copy_str(cfg.filter, sizeof(cfg.filter), value);
    if (!bad && form_value(body, "mail_enabled", value, sizeof(value)))
        cfg.mail_enabled = atoi(value) ? 1 : 0;
    if (!bad && form_value(body, "mail_host", value, sizeof(value)))
        copy_str(cfg.mail_host, sizeof(cfg.mail_host), value);
    if (!bad && form_value(body, "mail_port", value, sizeof(value))) {
        int port = atoi(value);
        if (value[0] && (port < 1 || port > 65535)) {
            snprintf(err, sizeof(err), "SMTP 端口需在 1-65535 之间");
            bad = 1;
        } else {
            copy_str(cfg.mail_port, sizeof(cfg.mail_port), value);
        }
    }
    if (!bad && form_value(body, "mail_security", value, sizeof(value))) {
        if (strcmp(value, "none") == 0 || strcmp(value, "ssl") == 0 ||
            strcmp(value, "starttls") == 0)
            copy_str(cfg.mail_security, sizeof(cfg.mail_security), value);
    }
    if (!bad && form_value(body, "mail_from", value, sizeof(value)))
        copy_str(cfg.mail_from, sizeof(cfg.mail_from), value);
    if (!bad && form_value(body, "mail_from_name", value, sizeof(value)))
        copy_str(cfg.mail_from_name, sizeof(cfg.mail_from_name), value);
    if (!bad && form_value(body, "mail_password", value, sizeof(value)))
        copy_str(cfg.mail_password, sizeof(cfg.mail_password), value);
    if (!bad && form_value(body, "mail_to", value, sizeof(value)))
        copy_str(cfg.mail_to, sizeof(cfg.mail_to), value);
    if (!bad && form_value(body, "mail_subject", value, sizeof(value)))
        copy_str(cfg.mail_subject, sizeof(cfg.mail_subject), value);

    for (i = 0; i < SW_MAX_TARGETS && !bad; i++) {
        char key[32];
        sw_target_t *target = &cfg.targets[i];

        snprintf(key, sizeof(key), "t%d_enabled", i);
        if (form_value(body, key, value, sizeof(value)))
            target->enabled = atoi(value) ? 1 : 0;
        snprintf(key, sizeof(key), "t%d_name", i);
        if (form_value(body, key, value, sizeof(value)))
            copy_str(target->name, sizeof(target->name), value);
        snprintf(key, sizeof(key), "t%d_platform", i);
        if (form_value(body, key, value, sizeof(value)))
            copy_str(target->platform, sizeof(target->platform),
                     sw_platform_normalize(value));
        snprintf(key, sizeof(key), "t%d_webhook", i);
        if (form_value(body, key, value, sizeof(value))) {
            if (value[0] && strncmp(value, "http://", 7) != 0 &&
                strncmp(value, "https://", 8) != 0) {
                snprintf(err, sizeof(err),
                         "目标%d 的 Webhook 需以 http:// 或 https:// 开头",
                         i + 1);
                bad = 1;
            } else {
                copy_str(target->webhook, sizeof(target->webhook), value);
            }
        }
        snprintf(key, sizeof(key), "t%d_secret", i);
        if (form_value(body, key, value, sizeof(value)))
            copy_str(target->secret, sizeof(target->secret), value);
        snprintf(key, sizeof(key), "t%d_token", i);
        if (form_value(body, key, value, sizeof(value)))
            copy_str(target->token, sizeof(target->token), value);
        snprintf(key, sizeof(key), "t%d_chat_id", i);
        if (form_value(body, key, value, sizeof(value)))
            copy_str(target->chat_id, sizeof(target->chat_id), value);
        snprintf(key, sizeof(key), "t%d_ctype", i);
        if (form_value(body, key, value, sizeof(value)))
            copy_str(target->ctype, sizeof(target->ctype), value);
        snprintf(key, sizeof(key), "t%d_body", i);
        if (form_value(body, key, value, sizeof(value)))
            copy_str(target->body, sizeof(target->body), value);
        snprintf(key, sizeof(key), "t%d_verify", i);
        if (form_value(body, key, value, sizeof(value)))
            target->verify = atoi(value) ? 1 : 0;
        snprintf(key, sizeof(key), "t%d_vkey", i);
        if (form_value(body, key, value, sizeof(value)))
            copy_str(target->vkey, sizeof(target->vkey), value);
        snprintf(key, sizeof(key), "t%d_vval", i);
        if (form_value(body, key, value, sizeof(value)))
            copy_str(target->vval, sizeof(target->vval), value);
        snprintf(key, sizeof(key), "t%d_added", i);
        if (form_value(body, key, value, sizeof(value)))
            target->added = atoi(value) ? 1 : 0;
    }

    if (!bad) {
        config_store(&cfg);
        if (sw_config_save(&cfg, g_conf_path) < 0) {
            snprintf(err, sizeof(err), "写入配置文件失败");
            bad = 1;
        } else {
            sw_log("[CONFIG] 配置已保存");
        }
    }

    if (bad) {
        char escaped[320];
        json_escape_to(escaped, sizeof(escaped), err);
        snprintf(reply, sizeof(reply), "{\"ok\":false,\"error\":\"%s\"}",
                 escaped);
        sw_httpd_reply_json(fd, 200, reply);
        return;
    }
    snprintf(reply, sizeof(reply), "{\"ok\":true,\"restart\":%d}",
             restart ? 1 : 0);
    sw_httpd_reply_json(fd, 200, reply);
}

static void api_check(int fd) {
    char err[256] = "";
    char reply[768];
    char escaped[600];
    int pushed = 0;

    do_check(&pushed, err, sizeof(err));
    if (err[0]) {
        json_escape_to(escaped, sizeof(escaped), err);
        snprintf(reply, sizeof(reply),
                 "{\"ok\":false,\"error\":\"%s\",\"pushed\":%d}",
                 escaped, pushed);
    } else {
        snprintf(reply, sizeof(reply), "{\"ok\":true,\"pushed\":%d}", pushed);
    }
    sw_httpd_reply_json(fd, 200, reply);
}

static int addr_prefix(const char *s, const char *prefix) {
    while (*prefix) {
        char a = *s++;
        char b = *prefix++;
        if (a >= 'A' && a <= 'Z')
            a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z')
            b = (char)(b - 'A' + 'a');
        if (a != b)
            return 0;
    }
    return 1;
}

static int host_is(const char *host, size_t hostlen, const char *literal) {
    return hostlen == strlen(literal) && memcmp(host, literal, hostlen) == 0;
}

/* 测试推送前校验地址格式，并拦截明显填错平台的情况 */
static int check_webhook_addr(const char *platform, const char *url,
                              char *err, size_t errsz) {
    const char *host;
    size_t hostlen = 0;
    int wecom_host;
    int dingtalk_host;
    int feishu_host;

    if (!url || !url[0]) {
        snprintf(err, errsz, "请先填写 Webhook 地址");
        return -1;
    }
    if (!addr_prefix(url, "http://") && !addr_prefix(url, "https://")) {
        snprintf(err, errsz, "Webhook 地址需以 http:// 或 https:// 开头");
        return -1;
    }
    host = strstr(url, "://") + 3;
    while (host[hostlen] && host[hostlen] != '/' && host[hostlen] != ':' &&
           host[hostlen] != '?' && host[hostlen] != ' ' &&
           host[hostlen] != '\t' && host[hostlen] != '\r' &&
           host[hostlen] != '\n')
        hostlen++;
    if (hostlen == 0) {
        snprintf(err, errsz, "Webhook 地址缺少域名");
        return -1;
    }
    wecom_host = host_is(host, hostlen, "qyapi.weixin.qq.com");
    dingtalk_host = host_is(host, hostlen, "oapi.dingtalk.com");
    feishu_host = host_is(host, hostlen, "open.feishu.cn") ||
                  host_is(host, hostlen, "open.larksuite.com");
    if ((strcmp(platform, "wecom") == 0 &&
         (dingtalk_host || feishu_host)) ||
        (strcmp(platform, "dingtalk") == 0 &&
         (wecom_host || feishu_host)) ||
        (strcmp(platform, "feishu") == 0 &&
         (wecom_host || dingtalk_host))) {
        snprintf(err, errsz,
                 "Webhook 地址与所选平台不匹配，请检查是否填成其他平台的地址");
        return -1;
    }
    return 0;
}

static void api_testtarget(int fd, const char *body) {
    static const char *fields[] = {"name", "platform", "webhook", "secret",
                                   "token", "chat_id", "ctype", "body",
                                   "verify", "vkey", "vval"};
    sw_config_t cfg;
    sw_target_t *t;
    char value[1024];
    char key[32];
    char text[512];
    char message[256] = "";
    char err[256] = "";
    char reply[768];
    char escaped[600];
    int idx = -1;
    int i;

    config_snapshot(&cfg);
    if (form_value(body, "idx", value, sizeof(value)))
        idx = atoi(value);
    if (idx < 0 || idx >= SW_MAX_TARGETS) {
        sw_httpd_reply_json(fd, 200,
                            "{\"ok\":false,\"error\":\"平台编号无效\"}");
        return;
    }
    t = &cfg.targets[idx];
    for (i = 0; i < (int)(sizeof(fields) / sizeof(fields[0])); i++) {
        snprintf(key, sizeof(key), "t%d_%s", idx, fields[i]);
        if (!form_value(body, key, value, sizeof(value)))
            continue;
        switch (i) {
        case 0: copy_str(t->name, sizeof(t->name), value); break;
        case 1: copy_str(t->platform, sizeof(t->platform), value); break;
        case 2: copy_str(t->webhook, sizeof(t->webhook), value); break;
        case 3: copy_str(t->secret, sizeof(t->secret), value); break;
        case 4: copy_str(t->token, sizeof(t->token), value); break;
        case 5: copy_str(t->chat_id, sizeof(t->chat_id), value); break;
        case 6: copy_str(t->ctype, sizeof(t->ctype), value); break;
        case 7: copy_str(t->body, sizeof(t->body), value); break;
        case 8: t->verify = atoi(value) ? 1 : 0; break;
        case 9: copy_str(t->vkey, sizeof(t->vkey), value); break;
        case 10: copy_str(t->vval, sizeof(t->vval), value); break;
        }
    }

    if (strcmp(t->platform, "telegram") == 0) {
        if (!t->token[0])
            snprintf(err, sizeof(err), "请先填写 Telegram Bot Token");
        else if (!t->chat_id[0])
            snprintf(err, sizeof(err), "请先填写 Telegram Chat ID");
    } else if (strcmp(t->platform, "custom") == 0) {
        if (!t->webhook[0])
            snprintf(err, sizeof(err), "请先填写 Webhook 地址");
    } else {
        check_webhook_addr(t->platform, t->webhook, err, sizeof(err));
    }

    if (!err[0]) {
        build_test_text(cfg.msisdn, text, sizeof(text));
        if (sw_webhook_send(t->webhook, t->platform, text, t->secret,
                            t->token, t->chat_id, t->ctype, t->body,
                            t->verify ? t->vkey : NULL,
                            t->verify ? t->vval : NULL,
                            message, sizeof(message)) == 0) {
            sw_log("[PUSH][%s] 测试推送成功", t->name);
        } else {
            snprintf(err, sizeof(err), "%s",
                     message[0] ? message : "发送失败");
            sw_log("[PUSH][%s] 测试推送失败: %s", t->name, err);
        }
    }
    if (err[0]) {
        json_escape_to(escaped, sizeof(escaped), err);
        snprintf(reply, sizeof(reply), "{\"ok\":false,\"error\":\"%s\"}",
                 escaped);
    } else {
        snprintf(reply, sizeof(reply), "{\"ok\":true}");
    }
    sw_httpd_reply_json(fd, 200, reply);
}

static void api_testmail(int fd, const char *body) {
    sw_config_t cfg;
    char value[1024];
    char err[256] = "";
    char reply[768];
    char escaped[600];
    char subject[256];
    char text[512];
    char now_text[32];

    config_snapshot(&cfg);
    if (form_value(body, "mail_host", value, sizeof(value)))
        copy_str(cfg.mail_host, sizeof(cfg.mail_host), value);
    if (form_value(body, "mail_port", value, sizeof(value)))
        copy_str(cfg.mail_port, sizeof(cfg.mail_port), value);
    if (form_value(body, "mail_security", value, sizeof(value)))
        copy_str(cfg.mail_security, sizeof(cfg.mail_security), value);
    if (form_value(body, "mail_from", value, sizeof(value)))
        copy_str(cfg.mail_from, sizeof(cfg.mail_from), value);
    if (form_value(body, "mail_from_name", value, sizeof(value)))
        copy_str(cfg.mail_from_name, sizeof(cfg.mail_from_name), value);
    if (form_value(body, "mail_password", value, sizeof(value)))
        copy_str(cfg.mail_password, sizeof(cfg.mail_password), value);
    if (form_value(body, "mail_to", value, sizeof(value)))
        copy_str(cfg.mail_to, sizeof(cfg.mail_to), value);
    if (form_value(body, "mail_subject", value, sizeof(value)))
        copy_str(cfg.mail_subject, sizeof(cfg.mail_subject), value);
    if (form_value(body, "mail_enabled", value, sizeof(value)))
        cfg.mail_enabled = (strcmp(value, "1") == 0 ||
                            strcmp(value, "true") == 0);

    if (!cfg.mail_enabled) {
        snprintf(err, sizeof(err),
                 "未启用邮件推送，请先在邮件推送卡片启用");
    } else if (!cfg.mail_host[0] || !cfg.mail_from[0] || !cfg.mail_to[0]) {
        snprintf(err, sizeof(err),
                 "已启用邮件推送，但尚未填写完整配置");
    } else {
        fmt_time(time(NULL), now_text, sizeof(now_text));
        if (cfg.msisdn[0])
            snprintf(text, sizeof(text),
                     "这是一封来自短信转发服务的测试邮件。\n设备时间:%s\n设备手机号:%s",
                     now_text, cfg.msisdn);
        else
            snprintf(text, sizeof(text),
                     "这是一封来自短信转发服务的测试邮件。\n设备时间:%s",
                     now_text);
        render_subject(cfg.mail_subject, "测试", now_text, text,
                       subject, sizeof(subject));
        if (sw_mail_send(cfg.mail_host, cfg.mail_port, cfg.mail_security,
                         cfg.mail_from, cfg.mail_password, cfg.mail_from,
                         cfg.mail_from_name, cfg.mail_to, subject, text,
                         err, sizeof(err)) == 0) {
            sw_log("[MAIL] 测试邮件已发送至 %s", cfg.mail_to);
        }
    }
    if (err[0]) {
        sw_log("[MAIL] 测试邮件失败: %s", err);
        json_escape_to(escaped, sizeof(escaped), err);
        snprintf(reply, sizeof(reply), "{\"ok\":false,\"error\":\"%s\"}",
                 escaped);
    } else {
        snprintf(reply, sizeof(reply), "{\"ok\":true}");
    }
    sw_httpd_reply_json(fd, 200, reply);
}

static void api_restart(int fd) {
    char reply[128];

    snprintf(reply, sizeof(reply), "{\"ok\":true,\"port\":%d}",
             g_cfg.listen_port);
    sw_log("[CTRL] 收到重启请求，进程退出后由守护进程自动拉起");
    sw_httpd_reply_json(fd, 200, reply);
    g_stop = 1;
}

static void api_messages(int fd) {
    static char json[49152];
    strbuf_t sb;
    int i;
    int first = 1;

    sb_init(&sb, json, sizeof(json));
    sb_addf(&sb, "{\"ok\":true,\"messages\":[");
    pthread_mutex_lock(&g_state_lock);
    for (i = 0; i < g_hist_count; i++) {
        int idx = (g_hist_pos - 1 - i + SW_HIST_MAX * 2) % SW_HIST_MAX;
        char content[512];
        snprintf(content, sizeof(content), "%s", g_hist[idx].content);
        if (!first)
            sb_addf(&sb, ",");
        first = 0;
        sb_addf(&sb, "{\"number\":");
        sb_add_json_string(&sb, g_hist[idx].number);
        sb_addf(&sb, ",\"date\":");
        sb_add_json_string(&sb, g_hist[idx].date);
        sb_addf(&sb, ",\"content\":");
        sb_add_json_string(&sb, content);
        sb_addf(&sb, "}");
    }
    pthread_mutex_unlock(&g_state_lock);
    sb_addf(&sb, "]}");
    sw_httpd_reply_json(fd, 200, json);
}

static void api_log(int fd) {
    static char text[SW_LOG_LINES * (SW_LOG_LINE_MAX + 1)];
    size_t used = 0;
    int i;

    text[0] = 0;
    pthread_mutex_lock(&g_state_lock);
    for (i = 0; i < g_log_count; i++) {
        int idx = (g_log_pos - g_log_count + i + SW_LOG_LINES * 2) % SW_LOG_LINES;
        int n = snprintf(text + used, sizeof(text) - used, "%s\n",
                         g_log_lines[idx]);
        if (n < 0 || (size_t)n >= sizeof(text) - used)
            break;
        used += (size_t)n;
    }
    pthread_mutex_unlock(&g_state_lock);
    sw_httpd_reply_text(fd, 200, "text/plain; charset=utf-8", text);
}

static void handle_request(int fd, const char *method, const char *path,
                           const char *query, const char *body) {
    (void)query;
    if (strcmp(method, "GET") == 0 || strcmp(method, "HEAD") == 0) {
        if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0 ||
            strcmp(path, "/embed") == 0) {
            sw_httpd_reply(fd, 200, "text/html; charset=utf-8",
                           SW_WEB_INDEX_HTML, strlen(SW_WEB_INDEX_HTML));
        } else if (strcmp(path, "/api/status") == 0) {
            api_status(fd);
        } else if (strcmp(path, "/api/config") == 0) {
            api_config(fd);
        } else if (strcmp(path, "/api/messages") == 0) {
            api_messages(fd);
        } else if (strcmp(path, "/api/log") == 0) {
            api_log(fd);
        } else if (strcmp(path, "/favicon.ico") == 0) {
            sw_httpd_reply(fd, 200, "text/plain", "", 0);
        } else {
            sw_httpd_reply_json(fd, 404, "{\"ok\":false,\"error\":\"not found\"}");
        }
        return;
    }
    if (strcmp(method, "POST") == 0) {
        if (strcmp(path, "/api/config") == 0) {
            api_save_config(fd, body);
        } else if (strcmp(path, "/api/check") == 0) {
            api_check(fd);
        } else if (strcmp(path, "/api/testtarget") == 0) {
            api_testtarget(fd, body);
        } else if (strcmp(path, "/api/testmail") == 0) {
            api_testmail(fd, body);
        } else if (strcmp(path, "/api/restart") == 0) {
            api_restart(fd);
        } else {
            sw_httpd_reply_json(fd, 404, "{\"ok\":false,\"error\":\"not found\"}");
        }
        return;
    }
    if (strcmp(method, "OPTIONS") == 0) {
        sw_httpd_reply(fd, 200, "text/plain", "", 0);
        return;
    }
    sw_httpd_reply_json(fd, 405, "{\"ok\":false,\"error\":\"method not allowed\"}");
}

static int has_configured_target(const sw_config_t *cfg) {
    int i;
    /* 只开邮件（未开任何平台）时也必须轮询，否则短信永远不被抓取 */
    if (cfg->mail_enabled && cfg->mail_host[0] && cfg->mail_from[0] && cfg->mail_to[0])
        return 1;
    for (i = 0; i < SW_MAX_TARGETS; i++) {
        if (cfg->targets[i].enabled && cfg->targets[i].webhook[0])
            return 1;
    }
    return 0;
}

static void *scheduler_thread(void *arg) {
    char last_fail[256] = "";
    time_t last_fail_at = 0;
    time_t last_idle_warn = 0;
    time_t last_check = 0;

    (void)arg;
    while (!g_stop) {
        sw_config_t cfg;
        int interval;
        time_t now;

        config_snapshot(&cfg);
        interval = cfg.interval > 0 ? cfg.interval : 10;
        now = time(NULL);

        if (cfg.enabled) {
            if (!has_configured_target(&cfg)) {
                if (now - last_idle_warn > 600) {
                    sw_log("[CHECK] 未配置启用的推送目标，暂不抓取短信");
                    last_idle_warn = now;
                }
            } else {
                if (now - last_check >= interval) {
                    char err[256] = "";
                    int pushed = 0;

                    last_check = now;
                    if (do_check(&pushed, err, sizeof(err)) < 0 && err[0]) {
                        if (strcmp(err, last_fail) != 0 ||
                            now - last_fail_at >= 300) {
                            sw_log("[CHECK] 检查失败: %s", err);
                            copy_str(last_fail, sizeof(last_fail), err);
                            last_fail_at = now;
                        }
                    } else {
                        last_fail[0] = 0;
                        if (pushed > 0)
                            sw_log("[CHECK] 本轮共转发 %d 条短信", pushed);
                    }
                }
                /* 重试按固定间隔独立运行，不影响新短信检查 */
                if (pending_due())
                    do_retry_pass();
                /* 待补齐的长短信独立复查，不阻塞新短信处理 */
                do_incomplete_pass();
            }
        } else {
            last_check = now;
        }
        sleep(1);
    }
    return NULL;
}

static void signal_handler(int sig) {
    (void)sig;
    g_stop = 1;
}

static void write_pid_file(void) {    FILE *fp = fopen(SW_PID_PATH, "w");
    if (fp) {
        fprintf(fp, "%d\n", (int)getpid());
        fclose(fp);
    }
}

static void supervise_daemon(void) {
    pid_t pid = fork();

    if (pid > 0)
        _exit(0);
    if (pid < 0)
        return;
    setsid();
    {
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) {
            dup2(fd, 0);
            dup2(fd, 1);
            dup2(fd, 2);
            if (fd > 2)
                close(fd);
        }
    }
    {
        FILE *fp = fopen(SW_DAEMON_PID_PATH, "w");
        if (fp) {
            fprintf(fp, "%d\n", (int)getpid());
            fclose(fp);
        }
    }
    signal(SIGTERM, signal_handler);
    signal(SIGINT, signal_handler);
    signal(SIGHUP, SIG_IGN);
    for (;;) {
        pid_t child = fork();
        int status = 0;

        if (child == 0)
            return;
        if (child < 0)
            _exit(1);
        while (waitpid(child, &status, 0) < 0) {
            if (errno != EINTR)
                break;
            if (g_stop)
                kill(child, SIGTERM);
        }
        if (g_stop)
            break;
        sleep(3);
    }
    unlink(SW_DAEMON_PID_PATH);
    _exit(0);
}

static void print_usage(const char *argv0) {
    printf("用法: %s [-c 配置路径] [-p 端口] [-d] [-h] [-v]\n", argv0);
    printf("  默认配置: %s\n", SW_DEFAULT_CONF);
    printf("  默认端口: %d\n", SW_DEFAULT_PORT);
}

int main(int argc, char **argv) {
    int port_override = 0;
    int daemon_mode = 0;
    int listen_fd;
    pthread_t sched;
    pthread_attr_t attr;
    int sched_started = 0;
    int i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        }
        if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--version") == 0) {
            printf("smswebhook %s\n", SW_VERSION);
            return 0;
        }
        if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            g_conf_path = argv[++i];
            continue;
        }
        if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            port_override = atoi(argv[++i]);
            continue;
        }
        if (strcmp(argv[i], "-d") == 0 || strcmp(argv[i], "--daemon") == 0) {
            daemon_mode = 1;
            continue;
        }
        {
            char msg[256];
            snprintf(msg, sizeof(msg), "未知参数: %s\n", argv[i]);
            (void)!write(2, msg, strlen(msg));
        }
        print_usage(argv[0]);
        return 1;
    }

    if (daemon_mode)
        supervise_daemon();

    sw_config_defaults(&g_cfg);
    if (sw_config_load(&g_cfg, g_conf_path) < 0) {
        sw_config_save(&g_cfg, g_conf_path);
        sw_log("[INIT] 未找到配置，已生成默认配置 %s", g_conf_path);
    }
    if (port_override > 0 && port_override < 65536)
        g_cfg.listen_port = port_override;

    g_started = time(NULL);
    g_started_mono = mono_sec();
    g_db = sw_smsdb_create();
    if (!sw_smsdb_ready(g_db))
        sw_log("[INIT] 短信库不可用: %s", sw_smsdb_error(g_db));

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGHUP, signal_handler);
    signal(SIGPIPE, SIG_IGN);

    listen_fd = sw_httpd_open(g_cfg.listen_port);
    if (listen_fd < 0) {
        sw_log("[INIT] 端口 %d 监听失败: %s", g_cfg.listen_port,
               strerror(errno));
        sw_smsdb_destroy(g_db);
        return 1;
    }
    write_pid_file();
    sw_log("smswebhook %s 已启动，配置=%s，端口=%d，间隔=%d 秒",
           SW_VERSION, g_conf_path, g_cfg.listen_port, g_cfg.interval);
    sw_log("[INIT] 短信库=%s，自动转发=%s", g_cfg.sms_db,
           g_cfg.enabled ? "开启" : "关闭");

    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    if (pthread_create(&sched, &attr, scheduler_thread, NULL) != 0)
        sw_log("[INIT] 调度线程创建失败，仅提供 Web 配置");
    else
        sched_started = 1;
    pthread_attr_destroy(&attr);

    sw_httpd_loop(listen_fd, handle_request, &g_stop);
    close(listen_fd);
    if (sched_started)
        pthread_join(sched, NULL);
    sw_log("[EXIT] 服务已停止");
    unlink(SW_PID_PATH);
    sw_smsdb_destroy(g_db);
    return 0;
}
