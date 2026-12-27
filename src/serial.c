/* Expose the platform's termios baud rates and hardware-flow-control flags. */
#ifdef __FreeBSD__
#undef _POSIX_C_SOURCE
#undef _XOPEN_SOURCE
#endif
#ifdef __linux__
#define _DEFAULT_SOURCE
#endif
#include "radio.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#ifdef __FreeBSD__
#include <sys/sysctl.h>
#endif
#ifdef __linux__
#include <dirent.h>
#include <stdlib.h>
#include <sys/stat.h>
#endif

#ifdef __linux__
static int serial_matches(char *path, const char *serial)
{
    size_t root = strlen("/sys/devices");
    while (strlen(path) > root) {
        char attribute[ZH_PATH];
        int n = snprintf(attribute, sizeof(attribute), "%s/serial", path);
        if (n > 0 && (size_t)n < sizeof(attribute)) {
            FILE *file = fopen(attribute, "r");
            if (file) {
                char value[128];
                int found = fgets(value, sizeof(value), file) != NULL;
                fclose(file);
                if (found) {
                    value[strcspn(value, "\r\n")] = 0;
                    return !strcmp(serial, value);
                }
            }
        }
        char *slash = strrchr(path, '/');
        if (!slash)
            break;
        *slash = 0;
    }
    return 0;
}

static int linux_resolve(const char *serial, char *out, size_t capacity)
{
    DIR *dir = opendir("/sys/class/tty");
    if (!dir)
        return 0;
    unsigned matches = 0;
    const struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (entry->d_name[0] == '.')
            continue;
        char link[ZH_PATH];
        int n = snprintf(link, sizeof(link), "/sys/class/tty/%s/device", entry->d_name);
        if (n <= 0 || (size_t)n >= sizeof(link))
            continue;
        char *path = realpath(link, NULL);
        if (path && serial_matches(path, serial)) {
            if (++matches == 1) {
                n = snprintf(out, capacity, "/dev/%s", entry->d_name);
                if (n <= 0 || (size_t)n >= capacity)
                    ++matches;
            }
        }
        free(path);
        if (matches > 1)
            break;
    }
    closedir(dir);
    if (matches != 1)
        errno = matches ? EEXIST : ENOENT;
    return matches == 1;
}
#endif

#ifdef __FreeBSD__
static int freebsd_resolve(const char *serial, char *out, size_t capacity)
{
    char serial_token[144];
    snprintf(serial_token, sizeof(serial_token), " sernum=\"%s\"", serial);
    int matched = 0, resolved = 0;
    for (unsigned unit = 0; unit < 128; ++unit) {
        char name[64], identity[1024];
        size_t length = sizeof(identity) - 1;
        snprintf(name, sizeof(name), "dev.uslcom.%u.%%pnpinfo", unit);
        if (sysctlbyname(name, identity, &length, NULL, 0) || !length)
            continue;
        identity[length] = 0;
        char *token = strstr(identity, serial_token);
        if (!token || (token[strlen(serial_token)] && token[strlen(serial_token)] != ' '))
            continue;
        if (++matched > 1) {
            errno = EEXIST;
            return -1;
        }
        const char *tty = strstr(identity, " ttyname=U");
        const char *ports = strstr(identity, " ttyports=1");
        if (!tty || !ports || (ports[11] && ports[11] != ' '))
            continue;
        tty += strlen(" ttyname=U");
        size_t digits = strspn(tty, "0123456789");
        if (!digits || digits > 9 || (tty[digits] && tty[digits] != ' '))
            continue;
        int n = snprintf(out, capacity, "/dev/cuaU%.*s", (int)digits, tty);
        if (n > 0 && (size_t)n < capacity)
            resolved = 1;
    }
    return resolved;
}
#endif

int zh_serial_open(const struct zh_serial_config *cfg)
{
    char path[ZH_PATH + 128];
    if (cfg->usb_serial[0]) {
#ifdef __linux__
        if (!linux_resolve(cfg->usb_serial, path, sizeof(path)))
            return -1;
#else
        int resolved = 0;
#ifdef __FreeBSD__
        resolved = freebsd_resolve(cfg->usb_serial, path, sizeof(path));
        if (resolved < 0)
            return -1;
#endif
        int n = resolved ? 0 : snprintf(path, sizeof(path), "%s/%s",
            cfg->serial_alias_dir, cfg->usb_serial);
        if (n < 0 || (size_t)n >= sizeof(path)) {
            errno = ENAMETOOLONG;
            return -1;
        }
#endif
    } else {
        strcpy(path, cfg->path);
    }
    int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;
    struct termios mode;
    if (tcgetattr(fd, &mode))
        goto fail;
    mode.c_iflag = 0;
    mode.c_oflag = 0;
    mode.c_lflag = 0;
    mode.c_cflag &= ~(CSIZE | PARENB | PARODD | CSTOPB);
#ifdef CRTSCTS
    mode.c_cflag &= ~CRTSCTS;
    if (cfg->flow_control)
        mode.c_cflag |= CRTSCTS;
#else
    if (cfg->flow_control) {
        errno = ENOTSUP;
        goto fail;
    }
#endif
    mode.c_cflag |= CREAD | CLOCAL | (cfg->data_bits == 7 ? CS7 : CS8);
    if (cfg->stop_bits == 2)
        mode.c_cflag |= CSTOPB;
    if (strcmp(cfg->parity, "none"))
        mode.c_cflag |= PARENB;
    if (!strcmp(cfg->parity, "odd"))
        mode.c_cflag |= PARODD;
    mode.c_cc[VMIN] = 1;
    mode.c_cc[VTIME] = 0;
    speed_t speed;
    switch (cfg->baud) {
    case 9600: speed = B9600; break;
    case 19200: speed = B19200; break;
    case 38400: speed = B38400; break;
    case 57600: speed = B57600; break;
    case 115200: speed = B115200; break;
    case 230400: speed = B230400; break;
    default: errno = EINVAL; goto fail;
    }
    if (cfsetispeed(&mode, speed) || cfsetospeed(&mode, speed) ||
        tcsetattr(fd, TCSANOW, &mode) || tcflush(fd, TCIOFLUSH))
        goto fail;
    return fd;

fail:
    {
        int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
}
