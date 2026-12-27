#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

static int ephemeral_port(unsigned *port)
{
    struct sockaddr_in address = {0};
    address.sin_family = AF_INET;
    inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;

    socklen_t length = sizeof(address);
    if (bind(fd, (struct sockaddr *)&address, length) ||
        getsockname(fd, (struct sockaddr *)&address, &length)) {
        perror("select loopback test port");
        close(fd);
        return -1;
    }
    *port = ntohs(address.sin_port);
    return fd;
}

int main(void)
{
    unsigned http, mqtt;
    int first = ephemeral_port(&http);
    if (first < 0)
        return 1;
    int second = ephemeral_port(&mqtt);
    if (second < 0) {
        close(first);
        return 1;
    }
    printf("%u %u\n", http, mqtt);
    close(second);
    close(first);
    return 0;
}
