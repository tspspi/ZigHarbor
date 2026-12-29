#ifndef ZH_APP_H
#define ZH_APP_H

#include "http.h"
#include "mqtt.h"
#include "radio.h"

struct zh_app {
    struct zh_config config;
    struct zh_registry registry;
    struct zh_radio radio;
    struct zh_mqtt *mqtt, *retired;
    struct zh_http_server *tcp, *local;
    const char *config_path;
    unsigned mqtt_generation;
    uint64_t next_flush, next_publish, reload_generation;
    int64_t wall_ms;
    char reload_error[192];
    struct {
        char host[256];
        unsigned port;
        char topic[2 * ZH_TOPIC + 32];
    } retained_cleanup[ZH_MAX_NODES * 2];
    size_t cleanup_count;
    uint64_t cleanup_ticket, next_ticket;
    size_t cleanup_pending;
    bool cleanup_dirty;
    bool restore_pending;
    uint64_t next_restore;
    char restore_error[128];
};

void zh_app_dispatch(void *, const struct zh_http_request *, struct zh_http_response *);
void zh_app_observe(void *, struct zh_node *, bool changed, bool low_warning);
void zh_app_mqtt_tick(struct zh_app *);
void zh_app_load_cleanup(struct zh_app *);
int zh_app_queue_cleanup(struct zh_app *, const struct zh_mqtt_config *,
    const struct zh_node *);
int zh_app_save_cleanup(struct zh_app *);

#endif
