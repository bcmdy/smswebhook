#ifndef SMSWEBHOOK_CONFIG_H
#define SMSWEBHOOK_CONFIG_H

#include <stddef.h>

#define SW_VERSION "1.0.0"
#define SW_MAX_TARGETS 4
#define SW_DEFAULT_CONF "/mnt/userdata/etc_rw/smswebhook.conf"
#define SW_DEFAULT_DB "/mnt/userdata/etc_rw/sms.db"
#define SW_DEFAULT_PORT 32095

typedef struct {
    int enabled;
    char name[64];
    char platform[16];
    char webhook[512];
    char secret[128];
    char token[256];
    char chat_id[64];
    char ctype[128];
    char body[1024];
    int verify;
    char vkey[32];
    char vval[16];
    int added;
} sw_target_t;

typedef struct {
    int enabled;
    int listen_port;
    int interval;
    int keep_sms;
    int baseline;
    int baseline_done;
    char sms_db[256];
    char msisdn[64];
    char headtxt[128];
    char tailtxt[128];
    char filter[256];
    int mail_enabled;
    char mail_host[128];
    char mail_port[8];
    char mail_security[16];
    char mail_from[128];
    char mail_from_name[64];
    char mail_password[128];
    char mail_to[512];
    char mail_subject[128];
    long long last_id;
    sw_target_t targets[SW_MAX_TARGETS];
} sw_config_t;

void sw_config_defaults(sw_config_t *cfg);
int sw_config_load(sw_config_t *cfg, const char *path);
int sw_config_save(const sw_config_t *cfg, const char *path);

#endif
