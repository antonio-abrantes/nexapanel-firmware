#pragma once

#include "esp_err.h"
#include "panel_settings.h"
#include "panel_snapshot.h"

#define PANEL_CACHE_OWNER_BYTES 32

typedef struct {
    uint32_t generation;
    unsigned slot;
    uint8_t commit_digest[32];
} panel_snapshot_slot_t;

esp_err_t panel_snapshot_cache_init(void);
bool panel_snapshot_cache_owner(const panel_identity_t *identity, uint8_t owner[PANEL_CACHE_OWNER_BYTES]);
panel_snapshot_t *panel_snapshot_cache_load(const uint8_t owner[PANEL_CACHE_OWNER_BYTES], uint32_t before,
                                            panel_snapshot_slot_t *slot);
void panel_snapshot_cache_select(const panel_snapshot_slot_t *slot);
esp_err_t panel_snapshot_cache_stage(const uint8_t owner[PANEL_CACHE_OWNER_BYTES],
                                     const panel_snapshot_reference_t *reference, char *body, size_t size,
                                     panel_snapshot_slot_t *slot);
esp_err_t panel_snapshot_cache_commit(const panel_snapshot_slot_t *slot);
