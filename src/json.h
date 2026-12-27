#ifndef ZH_JSON_H
#define ZH_JSON_H

#include <stddef.h>
#include "cJSON.h"

#define ZH_JSON_LIMIT 65536
#define ZH_BUNDLE_LIMIT (512 * 1024)

cJSON *zh_json_parse(const char *, size_t);
cJSON *zh_json_parse_bundle(const char *, size_t);
cJSON *zh_json_read_bundle_at(int dirfd, const char *path);
int zh_json_write_bundle_at(int dirfd, const char *path, const cJSON *);
cJSON *zh_json_read_at(int dirfd, const char *path);
int zh_json_write_at(int dirfd, const char *path, const cJSON *);
int zh_json_keys(const cJSON *, const char *const *keys);
const cJSON *zh_field(const cJSON *, const char *);
int zh_json_string(const cJSON *, const char *, char *, size_t);
int zh_json_int(const cJSON *, const char *, int *, int min, int max);
int zh_json_bool(const cJSON *, const char *, int *);
int zh_topic_path(const char *);
int zh_ieee_string(const char *);

#endif
