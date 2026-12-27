#ifndef ZH_HTTP_H
#define ZH_HTTP_H

#include <stddef.h>

struct zh_http_request {
    const char *method, *path, *host, *origin, *content_type, *accept;
    const char *protocol, *api_key, *body;
    size_t body_size;
    int unix_listener, loopback_peer;
};

struct zh_http_response {
    unsigned status;
    const char *content_type;
    char *body;
    size_t size;
    const char *allow, *disposition;
};

typedef void (*zh_http_handler)(void *, const struct zh_http_request *,
    struct zh_http_response *);

struct zh_http_server;
struct zh_http_server *zh_http_listen(const char *address, unsigned port,
    const char *unix_path, unsigned unix_mode, zh_http_handler, void *);
void zh_http_stop(struct zh_http_server *);
void zh_http_run(struct zh_http_server *);
int zh_http_socket_mode(struct zh_http_server *, unsigned);
void zh_http_text(struct zh_http_response *, unsigned, const char *);

#endif
