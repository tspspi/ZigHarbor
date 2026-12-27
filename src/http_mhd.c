#include "http.h"
#include "config.h"
#include "json.h"

#include <microhttpd.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

struct zh_http_server {
    struct MHD_Daemon *daemon;
    zh_http_handler handler;
    void *context;
    char unix_path[ZH_PATH];
    struct stat identity;
};

struct incoming {
    char *body;
    size_t used, capacity;
    int oversized;
};

static const char *header(struct MHD_Connection *connection, const char *name)
{
    return MHD_lookup_connection_value(connection, MHD_HEADER_KIND, name);
}

static int loopback_peer(struct MHD_Connection *connection)
{
    const union MHD_ConnectionInfo *info =
        MHD_get_connection_info(connection, MHD_CONNECTION_INFO_CLIENT_ADDRESS);
    if (!info || !info->client_addr)
        return 0;
    const struct sockaddr *peer = info->client_addr;
    if (peer->sa_family == AF_INET) {
        const struct sockaddr_in *address = (const struct sockaddr_in *)peer;
        return (ntohl(address->sin_addr.s_addr) >> 24) == 127;
    }
    if (peer->sa_family == AF_INET6) {
        const struct sockaddr_in6 *address = (const struct sockaddr_in6 *)peer;
        return IN6_IS_ADDR_LOOPBACK(&address->sin6_addr) ||
            (IN6_IS_ADDR_V4MAPPED(&address->sin6_addr) && address->sin6_addr.s6_addr[12] == 127);
    }
    return 0;
}

static enum MHD_Result query_key(void *context, enum MHD_ValueKind kind,
    const char *key, const char *value)
{
    (void)kind;
    (void)value;
    if (key && !strcmp(key, "api_key"))
        ++*(unsigned *)context;
    return MHD_YES;
}

static enum MHD_Result handle(void *context, struct MHD_Connection *connection,
    const char *url, const char *method, const char *version,
    const char *upload, size_t *upload_size, void **request_context)
{
    (void)version;
    struct zh_http_server *server = context;
    struct incoming *incoming = *request_context;
    if (!incoming) {
        incoming = calloc(1, sizeof(*incoming));
        if (!incoming)
            return MHD_NO;
        *request_context = incoming;
        return MHD_YES;
    }
    if (*upload_size) {
        size_t size = *upload_size;
        size_t limit = !strcmp(url, "/api/v1/restore") ? ZH_BUNDLE_LIMIT : ZH_JSON_LIMIT;
        if (size > limit - incoming->used)
            incoming->oversized = 1;
        if (!incoming->oversized) {
            if (incoming->used + size + 1 > incoming->capacity) {
                size_t capacity = incoming->capacity ? incoming->capacity * 2 : 1024;
                if (capacity < incoming->used + size + 1)
                    capacity = incoming->used + size + 1;
                if (capacity > limit + 1)
                    capacity = limit + 1;
                char *body = realloc(incoming->body, capacity);
                if (!body)
                    return MHD_NO;
                incoming->body = body;
                incoming->capacity = capacity;
            }
            memcpy(incoming->body + incoming->used, upload, size);
            incoming->used += size;
            incoming->body[incoming->used] = 0;
        }
        *upload_size = 0;
        return MHD_YES;
    }

    struct zh_http_response reply = {0};
    unsigned keys = 0;
    MHD_get_connection_values(connection, MHD_GET_ARGUMENT_KIND, query_key, &keys);
    if (incoming->oversized) {
        zh_http_text(&reply, 413, "{\"error\":\"request body too large\"}");
    } else {
        struct zh_http_request request = {
            .method = method, .path = url, .host = header(connection, "Host"),
            .origin = header(connection, "Origin"), .content_type = header(connection, "Content-Type"),
            .accept = header(connection, "Accept"), .protocol = header(connection, "MCP-Protocol-Version"),
            .api_key = keys == 1 ? MHD_lookup_connection_value(connection, MHD_GET_ARGUMENT_KIND,
                "api_key") : NULL,
            .body = incoming->body, .body_size = incoming->used,
            .unix_listener = server->unix_path[0] != 0,
            .loopback_peer = loopback_peer(connection)
        };
        server->handler(server->context, &request, &reply);
    }
    struct MHD_Response *response = MHD_create_response_from_buffer(reply.size,
        reply.body ? reply.body : (void *)"", MHD_RESPMEM_MUST_COPY);
    free(reply.body);
    if (!response)
        return MHD_NO;
    if (reply.content_type)
        MHD_add_response_header(response, "Content-Type", reply.content_type);
    if (reply.allow)
        MHD_add_response_header(response, "Allow", reply.allow);
    if (reply.disposition)
        MHD_add_response_header(response, "Content-Disposition", reply.disposition);
    MHD_add_response_header(response, "Cache-Control", "no-store");
    MHD_add_response_header(response, "X-Content-Type-Options", "nosniff");
    MHD_add_response_header(response, "Content-Security-Policy",
        "default-src 'self'; frame-ancestors 'none'; base-uri 'none'");
    enum MHD_Result result = MHD_queue_response(connection,
        reply.status ? reply.status : 500, response);
    MHD_destroy_response(response);
    return result;
}

static void complete(void *context, struct MHD_Connection *connection,
    void **request_context, enum MHD_RequestTerminationCode result)
{
    (void)context;
    (void)connection;
    (void)result;
    struct incoming *incoming = *request_context;
    if (incoming) {
        free(incoming->body);
        free(incoming);
    }
}

static int stale_socket(const char *path, const struct sockaddr_un *address)
{
    struct stat before, after;
    if (lstat(path, &before) || !S_ISSOCK(before.st_mode) || before.st_uid != geteuid())
        return 0;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return 0;
    if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0) {
        close(fd);
        return 0;
    }
    int connected = connect(fd, (const struct sockaddr *)address, sizeof(*address));
    int error = errno;
    close(fd);
    if (!connected || error != ECONNREFUSED || lstat(path, &after) ||
        before.st_dev != after.st_dev || before.st_ino != after.st_ino)
        return 0;
    return !unlink(path);
}

static int bind_unix(struct zh_http_server *server, const char *path, unsigned mode)
{
    struct sockaddr_un address;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(address.sun_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    strcpy(address.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        close(fd);
        return -1;
    }
    mode_t previous = umask(0777);
    int result = bind(fd, (struct sockaddr *)&address, sizeof(address));
    if (result && errno == EADDRINUSE && stale_socket(path, &address))
        result = bind(fd, (struct sockaddr *)&address, sizeof(address));
    umask(previous);
    if (result) {
        close(fd);
        return -1;
    }
    strcpy(server->unix_path, path);
    if (lstat(path, &server->identity) || chmod(path, (mode_t)mode) || listen(fd, 32)) {
        close(fd);
        return -1;
    }
    return fd;
}

struct zh_http_server *zh_http_listen(const char *address, unsigned port,
    const char *unix_path, unsigned unix_mode, zh_http_handler handler, void *context)
{
    struct zh_http_server *server = calloc(1, sizeof(*server));
    if (!server)
        return NULL;
    server->handler = handler;
    server->context = context;
    unsigned flags = 0;
    if (unix_path) {
        int fd = bind_unix(server, unix_path, unix_mode);
        if (fd >= 0) {
            server->daemon = MHD_start_daemon(flags, 0, NULL, NULL, handle, server,
                MHD_OPTION_LISTEN_SOCKET, (MHD_socket)fd,
                MHD_OPTION_CONNECTION_LIMIT, 24u,
                MHD_OPTION_CONNECTION_MEMORY_LIMIT, (size_t)32768,
                MHD_OPTION_CONNECTION_TIMEOUT, 10u,
                MHD_OPTION_NOTIFY_COMPLETED, complete, NULL, MHD_OPTION_END);
            /* With LISTEN_SOCKET a successfully started daemon owns the fd. */
        }
    } else {
        struct sockaddr_storage storage;
        memset(&storage, 0, sizeof(storage));
        struct sockaddr_in *v4 = (struct sockaddr_in *)&storage;
        struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)&storage;
        if (inet_pton(AF_INET, address, &v4->sin_addr) == 1) {
            v4->sin_family = AF_INET;
            v4->sin_port = htons((uint16_t)port);
        } else if (inet_pton(AF_INET6, address, &v6->sin6_addr) == 1) {
            flags |= MHD_USE_IPv6;
            v6->sin6_family = AF_INET6;
            v6->sin6_port = htons((uint16_t)port);
        } else {
            free(server);
            errno = EINVAL;
            return NULL;
        }
        server->daemon = MHD_start_daemon(flags, (uint16_t)port, NULL, NULL, handle, server,
            MHD_OPTION_SOCK_ADDR, (struct sockaddr *)&storage,
            MHD_OPTION_CONNECTION_LIMIT, 24u,
            MHD_OPTION_CONNECTION_MEMORY_LIMIT, (size_t)32768,
            MHD_OPTION_CONNECTION_TIMEOUT, 10u,
            MHD_OPTION_NOTIFY_COMPLETED, complete, NULL, MHD_OPTION_END);
    }
    if (!server->daemon) {
        int error = errno ? errno : EIO;
        zh_http_stop(server);
        errno = error;
        return NULL;
    }
    return server;
}

static int owns_socket(const struct zh_http_server *server)
{
    struct stat now;
    return server && server->unix_path[0] && !lstat(server->unix_path, &now) &&
        now.st_dev == server->identity.st_dev && now.st_ino == server->identity.st_ino;
}

int zh_http_socket_mode(struct zh_http_server *server, unsigned mode)
{
    if (!owns_socket(server)) {
        errno = ENOENT;
        return -1;
    }
    return chmod(server->unix_path, (mode_t)mode);
}

void zh_http_stop(struct zh_http_server *server)
{
    if (!server)
        return;
    if (server->daemon)
        MHD_stop_daemon(server->daemon);
    if (owns_socket(server))
        unlink(server->unix_path);
    free(server);
}

void zh_http_run(struct zh_http_server *server)
{
    if (server)
        MHD_run(server->daemon);
}

