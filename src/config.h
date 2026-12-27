#ifndef ZH_CONFIG_H
#define ZH_CONFIG_H

#include <stddef.h>
#include "json.h"

enum {
    ZH_PATH = 512, ZH_TOPIC = 128, ZH_MAX_KEYS = 16,
    ZH_CONFIG_READ = 1, ZH_CONFIG_WRITE = 2,
    ZH_DEVICE_READ = 4, ZH_DEVICE_WRITE = 8
};

struct zh_key {
    char name[64];
    char secret[128];
    unsigned grants;
};

enum zh_network_mode { ZH_NETWORK_KNOWN, ZH_NETWORK_ADOPT, ZH_NETWORK_FORM };

struct zh_network_config {
    enum zh_network_mode mode;
    char coordinator[17], extended_pan[17];
    int pan_id, channel;
};

struct zh_serial_config {
    char path[ZH_PATH];
    char usb_serial[128];
    char serial_alias_dir[ZH_PATH];
    char parity[8];
    int baud, data_bits, stop_bits, flow_control;
    int simulated;
    int simulation_period_ms;
    struct zh_network_config network;
};

struct zh_mqtt_config {
    char host[256], client_id[128], base_topic[ZH_TOPIC];
    char username[128], password[256], cafile[ZH_PATH];
    int port, retain_state;
};

struct zh_http_config {
    char address[64], unix_socket[ZH_PATH], allowed_host[256];
    unsigned socket_mode;
    int port, mcp_enabled;
    size_t key_count;
    struct zh_key keys[ZH_MAX_KEYS];
};

struct zh_config {
    char state_dir[ZH_PATH], web_dir[ZH_PATH];
    struct zh_serial_config serial;
    struct zh_mqtt_config mqtt;
    struct zh_http_config http;
};

int zh_config_read(const char *, struct zh_config *, char *error, size_t);
int zh_network_settings(const cJSON *, struct zh_network_config *);
int zh_config_write_mqtt_prefs(const char *, const char *, int);
unsigned zh_key_grants(const struct zh_http_config *, const char *secret);

#endif
