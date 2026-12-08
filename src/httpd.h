#ifndef SMSWEBHOOK_HTTPD_H
#define SMSWEBHOOK_HTTPD_H

#include <stddef.h>

typedef void (*sw_http_handler)(int fd, const char *method, const char *path,
                                const char *query, const char *body);

int sw_httpd_open(int port);
void sw_httpd_loop(int listen_fd, sw_http_handler handler,
                   volatile int *stop_flag);

void sw_httpd_reply(int fd, int code, const char *ctype,
                    const char *body, size_t body_len);
void sw_httpd_reply_text(int fd, int code, const char *ctype,
                         const char *text);
void sw_httpd_reply_json(int fd, int code, const char *json);

#endif
