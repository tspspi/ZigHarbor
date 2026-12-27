#ifndef ZH_MQTT_H
#define ZH_MQTT_H

#include <stdbool.h>
#include <stdint.h>
#include "config.h"

struct zh_mqtt;
struct zh_mqtt_status {
    bool online;
    unsigned generation;
    unsigned drops;
    uint64_t acknowledged;
    char error[128];
};

int zh_mqtt_global_init(void);
void zh_mqtt_global_cleanup(void);
struct zh_mqtt *zh_mqtt_start(const struct zh_mqtt_config *, bool paused);
void zh_mqtt_resume(struct zh_mqtt *);
void zh_mqtt_retire(struct zh_mqtt *);
bool zh_mqtt_done(struct zh_mqtt *);
void zh_mqtt_free(struct zh_mqtt *);
struct zh_mqtt_status zh_mqtt_status(struct zh_mqtt *);
bool zh_mqtt_publish(struct zh_mqtt *, const char *topic, const char *text, int qos,
    bool retain);
bool zh_mqtt_clear_retained(struct zh_mqtt *, const char *topic, uint64_t ticket);

#endif
