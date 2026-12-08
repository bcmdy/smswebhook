#include "httpd.h"

#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define SW_HTTP_HEAD_MAX 8192
#define SW_HTTP_BODY_MAX 16384

static int write_all(int fd, const char *data, size_t len) {
    while (len) {
        ssize_t n = send(fd, data, len, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        data += n;
        len -= (size_t)n;
    }
    return 0;
}

void sw_httpd_reply(int fd, int code, const char *ctype,
                    const char *body, size_t body_len) {
    static const char *const reasons[] = {
        "OK", "Bad Request", "Not Found", "Method Not Allowed",
        "Internal Server Error"
    };
    const char *reason = "OK";
    char header[512];
    int header_len;

    switch (code) {
    case 200: reason = reasons[0]; break;
    case 400: reason = reasons[1]; break;
    case 404: reason = reasons[2]; break;
    case 405: reason = reasons[3]; break;
    case 500: reason = reasons[4]; break;
    default: break;
    }
    header_len = snprintf(header, sizeof(header),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Cache-Control: no-store\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
        "Access-Control-Allow-Headers: Content-Type\r\n"
        "Access-Control-Max-Age: 86400\r\n"
        "Content-Length: %u\r\n"
        "Connection: close\r\n"
        "\r\n",
        code, reason, ctype ? ctype : "text/plain; charset=utf-8",
        (unsigned)body_len);
    if (header_len <= 0 || header_len >= (int)sizeof(header))
        return;
    if (write_all(fd, header, (size_t)header_len) < 0)
        return;
    if (body_len)
        (void)write_all(fd, body, body_len);
}

void sw_httpd_reply_text(int fd, int code, const char *ctype,
                         const char *text) {
    sw_httpd_reply(fd, code, ctype, text ? text : "",
                   text ? strlen(text) : 0);
}

void sw_httpd_reply_json(int fd, int code, const char *json) {
    sw_httpd_reply(fd, code, "application/json; charset=utf-8",
                   json ? json : "{}", json ? strlen(json) : 2);
}

int sw_httpd_open(int port) {
    struct sockaddr_in addr;
    int fd;
    int on = 1;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((unsigned short)port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(fd, 8) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int read_request(int fd, char *buffer, size_t bufsz) {
    size_t used = 0;

    while (used + 1 < bufsz) {
        ssize_t n = recv(fd, buffer + used, bufsz - 1 - used, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            break;
        used += (size_t)n;
        buffer[used] = 0;
        if (strstr(buffer, "\r\n\r\n"))
            return (int)used;
    }
    buffer[used] = 0;
    return (int)used;
}

static void serve_client(int fd, sw_http_handler handler) {
    struct timeval tv;
    char *buffer;
    char method[8] = "";
    char path[512] = "";
    char query[512] = "";
    char *header_end;
    char *line_end;
    char *content_length_text;
    size_t content_length = 0;
    int received;

    tv.tv_sec = 8;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    buffer = (char *)malloc(SW_HTTP_HEAD_MAX + SW_HTTP_BODY_MAX + 1);
    if (!buffer)
        return;
    received = read_request(fd, buffer, SW_HTTP_HEAD_MAX + 1);
    if (received <= 0) {
        free(buffer);
        return;
    }
    header_end = strstr(buffer, "\r\n\r\n");
    if (!header_end) {
        sw_httpd_reply_text(fd, 400, "text/plain; charset=utf-8", "bad request");
        free(buffer);
        return;
    }

    /* 请求行 */
    line_end = strchr(buffer, '\r');
    if (line_end) {
        char *sp1 = strchr(buffer, ' ');
        char *sp2 = sp1 ? strchr(sp1 + 1, ' ') : NULL;
        if (sp1 && sp2) {
            size_t len = (size_t)(sp1 - buffer);
            if (len >= sizeof(method))
                len = sizeof(method) - 1;
            memcpy(method, buffer, len);
            method[len] = 0;
            len = (size_t)(sp2 - sp1 - 1);
            if (len >= sizeof(path))
                len = sizeof(path) - 1;
            memcpy(path, sp1 + 1, len);
            path[len] = 0;
            line_end = strchr(path, '?');
            if (line_end) {
                size_t qlen;
                *line_end = 0;
                qlen = strlen(line_end + 1);
                if (qlen >= sizeof(query))
                    qlen = sizeof(query) - 1;
                memcpy(query, line_end + 1, qlen);
                query[qlen] = 0;
            }
        }
    }
    if (!method[0] || !path[0]) {
        sw_httpd_reply_text(fd, 400, "text/plain; charset=utf-8", "bad request");
        free(buffer);
        return;
    }

    /* 预读 Content-Length 之外的正文 */
    content_length_text = strstr(buffer, "Content-Length:");
    if (!content_length_text)
        content_length_text = strstr(buffer, "content-length:");
    if (content_length_text)
        content_length = (size_t)strtoul(content_length_text + 15, NULL, 10);
    if (content_length >= SW_HTTP_BODY_MAX)
        content_length = SW_HTTP_BODY_MAX - 1;

    {
        size_t have = strlen(header_end + 4);
        size_t total = (size_t)(header_end + 4 - buffer) + have;
        while (have < content_length && total < SW_HTTP_HEAD_MAX + SW_HTTP_BODY_MAX) {
            ssize_t n = recv(fd, buffer + total,
                             SW_HTTP_HEAD_MAX + SW_HTTP_BODY_MAX - total, 0);
            if (n <= 0)
                break;
            total += (size_t)n;
            buffer[total] = 0;
            have = total - (size_t)(header_end + 4 - buffer);
        }
        if (have > content_length)
            have = content_length;
        buffer[(size_t)(header_end + 4 - buffer) + have] = 0;
    }

    handler(fd, method, path, query, header_end + 4);
    free(buffer);
}

void sw_httpd_loop(int listen_fd, sw_http_handler handler,
                   volatile int *stop_flag) {
    while (!*stop_flag) {
        struct pollfd pfd;
        int rc;
        int client;

        memset(&pfd, 0, sizeof(pfd));
        pfd.fd = listen_fd;
        pfd.events = POLLIN;
        rc = poll(&pfd, 1, 300);
        if (rc < 0 && errno != EINTR)
            break;
        if (rc <= 0)
            continue;
        client = accept(listen_fd, NULL, NULL);
        if (client < 0)
            continue;
        serve_client(client, handler);
        close(client);
    }
}
