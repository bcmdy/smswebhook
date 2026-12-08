/*
 * SMTP 邮件发送：TLS/STARTTLS + AUTH LOGIN，纯文本 UTF-8 正文。
 * 协议流程参考 alice-pusher-bot-zxic 的 smtp_send_message 实现。
 */
#include "mail.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bearssl.h"
#include "bearssl_transport.h"

#define MAIL_BUF_MAX 16384
#define MAIL_MAX_RCPT 8

typedef struct {
    alice_transport_t transport;
} smtp_conn_t;

static void set_err(char *err, size_t errsz, const char *text) {
    if (err && errsz)
        snprintf(err, errsz, "%s", text ? text : "");
}

static int smtp_conn_write(smtp_conn_t *conn, const unsigned char *buf,
                           size_t len) {
    return alice_transport_write_all(&conn->transport, buf, len) < 0 ? -1 : 0;
}

static int smtp_send_text(smtp_conn_t *conn, const char *text) {
    if (!text)
        return -1;
    return smtp_conn_write(conn, (const unsigned char *)text, strlen(text));
}

static int smtp_read_response(smtp_conn_t *conn) {
    char line[512];
    size_t used = 0;
    int first_code = 0;

    for (;;) {
        unsigned char ch;
        int ret = alice_transport_read(&conn->transport, &ch, 1);
        int code;

        if (ret != 1)
            return -1;
        if (ch != '\n') {
            if (used + 1 >= sizeof(line))
                return -1;
            line[used++] = (char)ch;
            continue;
        }
        if (used && line[used - 1] == '\r')
            used--;
        line[used] = 0;
        if (used < 3 || line[0] < '0' || line[0] > '9' ||
            line[1] < '0' || line[1] > '9' ||
            line[2] < '0' || line[2] > '9')
            return -1;
        code = (line[0] - '0') * 100 + (line[1] - '0') * 10 +
               (line[2] - '0');
        if (!first_code)
            first_code = code;
        if (used < 4 || line[3] != '-')
            return first_code;
        used = 0;
    }
}

static int smtp_expect(smtp_conn_t *conn, int min_code, int max_code) {
    int code = smtp_read_response(conn);
    return code >= min_code && code <= max_code ? 0 : -1;
}

static int smtp_command(smtp_conn_t *conn, const char *command,
                        int min_code, int max_code) {
    if (smtp_send_text(conn, command) < 0)
        return -1;
    return smtp_expect(conn, min_code, max_code);
}

static void base64_encode(const unsigned char *src, size_t len, char *dst,
                          size_t dst_sz) {
    static const char table[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i = 0;
    size_t used = 0;

    while (i < len && used + 5 < dst_sz) {
        unsigned int value = (unsigned int)src[i++] << 16;
        int count = 1;
        if (i < len) {
            value |= (unsigned int)src[i++] << 8;
            count++;
        }
        if (i < len) {
            value |= src[i++];
            count++;
        }
        dst[used++] = table[(value >> 18) & 0x3f];
        dst[used++] = table[(value >> 12) & 0x3f];
        dst[used++] = count > 1 ? table[(value >> 6) & 0x3f] : '=';
        dst[used++] = count > 2 ? table[value & 0x3f] : '=';
    }
    dst[used] = 0;
}

/* 非 ASCII 头部按 RFC2047 编码，避免中文主题乱码 */
static void header_encode(const char *text, char *out, size_t outsz) {
    const unsigned char *p = (const unsigned char *)text;
    int need = 0;
    char b64[512];

    out[0] = 0;
    if (!text || !text[0])
        return;
    while (*p) {
        if (*p >= 0x80) {
            need = 1;
            break;
        }
        p++;
    }
    if (!need) {
        snprintf(out, outsz, "%s", text);
        return;
    }
    base64_encode((const unsigned char *)text, strlen(text), b64, sizeof(b64));
    snprintf(out, outsz, "=?UTF-8?B?%s?=", b64);
}

static int append_str(char *buf, size_t bufsz, size_t *used,
                      const char *src, size_t len) {
    if (!buf || !used || *used > bufsz || len > bufsz - *used)
        return -1;
    memcpy(buf + *used, src, len);
    *used += len;
    return 0;
}

static int build_data(char *data, size_t data_sz, const char *from,
                      const char *from_name, const char *rcpts,
                      const char *subject, const char *body) {
    char enc_name[512];
    char enc_subject[512];
    size_t used = 0;
    size_t i;
    int line_start = 1;
    int n;

    header_encode(from_name, enc_name, sizeof(enc_name));
    header_encode(subject, enc_subject, sizeof(enc_subject));
    if (enc_name[0])
        n = snprintf(data, data_sz, "From: %s <%s>\r\n", enc_name, from);
    else
        n = snprintf(data, data_sz, "From: %s\r\n", from);
    if (n <= 0 || (size_t)n >= data_sz)
        return -1;
    used = (size_t)n;
    n = snprintf(data + used, data_sz - used,
                 "To: %s\r\n"
                 "Subject: %s\r\n"
                 "MIME-Version: 1.0\r\n"
                 "Content-Type: text/plain; charset=UTF-8\r\n"
                 "Content-Transfer-Encoding: 8bit\r\n"
                 "\r\n",
                 rcpts, enc_subject);
    if (n <= 0 || (size_t)n >= data_sz - used)
        return -1;
    used += (size_t)n;
    for (i = 0; body && body[i]; i++) {
        char ch = body[i];
        if (line_start && ch == '.') {
            if (append_str(data, data_sz, &used, ".", 1) < 0)
                return -1;
        }
        if (ch == '\r') {
            if (body[i + 1] == '\n')
                i++;
            if (append_str(data, data_sz, &used, "\r\n", 2) < 0)
                return -1;
            line_start = 1;
        } else if (ch == '\n') {
            if (append_str(data, data_sz, &used, "\r\n", 2) < 0)
                return -1;
            line_start = 1;
        } else {
            if (append_str(data, data_sz, &used, &ch, 1) < 0)
                return -1;
            line_start = 0;
        }
    }
    if (!line_start && append_str(data, data_sz, &used, "\r\n", 2) < 0)
        return -1;
    if (append_str(data, data_sz, &used, ".\r\n", 3) < 0)
        return -1;
    return (int)used;
}

static int value_safe(const char *value) {
    const unsigned char *p = (const unsigned char *)value;

    if (!value || !value[0])
        return 0;
    while (*p) {
        if (*p == '\r' || *p == '\n' || *p < 0x20 || *p == 0x7f)
            return 0;
        p++;
    }
    return 1;
}

/* 收件人按逗号/分号/换行拆分，返回数量并写入 rcpt/joined */
static int split_rcpt(const char *list, char rcpt[][128], int max,
                      char *joined, size_t joined_sz) {
    int count = 0;
    size_t j = 0;
    const char *p = list;

    joined[0] = 0;
    while (p && *p && count < max) {
        char addr[128];
        size_t used = 0;

        while (*p && (*p == ',' || *p == ';' || *p == ' ' || *p == '\t' ||
                      *p == '\r' || *p == '\n'))
            p++;
        while (*p && *p != ',' && *p != ';' && *p != '\r' && *p != '\n' &&
               *p != ' ' && *p != '\t') {
            if (used + 1 < sizeof(addr))
                addr[used++] = *p;
            p++;
        }
        addr[used] = 0;
        if (!used)
            break;
        if (strchr(addr, '@') == NULL)
            continue;
        snprintf(rcpt[count], 128, "%s", addr);
        count++;
        if (j) {
            if (j + 2 >= joined_sz)
                break;
            joined[j++] = ',';
        }
        if (j + used >= joined_sz)
            used = joined_sz - j - 1;
        memcpy(joined + j, addr, used);
        j += used;
        joined[j] = 0;
    }
    return count;
}

int sw_mail_send(const char *host, const char *port, const char *security,
                 const char *user, const char *password,
                 const char *from, const char *from_name,
                 const char *to_list, const char *subject, const char *body,
                 char *err, size_t errsz) {
    smtp_conn_t conn;
    char port_buf[16];
    char command[768];
    char encoded[512];
    char rcpts[MAIL_MAX_RCPT][128];
    char joined[512];
    char *data = NULL;
    const char *mode = security && security[0] ? security : "ssl";
    const char *connect_port = port;
    int rcpt_count;
    int data_len;
    int i;
    int rc = -1;

    if (err && errsz)
        err[0] = 0;
    if (!value_safe(host) || !value_safe(from) || !to_list ||
        (user && user[0] && !value_safe(user)) ||
        (password && password[0] && !value_safe(password)) ||
        (from_name && from_name[0] && !value_safe(from_name)) ||
        (subject && subject[0] && !value_safe(subject))) {
        set_err(err, errsz, "邮件配置包含非法字符");
        return -1;
    }
    if (strcmp(mode, "none") == 0 || strcmp(mode, "plain") == 0)
        mode = "plain";
    else if (strcmp(mode, "ssl") == 0 || strcmp(mode, "smtps") == 0)
        mode = "tls";
    else if (strcmp(mode, "tls") == 0 || strcmp(mode, "starttls") == 0)
        mode = "starttls";
    else {
        set_err(err, errsz, "不支持的加密方式");
        return -1;
    }
    if (!connect_port || !connect_port[0]) {
        snprintf(port_buf, sizeof(port_buf), "%s",
                 strcmp(mode, "tls") == 0 ? "465" :
                 (strcmp(mode, "plain") == 0 ? "25" : "587"));
        connect_port = port_buf;
    }
    rcpt_count = split_rcpt(to_list, rcpts, MAIL_MAX_RCPT, joined,
                            sizeof(joined));
    if (rcpt_count <= 0) {
        set_err(err, errsz, "收件人地址无效");
        return -1;
    }
    data = (char *)malloc(MAIL_BUF_MAX);
    if (!data) {
        set_err(err, errsz, "内存不足");
        return -1;
    }

    memset(&conn, 0, sizeof(conn));
    alice_transport_init(&conn.transport);
    if (alice_transport_connect(&conn.transport, host, connect_port, 15) < 0) {
        set_err(err, errsz, "连接 SMTP 服务器失败");
        goto cleanup;
    }
    if (strcmp(mode, "tls") == 0 &&
        alice_transport_start_tls(&conn.transport, host) < 0) {
        set_err(err, errsz, "SSL 握手失败");
        goto cleanup;
    }
    if (smtp_expect(&conn, 200, 399) < 0) {
        set_err(err, errsz, "SMTP 服务器无响应");
        goto cleanup;
    }
    if (smtp_send_text(&conn, "EHLO smswebhook\r\n") < 0) {
        set_err(err, errsz, "发送 EHLO 失败");
        goto cleanup;
    }
    {
        int code = smtp_read_response(&conn);
        if (code < 200 || code > 299) {
            if (smtp_command(&conn, "HELO smswebhook\r\n", 200, 299) < 0) {
                set_err(err, errsz, "SMTP 握手失败");
                goto cleanup;
            }
        }
    }
    if (strcmp(mode, "starttls") == 0) {
        if (smtp_command(&conn, "STARTTLS\r\n", 200, 299) < 0) {
            set_err(err, errsz, "服务器不支持 STARTTLS");
            goto cleanup;
        }
        if (alice_transport_start_tls(&conn.transport, host) < 0) {
            set_err(err, errsz, "STARTTLS 握手失败");
            goto cleanup;
        }
        if (smtp_command(&conn, "EHLO smswebhook\r\n", 200, 299) < 0) {
            set_err(err, errsz, "TLS 后 EHLO 失败");
            goto cleanup;
        }
    }
    if (user && user[0]) {
        if (smtp_command(&conn, "AUTH LOGIN\r\n", 300, 399) < 0) {
            set_err(err, errsz, "服务器不支持 AUTH LOGIN");
            goto cleanup;
        }
        base64_encode((const unsigned char *)user, strlen(user), encoded,
                      sizeof(encoded));
        snprintf(command, sizeof(command), "%s\r\n", encoded);
        if (smtp_command(&conn, command, 300, 399) < 0) {
            set_err(err, errsz, "用户名被拒绝");
            goto cleanup;
        }
        base64_encode((const unsigned char *)(password ? password : ""),
                      password ? strlen(password) : 0, encoded,
                      sizeof(encoded));
        snprintf(command, sizeof(command), "%s\r\n", encoded);
        if (smtp_command(&conn, command, 200, 399) < 0) {
            set_err(err, errsz, "授权码或密码错误");
            goto cleanup;
        }
    }
    snprintf(command, sizeof(command), "MAIL FROM:<%s>\r\n", from);
    if (smtp_command(&conn, command, 200, 299) < 0) {
        set_err(err, errsz, "发件人被拒绝");
        goto cleanup;
    }
    for (i = 0; i < rcpt_count; i++) {
        snprintf(command, sizeof(command), "RCPT TO:<%s>\r\n", rcpts[i]);
        if (smtp_command(&conn, command, 200, 299) < 0) {
            set_err(err, errsz, "收件人被拒绝");
            goto cleanup;
        }
    }
    if (smtp_command(&conn, "DATA\r\n", 300, 399) < 0) {
        set_err(err, errsz, "服务器拒绝 DATA");
        goto cleanup;
    }
    data_len = build_data(data, MAIL_BUF_MAX, from, from_name, joined,
                          subject, body);
    if (data_len < 0 ||
        smtp_conn_write(&conn, (unsigned char *)data, (size_t)data_len) < 0) {
        set_err(err, errsz, "发送邮件内容失败");
        goto cleanup;
    }
    if (smtp_expect(&conn, 200, 299) < 0) {
        set_err(err, errsz, "邮件被服务器拒收");
        goto cleanup;
    }
    smtp_send_text(&conn, "QUIT\r\n");
    rc = 0;

cleanup:
    free(data);
    alice_transport_close(&conn.transport);
    return rc;
}
