#ifndef SMSWEBHOOK_WEBHOOK_H
#define SMSWEBHOOK_WEBHOOK_H

#include <stddef.h>

#define SW_PAYLOAD_MAX 8192

const char *sw_platform_normalize(const char *platform);
const char *sw_platform_detect(const char *url);
const char *sw_platform_label(const char *platform);

int sw_webhook_build(const char *url, const char *platform, const char *text,
                     const char *secret, const char *token,
                     const char *chat_id,
                     const char *custom_ctype, const char *custom_body,
                     char *url_out, size_t url_sz,
                     char *payload, size_t payload_sz,
                     char *ctype, size_t ctype_sz);

int sw_webhook_send(const char *url, const char *platform, const char *text,
                    const char *secret, const char *token,
                    const char *chat_id,
                    const char *custom_ctype, const char *custom_body,
                    const char *verify_key, const char *verify_value,
                    char *err, size_t errsz);

#endif
