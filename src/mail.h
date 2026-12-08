#ifndef SMSWEBHOOK_MAIL_H
#define SMSWEBHOOK_MAIL_H

#include <stddef.h>

/* 通过 SMTP 发送纯文本邮件，收件人可用逗号/分号/换行分隔。 */
int sw_mail_send(const char *host, const char *port, const char *security,
                 const char *user, const char *password,
                 const char *from, const char *from_name,
                 const char *to_list, const char *subject, const char *body,
                 char *err, size_t errsz);

#endif
