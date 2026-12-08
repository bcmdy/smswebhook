/*
 * Webhook 推送引擎：请求体模板与 HTTPS 发送逻辑提取自
 * alice-pusher-bot-zxic 的 alice-pusher-bot.c，去掉了 SMTP/PDU 部分。
 */
#include "webhook.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "bearssl.h"
#include "bearssl_transport.h"
#include "config.h"

/* HTTP 响应缓冲区大小。飞书响应头经火山 CDN 会超过 1.3 KB，
   原来的 1024 B 会导致读不到 \r\n\r\n，从而把响应头当响应体校验。*/
#define SW_RESP_BUF 8192

typedef struct {
    char host[256];
    char port[8];
    char path[1024];
    int tls;
} sw_url_t;

const char *sw_platform_normalize(const char *platform) {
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

const char *sw_platform_detect(const char *url) {
    if (!url)
        return "wecom";
    if (strstr(url, "open.feishu.cn") || strstr(url, "feishu.cn/"))
        return "feishu";
    if (strstr(url, "qyapi.weixin.qq.com") ||
        strstr(url, "work.weixin.qq.com"))
        return "wecom";
    if (strstr(url, "api.telegram.org/bot"))
        return "telegram";
    if (strstr(url, "oapi.dingtalk.com"))
        return "dingtalk";
    return "wecom";
}

const char *sw_platform_label(const char *platform) {
    static const char *const labels[] = {
        "钉钉", "飞书", "企业微信", "Telegram", "自定义"
    };
    static const char *const keys[] = {
        "dingtalk", "feishu", "wecom", "telegram", "custom", NULL
    };
    int i;

    for (i = 0; keys[i]; i++) {
        if (platform && strcmp(platform, keys[i]) == 0)
            return labels[i];
    }
    return "企业微信";
}

static void json_escape(char *out, size_t outsz, const char *in) {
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
        } else if (c == '\r') {
            continue;
        } else if (c < 0x20) {
            continue;
        } else {
            out[used++] = (char)c;
        }
    }
    out[used] = 0;
}

static void form_url_escape(char *out, size_t outsz, const char *in) {
    static const char hex[] = "0123456789ABCDEF";
    size_t used = 0;

    if (!outsz)
        return;
    if (!in)
        in = "";
    while (*in && used + 1 < outsz) {
        unsigned char c = (unsigned char)*in++;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~') {
            out[used++] = (char)c;
        } else if (used + 3 < outsz) {
            out[used++] = '%';
            out[used++] = hex[c >> 4];
            out[used++] = hex[c & 0x0f];
        } else {
            break;
        }
    }
    out[used] = 0;
}

static void base64_encode(const unsigned char *in, size_t len, char *out) {
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i = 0;
    size_t o = 0;

    for (; i + 2 < len; i += 3) {
        out[o++] = tbl[in[i] >> 2];
        out[o++] = tbl[((in[i] & 3) << 4) | (in[i + 1] >> 4)];
        out[o++] = tbl[((in[i + 1] & 15) << 2) | (in[i + 2] >> 6)];
        out[o++] = tbl[in[i + 2] & 63];
    }
    if (i < len) {
        out[o++] = tbl[in[i] >> 2];
        if (i + 1 < len) {
            out[o++] = tbl[((in[i] & 3) << 4) | (in[i + 1] >> 4)];
            out[o++] = tbl[(in[i + 1] & 15) << 2];
        } else {
            out[o++] = tbl[(in[i] & 3) << 4];
            out[o++] = '=';
        }
        out[o++] = '=';
    }
    out[o] = 0;
}

static void hmac_sha256(const char *key, size_t klen,
                        const unsigned char *data, size_t dlen,
                        unsigned char out[32]) {
    br_hmac_key_context kc;
    br_hmac_context hc;

    br_hmac_key_init(&kc, &br_sha256_vtable, key, klen);
    br_hmac_init(&hc, &kc, 0);
    br_hmac_update(&hc, data, dlen);
    br_hmac_out(&hc, out);
}

/* 自定义模板：{{json_text}} JSON 转义、{{url_text}} URL 编码、{{text}} 原文 */
static void render_custom(const char *tpl, const char *raw,
                          const char *json_text, const char *url_text,
                          char *out, size_t outsz) {
    size_t used = 0;

    if (!outsz)
        return;
    if (!tpl)
        tpl = "";
    while (*tpl && used + 1 < outsz) {
        const char *rep = NULL;
        size_t skip = 0;

        if (strncmp(tpl, "{{json_text}}", 13) == 0) {
            rep = json_text;
            skip = 13;
        } else if (strncmp(tpl, "{{url_text}}", 12) == 0) {
            rep = url_text;
            skip = 12;
        } else if (strncmp(tpl, "{{text}}", 8) == 0) {
            rep = raw;
            skip = 8;
        }
        if (rep) {
            size_t n = strlen(rep);
            if (n > outsz - 1 - used)
                n = outsz - 1 - used;
            memcpy(out + used, rep, n);
            used += n;
            tpl += skip;
        } else {
            out[used++] = *tpl++;
        }
    }
    out[used] = 0;
}

int sw_webhook_build(const char *url, const char *platform, const char *text,
                     const char *secret, const char *token, const char *chat_id,
                     const char *custom_ctype, const char *custom_body,
                     char *url_out, size_t url_sz,
                     char *payload, size_t payload_sz,
                     char *ctype, size_t ctype_sz) {
    char *safe_text = NULL;
    char *encoded = NULL;
    char *enc_chat = NULL;
    char *sign = NULL;
    const char *p = platform && platform[0] ? platform : "wecom";
    int rc = -1;

    if (!payload || !ctype || !url_out || !payload_sz || !ctype_sz ||
        !url_sz || !text)
        return -1;
    safe_text = (char *)malloc(SW_PAYLOAD_MAX);
    encoded = (char *)malloc(SW_PAYLOAD_MAX);
    enc_chat = (char *)malloc(256);
    sign = (char *)malloc(512);
    if (!safe_text || !encoded || !enc_chat || !sign)
        goto cleanup;
    payload[0] = 0;
    ctype[0] = 0;
    snprintf(url_out, url_sz, "%s", url ? url : "");

    if (strcmp(p, "telegram") == 0) {
        if (token && token[0])
            snprintf(url_out, url_sz,
                     "https://api.telegram.org/bot%s/sendMessage", token);
        form_url_escape(encoded, SW_PAYLOAD_MAX, text);
        snprintf(ctype, ctype_sz, "application/x-www-form-urlencoded");
        if (chat_id && chat_id[0]) {
            form_url_escape(enc_chat, 256, chat_id);
            snprintf(payload, payload_sz, "chat_id=%s&text=%s",
                     enc_chat, encoded);
        } else {
            snprintf(payload, payload_sz, "text=%s", encoded);
        }
        rc = payload[0] ? 0 : -1;
        goto cleanup;
    }

    json_escape(safe_text, SW_PAYLOAD_MAX, text);
    snprintf(ctype, ctype_sz, "application/json;charset=utf-8");
    if (strcmp(p, "custom") == 0) {
        form_url_escape(encoded, SW_PAYLOAD_MAX, text);
        if (custom_ctype && custom_ctype[0])
            snprintf(ctype, ctype_sz, "%s", custom_ctype);
        render_custom(custom_body && custom_body[0] ? custom_body :
                      "{\"text\":\"{{json_text}}\"}", text, safe_text,
                      encoded, payload, payload_sz);
        rc = payload[0] ? 0 : -1;
        goto cleanup;
    }
    if (strcmp(p, "feishu") == 0) {
        if (secret && secret[0]) {
            unsigned char mac[32];
            char key[512];
            long long ts = (long long)time(NULL);
            int klen = snprintf(key, sizeof(key), "%lld\n%s", ts, secret);
            hmac_sha256(key, (size_t)klen, (const unsigned char *)"", 0, mac);
            base64_encode(mac, 32, sign);
            snprintf(payload, payload_sz,
                     "{\"timestamp\":\"%lld\",\"sign\":\"%s\","
                     "\"msg_type\":\"text\",\"content\":{\"text\":\"%s\"}}",
                     ts, sign, safe_text);
        } else {
            snprintf(payload, payload_sz,
                     "{\"msg_type\":\"text\",\"content\":{\"text\":\"%s\"}}",
                     safe_text);
        }
    } else if (strcmp(p, "dingtalk") == 0 && secret && secret[0]) {
        unsigned char mac[32];
        char data[1024];
        char enc_sign[512];
        long long ts = (long long)time(NULL) * 1000;
        int dlen = snprintf(data, sizeof(data), "%lld\n%s", ts, secret);
        hmac_sha256(secret, strlen(secret), (const unsigned char *)data,
                    (size_t)dlen, mac);
        base64_encode(mac, 32, sign);
        form_url_escape(enc_sign, sizeof(enc_sign), sign);
        snprintf(url_out, url_sz, "%s%ctimestamp=%lld&sign=%s",
                 url, strchr(url, '?') ? '&' : '?', ts, enc_sign);
        snprintf(payload, payload_sz,
                 "{\"msgtype\":\"text\",\"text\":{\"content\":\"%s\"}}",
                 safe_text);
    } else {
        snprintf(payload, payload_sz,
                 "{\"msgtype\":\"text\",\"text\":{\"content\":\"%s\"}}",
                 safe_text);
    }
    rc = payload[0] ? 0 : -1;

cleanup:
    free(safe_text);
    free(encoded);
    free(enc_chat);
    free(sign);
    return rc;
}

static int parse_url(const char *url, sw_url_t *out) {
    const char *start;
    const char *authority_end;
    const char *host_end;
    const char *port_start = NULL;
    const char *colon;
    const char *path_end;
    size_t host_len;
    size_t port_len = 0;
    size_t path_len;
    unsigned long port_number = 0;
    size_t i;

    if (!url || !out)
        return -1;
    memset(out, 0, sizeof(*out));
    if (strncmp(url, "https://", 8) == 0) {
        start = url + 8;
        out->tls = 1;
    } else if (strncmp(url, "http://", 7) == 0) {
        start = url + 7;
        out->tls = 0;
    } else {
        return -1;
    }
    authority_end = strpbrk(start, "/?#");
    if (!authority_end)
        authority_end = start + strlen(start);
    if (authority_end == start || memchr(start, '@', authority_end - start))
        return -1;

    colon = (const char *)memchr(start, ':', authority_end - start);
    if (colon) {
        if (memchr(colon + 1, ':', authority_end - colon - 1))
            return -1;
        host_end = colon;
        port_start = colon + 1;
    } else {
        host_end = authority_end;
    }
    host_len = (size_t)(host_end - start);
    if (!host_len || host_len >= sizeof(out->host))
        return -1;

    if (port_start) {
        port_len = (size_t)(authority_end - port_start);
        if (!port_len || port_len > 5)
            return -1;
        for (i = 0; i < port_len; i++) {
            unsigned char ch = (unsigned char)port_start[i];
            if (ch < '0' || ch > '9')
                return -1;
            port_number = port_number * 10 + (unsigned long)(ch - '0');
        }
        if (!port_number || port_number > 65535)
            return -1;
        memcpy(out->port, port_start, port_len);
        out->port[port_len] = 0;
    } else {
        snprintf(out->port, sizeof(out->port), "%s",
                 out->tls ? "443" : "80");
    }

    memcpy(out->host, start, host_len);
    out->host[host_len] = 0;

    if (*authority_end == '/') {
        path_end = strchr(authority_end, '#');
        if (!path_end)
            path_end = authority_end + strlen(authority_end);
        path_len = (size_t)(path_end - authority_end);
        if (path_len >= sizeof(out->path))
            return -1;
        memcpy(out->path, authority_end, path_len);
        out->path[path_len] = 0;
    } else if (*authority_end == '?') {
        path_end = strchr(authority_end, '#');
        if (!path_end)
            path_end = authority_end + strlen(authority_end);
        path_len = (size_t)(path_end - authority_end);
        if (path_len + 2 > sizeof(out->path))
            return -1;
        out->path[0] = '/';
        memcpy(out->path + 1, authority_end, path_len);
        out->path[path_len + 1] = 0;
    } else {
        snprintf(out->path, sizeof(out->path), "/");
    }
    return 0;
}

static int parse_http_status(const unsigned char *response, size_t length) {
    const unsigned char *space;

    if (!response || length < 12 || memcmp(response, "HTTP/", 5) != 0)
        return -1;
    space = (const unsigned char *)memchr(response, ' ', length);
    if (!space || (size_t)(response + length - space) < 4 ||
        space[1] < '0' || space[1] > '9' ||
        space[2] < '0' || space[2] > '9' ||
        space[3] < '0' || space[3] > '9')
        return -1;
    return (space[1] - '0') * 100 + (space[2] - '0') * 10 +
           (space[3] - '0');
}

static void set_error(char *err, size_t errsz, const char *text) {
    if (err && errsz)
        snprintf(err, errsz, "%s", text ? text : "");
}

static int ci_prefix(const char *s, const char *prefix) {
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

static int find_header_end(const char *buf, size_t len) {
    size_t i;

    for (i = 0; i + 3 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' &&
            buf[i + 2] == '\r' && buf[i + 3] == '\n')
            return (int)(i + 4);
    }
    return -1;
}

static long parse_content_length(const char *buf, size_t hdr_len) {
    const char *p = buf;
    const char *end = buf + hdr_len;

    while (p < end) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        size_t line_len = nl ? (size_t)(nl - p) : (size_t)(end - p);

        if (line_len > 15 && ci_prefix(p, "Content-Length:"))
            return atol(p + 15);
        if (!nl)
            break;
        p = nl + 1;
    }
    return -1;
}

/* 判断 JSON 里某个数字字段是否为 0；返回 1 是、0 否、-1 不存在 */
static int json_field_zero(const char *body, const char *field) {
    char pat[48];
    const char *p;

    snprintf(pat, sizeof(pat), "\"%s\"", field);
    p = strstr(body, pat);
    if (!p)
        return -1;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        p++;
    if (*p != ':')
        return -1;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        p++;
    return *p == '0' ? 1 : 0;
}

/* 判断 JSON 里某个字段的值是否与期望一致（支持数字和字符串）
   返回 1 一致、0 不一致、-1 字段不存在 */
static int json_field_equals(const char *body, const char *field,
                             const char *value) {
    char pat[48];
    const char *p;
    size_t vlen = strlen(value);

    if (!value || !vlen)
        return 0;
    snprintf(pat, sizeof(pat), "\"%s\"", field);
    p = strstr(body, pat);
    if (!p)
        return -1;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        p++;
    if (*p != ':')
        return 0;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        p++;
    if (*p == '"') {
        p++;
        return strncmp(p, value, vlen) == 0 && p[vlen] == '"';
    }
    if (strncmp(p, value, vlen) != 0)
        return 0;
    return p[vlen] == 0 || p[vlen] == ',' || p[vlen] == '}' ||
           p[vlen] == ']' || p[vlen] == ' ' || p[vlen] == '\r' ||
           p[vlen] == '\n';
}

/* 企业微信/钉钉/飞书即使失败也返回 HTTP 200，需要校验响应体里的错误码 */
static int body_reports_ok(const char *platform, const char *body,
                           const char *verify_key, const char *verify_value) {
    int r;
    const char *val;

    if (!platform)
        return 1;
    if (strcmp(platform, "wecom") == 0 || strcmp(platform, "dingtalk") == 0) {
        r = json_field_zero(body, "errcode");
        return r == 1;
    }
    if (strcmp(platform, "feishu") == 0) {
        r = json_field_zero(body, "code");
        if (r < 0)
            r = json_field_zero(body, "StatusCode");
        return r == 1;
    }
    if (strcmp(platform, "custom") == 0 && verify_key) {
        val = verify_value && verify_value[0] ? verify_value : "0";
        if (verify_key[0])
            return json_field_equals(body, verify_key, val) == 1;
        /* 开启校验但留空时默认 code = 0；响应里没有 code 时兼容 errcode */
        r = json_field_equals(body, "code", val);
        if (r < 0)
            r = json_field_equals(body, "errcode", val);
        return r == 1;
    }
    return 1;
}

static int post_body(const sw_url_t *url, const char *ctype,
                     const char *payload, const char *platform,
                     const char *verify_key, const char *verify_value,
                     int *status_out, char *err, size_t errsz) {
    alice_transport_t transport;
    char *request = NULL;
    char *response = NULL;
    const char *request_path = url->path;
    size_t request_cap;
    size_t response_len = 0;
    char message[600];
    int header_end = -1;
    long body_len = -1;
    int request_len;
    int ret;
    int status = -1;
    int rc = -1;

    alice_transport_init(&transport);
    if (alice_transport_connect(&transport, url->host, url->port, 20) < 0) {
        set_error(err, errsz, "连接服务器失败");
        return -1;
    }
    if (url->tls && alice_transport_start_tls(&transport, url->host) < 0) {
        set_error(err, errsz, "TLS 握手失败");
        goto cleanup;
    }

    request_cap = strlen(payload) + strlen(url->host) + strlen(url->port) +
                  strlen(request_path) + strlen(ctype) + 512;
    request = (char *)malloc(request_cap);
    response = (char *)malloc(SW_RESP_BUF);
    if (!request || !response) {
        set_error(err, errsz, "内存不足");
        goto cleanup;
    }
    request_len = snprintf(request, request_cap,
        "POST %s HTTP/1.1\r\n"
        "Host: %s%s%s\r\n"
        "User-Agent: smswebhook/%s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "\r\n"
        "%s",
        request_path, url->host,
        strcmp(url->port, url->tls ? "443" : "80") == 0 ? "" : ":",
        strcmp(url->port, url->tls ? "443" : "80") == 0 ? "" : url->port,
        SW_VERSION, ctype, strlen(payload), payload);
    if (request_len <= 0 || (size_t)request_len >= request_cap) {
        set_error(err, errsz, "请求体过大");
        goto cleanup;
    }
    if (alice_transport_write_all(&transport, request,
                                  (size_t)request_len) < 0) {
        set_error(err, errsz, "发送请求失败");
        goto cleanup;
    }

    for (;;) {
        if (response_len >= SW_RESP_BUF - 1)
            break;
        ret = alice_transport_read(&transport, response + response_len,
                                   SW_RESP_BUF - 1 - response_len);
        if (ret <= 0)
            break;
        response_len += (size_t)ret;
        if (header_end < 0) {
            header_end = find_header_end(response, response_len);
            if (header_end > 0)
                body_len = parse_content_length(response, (size_t)header_end);
        }
        if (header_end > 0 && body_len >= 0 &&
            response_len >= (size_t)header_end + (size_t)body_len)
            break;
    }
    if (!response_len) {
        set_error(err, errsz, "服务器无响应");
        goto cleanup;
    }
    response[response_len] = 0;
    status = parse_http_status((const unsigned char *)response, response_len);
    if (status < 200 || status > 299) {
        snprintf(message, sizeof(message), "HTTP 状态异常(%d)", status);
        set_error(err, errsz, message);
        goto cleanup;
    }
    if (header_end < 0) {
        /* 缓冲区仍装不下完整响应头：明确报告，避免拿响应头冒充响应体。 */
        snprintf(message, sizeof(message),
                 "响应头不完整(已读 %zu B, 缓冲区 %d B)",
                 response_len, SW_RESP_BUF);
        set_error(err, errsz, message);
        goto cleanup;
    }
    if (!body_reports_ok(platform, response + header_end, verify_key,
                         verify_value)) {
        snprintf(message, sizeof(message),
                 "响应校验未通过(读到 %zu B, 声明 %ld B): %.400s",
                 response_len, body_len, response + header_end);
        set_error(err, errsz, message);
        goto cleanup;
    }
    rc = 0;

cleanup:
    free(request);
    free(response);
    alice_transport_close(&transport);
    if (status_out)
        *status_out = status;
    return rc;
}

int sw_webhook_send(const char *url, const char *platform, const char *text,
                    const char *secret, const char *token, const char *chat_id,
                    const char *custom_ctype, const char *custom_body,
                    const char *verify_key, const char *verify_value,
                    char *err, size_t errsz) {
    sw_url_t parsed;
    char *payload;
    char ctype[160];
    char final_url[1024];
    const char *p;
    int rc;

    if (err && errsz)
        err[0] = 0;
    if (!text) {
        set_error(err, errsz, "短信内容为空");
        return -1;
    }
    p = sw_platform_normalize(platform && platform[0] ? platform :
                              sw_platform_detect(url));
    if (strcmp(p, "telegram") != 0 && (!url || !url[0])) {
        set_error(err, errsz, "Webhook 地址为空");
        return -1;
    }
    if (strcmp(p, "telegram") == 0 && (!url || !url[0]) &&
        (!token || !token[0])) {
        set_error(err, errsz, "Telegram 需要 Bot Token 或完整地址");
        return -1;
    }
    payload = (char *)malloc(SW_PAYLOAD_MAX);
    if (!payload) {
        set_error(err, errsz, "内存不足");
        return -1;
    }
    if (sw_webhook_build(url, p, text, secret, token, chat_id,
                         custom_ctype, custom_body,
                         final_url, sizeof(final_url),
                         payload, SW_PAYLOAD_MAX, ctype, sizeof(ctype)) < 0) {
        free(payload);
        set_error(err, errsz, "生成请求体失败");
        return -1;
    }
    if (parse_url(final_url, &parsed) < 0) {
        free(payload);
        set_error(err, errsz, "Webhook 地址格式不支持（需 http/https）");
        return -1;
    }
    rc = post_body(&parsed, ctype, payload, p, verify_key, verify_value,
                   NULL, err, errsz);
    free(payload);
    return rc;
}
