#include <errno.h>
#include <netdb.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

static int connect_unix(const char *path)
{
    struct sockaddr_un address = {0};
    if (strlen(path) >= sizeof(address.sun_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    address.sun_family = AF_UNIX;
    strcpy(address.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0 && connect(fd, (struct sockaddr *)&address, sizeof(address))) {
        close(fd);
        return -1;
    }
    return fd;
}

static int connect_tcp(const char *host, const char *port)
{
    struct addrinfo hints = {.ai_socktype = SOCK_STREAM, .ai_family = AF_UNSPEC};
    struct addrinfo *addresses = NULL;
    int error = getaddrinfo(host, port, &hints, &addresses);
    if (error) {
        fprintf(stderr, "%s\n", gai_strerror(error));
        return -1;
    }
    int fd = -1;
    for (struct addrinfo *address = addresses; address; address = address->ai_next) {
        fd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (fd >= 0) {
            if (!connect(fd, address->ai_addr, address->ai_addrlen))
                break;
            close(fd);
            fd = -1;
        }
    }
    freeaddrinfo(addresses);
    return fd;
}

static int send_all(int fd, const char *text, size_t length)
{
    while (length) {
        ssize_t result = write(fd, text, length);
        if (result < 0 && errno == EINTR)
            continue;
        if (result <= 0)
            return 0;
        text += result;
        length -= (size_t)result;
    }
    return 1;
}

int main(int argc, char **argv)
{
    const char *unix_path = NULL, *host = "127.0.0.1", *port = "8080", *authority = NULL;
    const char *method = "GET", *path = "/api/v1/status";
    int option;
    while ((option = getopt(argc, argv, "s:H:p:A:")) != -1) {
        switch (option) {
        case 's': unix_path = optarg; break;
        case 'H': host = optarg; break;
        case 'p': port = optarg; break;
        case 'A': authority = optarg; break;
        default: goto usage;
        }
    }
    if (optind + 1 != argc)
        goto usage;
    const char *command = argv[optind];
    if (!strcmp(command, "join-open")) {
        method = "POST";
        path = "/api/v1/join-window";
    } else if (!strcmp(command, "join-close")) {
        method = "DELETE";
        path = "/api/v1/join-window";
    } else if (!strcmp(command, "join-status")) {
        path = "/api/v1/join-window";
    } else if (strcmp(command, "status")) {
        goto usage;
    }
    char target[256];
    if (!authority) {
        int n = unix_path ? snprintf(target, sizeof(target), "localhost") :
            snprintf(target, sizeof(target), strchr(host, ':') ? "[%s]:%s" : "%s:%s", host, port);
        if (n <= 0 || (size_t)n >= sizeof(target))
            goto usage;
        authority = target;
    }
    if (strlen(authority) >= sizeof(target) || strpbrk(authority, "\r\n"))
        goto usage;
    int fd = unix_path ? connect_unix(unix_path) : connect_tcp(host, port);
    if (fd < 0) {
        perror("connect");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    struct timeval deadline = {5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &deadline, sizeof(deadline));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &deadline, sizeof(deadline));
    char request[512];
    int n = snprintf(request, sizeof(request), "%s %s HTTP/1.1\r\nHost: %s\r\n"
        "Connection: close\r\n%s", method, path, authority,
        !strcmp(method, "POST") ? "Content-Type: application/json\r\nContent-Length: 2\r\n\r\n{}" : "\r\n");
    if (n < 0 || (size_t)n >= sizeof(request) || !send_all(fd, request, (size_t)n)) {
        fprintf(stderr, "cannot send request\n");
        close(fd);
        return 1;
    }
    char buffer[8192];
    size_t used = 0;
    while (used < sizeof(buffer) - 1) {
        ssize_t count = read(fd, buffer + used, sizeof(buffer) - 1 - used);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0) {
            perror("read");
            close(fd);
            return 1;
        }
        if (!count)
            break;
        used += (size_t)count;
    }
    close(fd);
    buffer[used] = 0;
    char *body = strstr(buffer, "\r\n\r\n");
    int status;
    if (!body || sscanf(buffer, "HTTP/%*s %d", &status) != 1 ||
        used == sizeof(buffer) - 1) {
        fprintf(stderr, "invalid or oversized HTTP reply\n");
        return 1;
    }
    puts(body + 4);
    return status < 200 || status >= 300;

usage:
    fprintf(stderr, "usage: zigharborctl [-s SOCKET | -H HOST -p PORT] [-A AUTHORITY] "
        "{status|join-status|join-open|join-close}\n");
    return 2;
}
