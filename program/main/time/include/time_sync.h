#pragma once

#include <stdbool.h>

typedef void (*time_sync_cb_t)(void);

void time_sync_init(void);
void time_sync_start(void);
bool time_sync_is_valid(void);
void time_sync_set_synced_cb(time_sync_cb_t cb);
