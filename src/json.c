#include "json.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int valid_utf8(const unsigned char *p, const unsigned char *end)
{
    while (p < end) {
        unsigned lead = *p++;
        unsigned count;
        unsigned min = 0x80, max = 0xbf;
        if (lead < 0x80)
            continue;
        if (lead >= 0xc2 && lead <= 0xdf) {
            count = 1;
        } else if (lead >= 0xe0 && lead <= 0xef) {
            count = 2;
            if (lead == 0xe0) min = 0xa0;
            if (lead == 0xed) max = 0x9f;
        } else if (lead >= 0xf0 && lead <= 0xf4) {
            count = 3;
            if (lead == 0xf0) min = 0x90;
            if (lead == 0xf4) max = 0x8f;
        } else {
            return 0;
        }
        if ((size_t)(end - p) < count || *p < min || *p > max)
            return 0;
        ++p;
        while (--count) {
            if (*p < 0x80 || *p > 0xbf)
                return 0;
            ++p;
        }
    }
    return 1;
}

static int digit(unsigned char ch)
{
    return ch >= '0' && ch <= '9';
}

static const unsigned char *number_end(const unsigned char *p,
    const unsigned char *end)
{
    if (*p == '-')
        ++p;
    if (p == end || !digit(*p))
        return NULL;
    if (*p++ != '0') {
        while (p < end && digit(*p))
            ++p;
    }
    if (p < end && *p == '.') {
        if (++p == end || !digit(*p))
            return NULL;
        while (p < end && digit(*p))
            ++p;
    }
    if (p < end && (*p == 'e' || *p == 'E')) {
        ++p;
        if (p < end && (*p == '+' || *p == '-'))
            ++p;
        if (p == end || !digit(*p))
            return NULL;
        while (p < end && digit(*p))
            ++p;
    }
    if (p < end && !strchr(" \r\n\t,]}", *p))
        return NULL;
    return p;
}

static int lexical_json(const unsigned char *p, const unsigned char *end, unsigned token_limit)
{
    int in_string = 0;
    unsigned tokens = 0;
    while (p < end) {
        unsigned char ch = *p++;
        if (!in_string) {
            if (digit(ch) || ch == '-') {
                p = number_end(p - 1, end);
                if (!p)
                    return 0;
                continue;
            }
            if (!ch || (ch < 32 && !strchr("\r\n\t", ch)) || ch == '+')
                return 0;
            if (ch == '"' || ch == ',' || ch == '{' || ch == '[') {
                if (++tokens > token_limit)
                    return 0;
            }
            in_string = ch == '"';
        } else if (ch == '"') {
            in_string = 0;
        } else if (ch < 32) {
            return 0;
        } else if (ch == '\\') {
            if (p == end)
                return 0;
            if (*p++ == 'u' && (end - p < 4 || !memcmp(p, "0000", 4)))
                return 0;
        }
    }
    return !in_string;
}

static int check_tree(const cJSON *item)
{
    if (cJSON_IsNumber(item) && !isfinite(item->valuedouble))
        return 0;
    for (const cJSON *child = item->child; child; child = child->next) {
        if (cJSON_IsObject(item)) {
            for (const cJSON *other = item->child; other != child; other = other->next)
                if (!strcmp(child->string, other->string))
                    return 0;
        }
        if (!check_tree(child))
            return 0;
    }
    return 1;
}

static cJSON *parse_json(const char *text, size_t length, size_t limit, unsigned token_limit)
{
    const unsigned char *bytes = (const unsigned char *)text;
    if (!length || length > limit ||
        !valid_utf8(bytes, bytes + length) || !lexical_json(bytes, bytes + length, token_limit))
        return NULL;
    const char *end = NULL;
    cJSON *root = cJSON_ParseWithLengthOpts(text, length, &end, 0);
    if (!root)
        return NULL;
    while (end < text + length && strchr(" \r\n\t", *end))
        ++end;
    if (end != text + length || !check_tree(root)) {
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

cJSON *zh_json_parse(const char *text, size_t length)
{
    return parse_json(text, length, ZH_JSON_LIMIT, 4096);
}

cJSON *zh_json_parse_bundle(const char *text, size_t length)
{
    return parse_json(text, length, ZH_BUNDLE_LIMIT, 8192);
}

static cJSON *read_json(int dirfd, const char *path, size_t limit)
{
    int fd = openat(dirfd, path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return NULL;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
        close(fd);
        errno = EINVAL;
        return NULL;
    }
    char *text = malloc(limit + 1);
    if (!text) {
        close(fd);
        errno = ENOMEM;
        return NULL;
    }
    size_t used = 0;
    while (used <= limit) {
        ssize_t count = read(fd, text + used, limit + 1 - used);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0) {
            int error = errno;
            close(fd);
            free(text);
            errno = error;
            return NULL;
        }
        if (!count)
            break;
        used += (size_t)count;
    }
    close(fd);
    cJSON *root = limit == ZH_BUNDLE_LIMIT ?
        zh_json_parse_bundle(text, used) : zh_json_parse(text, used);
    free(text);
    if (!root)
        errno = EINVAL;
    return root;
}

cJSON *zh_json_read_at(int dirfd, const char *path)
{
    return read_json(dirfd, path, ZH_JSON_LIMIT);
}

cJSON *zh_json_read_bundle_at(int dirfd, const char *path)
{
    return read_json(dirfd, path, ZH_BUNDLE_LIMIT);
}

static int write_all(int fd, const char *text, size_t length)
{
    while (length) {
        ssize_t n = write(fd, text, length);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        text += n;
        length -= (size_t)n;
    }
    return 0;
}

static int write_json(int dirfd, const char *path, const cJSON *root, size_t limit)
{
    char *text = limit == ZH_BUNDLE_LIMIT ? cJSON_PrintUnformatted(root) : cJSON_Print(root);
    if (!text) {
        errno = ENOMEM;
        return -1;
    }
    char temporary[128];
    int result = -1;
    int length = snprintf(temporary, sizeof(temporary), ".%s.tmp", path);
    if (length < 0 || (size_t)length >= sizeof(temporary) ||
        strlen(text) + 1 > limit) {
        errno = EOVERFLOW;
    } else {
        /* The caller holds the state-directory writer lock. */
        int fd = -1;
        if (!unlinkat(dirfd, temporary, 0) || errno == ENOENT)
            fd = openat(dirfd, temporary, O_WRONLY | O_CREAT | O_EXCL |
                O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) {
            int failed = write_all(fd, text, strlen(text)) || write_all(fd, "\n", 1) ||
                fsync(fd);
            int error = errno;
            int closed = close(fd);
            if (failed)
                errno = error;
            if (!failed && !closed && !renameat(dirfd, temporary, dirfd, path))
                result = fsync(dirfd);
            if (result) {
                error = errno;
                unlinkat(dirfd, temporary, 0);
                errno = error;
            }
        }
    }
    int error = errno;
    cJSON_free(text);
    errno = error;
    return result;
}

int zh_json_write_at(int dirfd, const char *path, const cJSON *root)
{
    return write_json(dirfd, path, root, ZH_JSON_LIMIT);
}

int zh_json_write_bundle_at(int dirfd, const char *path, const cJSON *root)
{
    return write_json(dirfd, path, root, ZH_BUNDLE_LIMIT);
}

const cJSON *zh_field(const cJSON *object, const char *key)
{
    return cJSON_GetObjectItemCaseSensitive(object, key);
}

int zh_json_keys(const cJSON *object, const char *const *keys)
{
    if (!cJSON_IsObject(object))
        return 0;
    for (const cJSON *item = object->child; item; item = item->next) {
        const char *const *key = keys;
        while (*key && strcmp(*key, item->string))
            ++key;
        if (!*key)
            return 0;
    }
    return 1;
}

int zh_json_string(const cJSON *object, const char *key, char *out, size_t size)
{
    const cJSON *item = zh_field(object, key);
    if (!item)
        return 1;
    if (!cJSON_IsString(item) || strlen(item->valuestring) >= size)
        return 0;
    strcpy(out, item->valuestring);
    return 1;
}

int zh_json_int(const cJSON *object, const char *key, int *out, int min, int max)
{
    const cJSON *item = zh_field(object, key);
    if (!item)
        return 1;
    if (!cJSON_IsNumber(item) || item->valuedouble != item->valueint ||
        item->valuedouble < min || item->valuedouble > max)
        return 0;
    *out = item->valueint;
    return 1;
}

int zh_json_bool(const cJSON *object, const char *key, int *out)
{
    const cJSON *item = zh_field(object, key);
    if (!item)
        return 1;
    if (!cJSON_IsBool(item))
        return 0;
    *out = cJSON_IsTrue(item);
    return 1;
}

/*@ predicate topic_byte{L}(char *path, integer i) =
      (unsigned char)path[i] >= 32 && path[i] != 127 &&
      path[i] != '+' && path[i] != '#' &&
      (path[i] == '/' ==> path[i+1] != 0 && path[i+1] != '/');
*/

/*@ requires valid_read_string(path);
    requires strlen(path) < (size_t)(-1);
    assigns \nothing;
    ensures \result == 0 || \result == 1;
    ensures \result == 1 ==> strlen(path) > 0 && path[0] != '/' &&
      (\forall integer i; 0 <= i < strlen(path) ==> topic_byte(path, i));
    ensures \result == 0 && strlen(path) > 0 && path[0] != '/' ==>
      (\exists integer i; 0 <= i < strlen(path) && !topic_byte(path, i));
*/
int zh_topic_path(const char *path)
{
    if (!*path || *path == '/')
        return 0;
    /*@ loop invariant 0 <= i <= strlen(path);
        loop invariant \forall integer j; 0 <= j < i ==> topic_byte(path, j);
        loop assigns i;
        loop variant strlen(path) - i;
    */
    for (size_t i = 0; path[i]; ++i) {
        /*@ assert i < strlen(path); */
        char ch = path[i];
        if (ch == '+' || ch == '#' || (unsigned char)ch < 32 || ch == 127) {
            /*@ assert !topic_byte(path, i); */
            return 0;
        }
        if (ch == '/' && (path[i+1] == '/' || !path[i+1])) {
            /*@ assert !topic_byte(path, i); */
            return 0;
        }
        /*@ assert topic_byte(path, i); */
    }
    return 1;
}

int zh_ieee_string(const char *address)
{
    return strlen(address) == 16 && strspn(address, "0123456789abcdef") == 16;
}
