#ifndef ZH_BACKUP_H
#define ZH_BACKUP_H

#include "app.h"

cJSON *zh_backup_export(const struct zh_app *);
void zh_backup_resume(struct zh_app *);
unsigned zh_backup_request(struct zh_app *, const cJSON *);
void zh_backup_tick(struct zh_app *, uint64_t);

#endif
