#include "config.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void safe_copy(char *dst, size_t dstsz, const char *src) {
    if (!dstsz)
        return;
    if (!src)
        src = "";
    strncpy(dst, src, dstsz - 1);
    dst[dstsz - 1] = 0;
}

/* 把换行等控制字符转义成可写入单行的形式。 */
static void cfg_escape(const char *in, char *out, size_t outsz) {
    size_t used = 0;

    if (!outsz)
        return;
    if (!in)
        in = "";
    while (*in && used + 1 < outsz) {
        unsigned char c = (unsigned char)*in++;
        if (c == '\\') {
            if (used + 2 >= outsz)
                break;
            out[used++] = '\\';
            out[used++] = '\\';
        } else if (c == '\n') {
            if (used + 2 >= outsz)
                break;
            out[used++] = '\\';
            out[used++] = 'n';
        } else if (c == '\r') {
            if (used + 2 >= outsz)
                break;
            out[used++] = '\\';
            out[used++] = 'r';
        } else {
            out[used++] = (char)c;
        }
    }
    out[used] = 0;
}

static void cfg_unescape(const char *in, char *out, size_t outsz) {
    size_t used = 0;

    if (!outsz)
        return;
    if (!in)
        in = "";
    while (*in && used + 1 < outsz) {
        if (*in == '\\' && in[1]) {
            in++;
            if (*in == 'n')
                out[used++] = '\n';
            else if (*in == 'r')
                out[used++] = '\r';
            else
                out[used++] = *in;
            in++;
        } else {
            out[used++] = *in++;
        }
    }
    out[used] = 0;
}

static const char *normalize_platform(const char *platform) {
    static const char *const known[] = {
        "dingtalk", "feishu", "wecom", "telegram", "custom", NULL
    };
    int i;

    if (!platform || !platform[0])
        return "wecom";
    for (i = 0; known[i]; i++) {
        if (strcmp(platform, known[i]) == 0)
            return known[i];
    }
    return "wecom";
}

void sw_config_defaults(sw_config_t *cfg) {
    int i;

    if (!cfg)
        return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->enabled = 1;
    cfg->listen_port = SW_DEFAULT_PORT;
    cfg->interval = 10;
    cfg->keep_sms = 99;
    cfg->baseline = 1;
    cfg->baseline_done = 0;
    cfg->last_id = 0;
    safe_copy(cfg->headtxt, sizeof(cfg->headtxt), "【随身WIFI】");
    safe_copy(cfg->sms_db, sizeof(cfg->sms_db), SW_DEFAULT_DB);
    safe_copy(cfg->mail_host, sizeof(cfg->mail_host), "smtp.qq.com");
    safe_copy(cfg->mail_port, sizeof(cfg->mail_port), "465");
    safe_copy(cfg->mail_security, sizeof(cfg->mail_security), "ssl");
    safe_copy(cfg->mail_from_name, sizeof(cfg->mail_from_name), "短信转发");
    safe_copy(cfg->mail_subject, sizeof(cfg->mail_subject),
              "新短信提醒 - {{sender}}");
    for (i = 0; i < SW_MAX_TARGETS; i++) {
        char name[32];
        snprintf(name, sizeof(name), "平台%d", i + 1);
        safe_copy(cfg->targets[i].name, sizeof(cfg->targets[i].name), name);
        safe_copy(cfg->targets[i].platform,
                  sizeof(cfg->targets[i].platform), "wecom");
        safe_copy(cfg->targets[i].ctype, sizeof(cfg->targets[i].ctype),
                  "application/json;charset=utf-8");
        safe_copy(cfg->targets[i].body, sizeof(cfg->targets[i].body),
                  "{\"text\":\"{{json_text}}\"}");
        cfg->targets[i].enabled = 0;
    }
}

static void apply_key(sw_config_t *cfg, const char *key, const char *value) {
    if (strcmp(key, "enabled") == 0) {
        cfg->enabled = atoi(value) ? 1 : 0;
    } else if (strcmp(key, "listen_port") == 0) {
        int port = atoi(value);
        if (port > 0 && port < 65536)
            cfg->listen_port = port;
    } else if (strcmp(key, "interval") == 0) {
        int interval = atoi(value);
        if (interval > 0)
            cfg->interval = interval;
    } else if (strcmp(key, "keep_sms") == 0) {
        int keep = atoi(value);
        if (keep >= 0)
            cfg->keep_sms = keep;
    } else if (strcmp(key, "baseline") == 0) {
        cfg->baseline = atoi(value) ? 1 : 0;
    } else if (strcmp(key, "baseline_done") == 0) {
        cfg->baseline_done = atoi(value) ? 1 : 0;
    } else if (strcmp(key, "last_id") == 0) {
        cfg->last_id = atoll(value);
    } else if (strcmp(key, "sms_db") == 0) {
        cfg_unescape(value, cfg->sms_db, sizeof(cfg->sms_db));
    } else if (strcmp(key, "msisdn") == 0) {
        cfg_unescape(value, cfg->msisdn, sizeof(cfg->msisdn));
    } else if (strcmp(key, "headtxt") == 0) {
        cfg_unescape(value, cfg->headtxt, sizeof(cfg->headtxt));
    } else if (strcmp(key, "tailtxt") == 0) {
        cfg_unescape(value, cfg->tailtxt, sizeof(cfg->tailtxt));
    } else if (strcmp(key, "filter") == 0) {
        cfg_unescape(value, cfg->filter, sizeof(cfg->filter));
    } else if (strcmp(key, "mail_enabled") == 0) {
        cfg->mail_enabled = atoi(value) ? 1 : 0;
    } else if (strcmp(key, "mail_host") == 0) {
        cfg_unescape(value, cfg->mail_host, sizeof(cfg->mail_host));
    } else if (strcmp(key, "mail_port") == 0) {
        cfg_unescape(value, cfg->mail_port, sizeof(cfg->mail_port));
    } else if (strcmp(key, "mail_security") == 0) {
        cfg_unescape(value, cfg->mail_security, sizeof(cfg->mail_security));
    } else if (strcmp(key, "mail_from") == 0) {
        cfg_unescape(value, cfg->mail_from, sizeof(cfg->mail_from));
    } else if (strcmp(key, "mail_from_name") == 0) {
        cfg_unescape(value, cfg->mail_from_name,
                     sizeof(cfg->mail_from_name));
    } else if (strcmp(key, "mail_password") == 0) {
        cfg_unescape(value, cfg->mail_password, sizeof(cfg->mail_password));
    } else if (strcmp(key, "mail_to") == 0) {
        cfg_unescape(value, cfg->mail_to, sizeof(cfg->mail_to));
    } else if (strcmp(key, "mail_subject") == 0) {
        cfg_unescape(value, cfg->mail_subject, sizeof(cfg->mail_subject));
    } else if (strncmp(key, "t", 1) == 0 &&
               key[1] >= '0' && key[1] <= '9' && key[2] == '_') {
        int index = key[1] - '0';
        const char *field = key + 3;
        sw_target_t *target;

        if (index < 0 || index >= SW_MAX_TARGETS)
            return;
        target = &cfg->targets[index];
        if (strcmp(field, "enabled") == 0) {
            target->enabled = atoi(value) ? 1 : 0;
        } else if (strcmp(field, "name") == 0) {
            cfg_unescape(value, target->name, sizeof(target->name));
        } else if (strcmp(field, "platform") == 0) {
            safe_copy(target->platform, sizeof(target->platform),
                      normalize_platform(value));
        } else if (strcmp(field, "webhook") == 0) {
            cfg_unescape(value, target->webhook, sizeof(target->webhook));
        } else if (strcmp(field, "secret") == 0) {
            cfg_unescape(value, target->secret, sizeof(target->secret));
        } else if (strcmp(field, "token") == 0) {
            cfg_unescape(value, target->token, sizeof(target->token));
        } else if (strcmp(field, "chat_id") == 0) {
            cfg_unescape(value, target->chat_id, sizeof(target->chat_id));
        } else if (strcmp(field, "ctype") == 0) {
            cfg_unescape(value, target->ctype, sizeof(target->ctype));
        } else if (strcmp(field, "body") == 0) {
            cfg_unescape(value, target->body, sizeof(target->body));
        } else if (strcmp(field, "verify") == 0) {
            target->verify = atoi(value) ? 1 : 0;
        } else if (strcmp(field, "vkey") == 0) {
            cfg_unescape(value, target->vkey, sizeof(target->vkey));
        } else if (strcmp(field, "vval") == 0) {
            cfg_unescape(value, target->vval, sizeof(target->vval));
        } else if (strcmp(field, "added") == 0) {
            target->added = atoi(value) ? 1 : 0;
        }
    }
}

int sw_config_load(sw_config_t *cfg, const char *path) {
    FILE *fp;
    char line[2048];
    int i;

    if (!cfg || !path)
        return -1;
    sw_config_defaults(cfg);
    fp = fopen(path, "r");
    if (!fp)
        return -1;
    while (fgets(line, sizeof(line), fp)) {
        char *eq;
        char *p = line;
        size_t len;

        while (*p == ' ' || *p == '\t')
            p++;
        if (*p == '#' || *p == '\n' || *p == '\r' || !*p)
            continue;
        len = strlen(p);
        while (len && (p[len - 1] == '\n' || p[len - 1] == '\r'))
            p[--len] = 0;
        eq = strchr(p, '=');
        if (!eq)
            continue;
        *eq = 0;
        apply_key(cfg, p, eq + 1);
    }
    fclose(fp);
    /* 已有转发进度说明不是首次运行，避免升级后再次跳过历史短信 */
    if (cfg->last_id > 0)
        cfg->baseline_done = 1;
    /* 兼容旧配置：自动生成的“目标N”备注名统一改为“平台N” */
    for (i = 0; i < SW_MAX_TARGETS; i++) {
        char *name = cfg->targets[i].name;
        size_t prefix = strlen("目标");

        if (strncmp(name, "目标", prefix) == 0) {
            char tmp[64];
            snprintf(tmp, sizeof(tmp), "平台%s", name + prefix);
            safe_copy(name, sizeof(cfg->targets[i].name), tmp);
        }
    }
    return 0;
}

int sw_config_save(const sw_config_t *cfg, const char *path) {
    char tmp_path[320];
    char esc[4096];
    FILE *fp;
    int i;

    if (!cfg || !path)
        return -1;
    if (snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path) >=
        (int)sizeof(tmp_path))
        return -1;
    fp = fopen(tmp_path, "w");
    if (!fp)
        return -1;

    fprintf(fp, "# smswebhook 配置，保存后立即生效\n");
    fprintf(fp, "enabled=%d\n", cfg->enabled ? 1 : 0);
    fprintf(fp, "listen_port=%d\n", cfg->listen_port);
    fprintf(fp, "interval=%d\n", cfg->interval);
    fprintf(fp, "keep_sms=%d\n", cfg->keep_sms);
    fprintf(fp, "baseline=%d\n", cfg->baseline ? 1 : 0);
    fprintf(fp, "baseline_done=%d\n", cfg->baseline_done ? 1 : 0);
    fprintf(fp, "last_id=%lld\n", cfg->last_id);
    cfg_escape(cfg->sms_db, esc, sizeof(esc));
    fprintf(fp, "sms_db=%s\n", esc);
    cfg_escape(cfg->msisdn, esc, sizeof(esc));
    fprintf(fp, "msisdn=%s\n", esc);
    cfg_escape(cfg->headtxt, esc, sizeof(esc));
    fprintf(fp, "headtxt=%s\n", esc);
    cfg_escape(cfg->tailtxt, esc, sizeof(esc));
    fprintf(fp, "tailtxt=%s\n", esc);
    cfg_escape(cfg->filter, esc, sizeof(esc));
    fprintf(fp, "filter=%s\n", esc);
    fprintf(fp, "mail_enabled=%d\n", cfg->mail_enabled ? 1 : 0);
    cfg_escape(cfg->mail_host, esc, sizeof(esc));
    fprintf(fp, "mail_host=%s\n", esc);
    cfg_escape(cfg->mail_port, esc, sizeof(esc));
    fprintf(fp, "mail_port=%s\n", esc);
    cfg_escape(cfg->mail_security, esc, sizeof(esc));
    fprintf(fp, "mail_security=%s\n", esc);
    cfg_escape(cfg->mail_from, esc, sizeof(esc));
    fprintf(fp, "mail_from=%s\n", esc);
    cfg_escape(cfg->mail_from_name, esc, sizeof(esc));
    fprintf(fp, "mail_from_name=%s\n", esc);
    cfg_escape(cfg->mail_password, esc, sizeof(esc));
    fprintf(fp, "mail_password=%s\n", esc);
    cfg_escape(cfg->mail_to, esc, sizeof(esc));
    fprintf(fp, "mail_to=%s\n", esc);
    cfg_escape(cfg->mail_subject, esc, sizeof(esc));
    fprintf(fp, "mail_subject=%s\n", esc);
    for (i = 0; i < SW_MAX_TARGETS; i++) {
        const sw_target_t *t = &cfg->targets[i];
        fprintf(fp, "t%d_enabled=%d\n", i, t->enabled ? 1 : 0);
        cfg_escape(t->name, esc, sizeof(esc));
        fprintf(fp, "t%d_name=%s\n", i, esc);
        cfg_escape(t->platform, esc, sizeof(esc));
        fprintf(fp, "t%d_platform=%s\n", i, esc);
        cfg_escape(t->webhook, esc, sizeof(esc));
        fprintf(fp, "t%d_webhook=%s\n", i, esc);
        cfg_escape(t->secret, esc, sizeof(esc));
        fprintf(fp, "t%d_secret=%s\n", i, esc);
        cfg_escape(t->token, esc, sizeof(esc));
        fprintf(fp, "t%d_token=%s\n", i, esc);
        cfg_escape(t->chat_id, esc, sizeof(esc));
        fprintf(fp, "t%d_chat_id=%s\n", i, esc);
        cfg_escape(t->ctype, esc, sizeof(esc));
        fprintf(fp, "t%d_ctype=%s\n", i, esc);
        cfg_escape(t->body, esc, sizeof(esc));
        fprintf(fp, "t%d_body=%s\n", i, esc);
        fprintf(fp, "t%d_verify=%d\n", i, t->verify ? 1 : 0);
        cfg_escape(t->vkey, esc, sizeof(esc));
        fprintf(fp, "t%d_vkey=%s\n", i, esc);
        cfg_escape(t->vval, esc, sizeof(esc));
        fprintf(fp, "t%d_vval=%s\n", i, esc);
        fprintf(fp, "t%d_added=%d\n", i, t->added ? 1 : 0);
    }
    if (fflush(fp) != 0) {
        fclose(fp);
        unlink(tmp_path);
        return -1;
    }
    fclose(fp);
    chmod(tmp_path, 0600);
    if (rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return -1;
    }
    return 0;
}
