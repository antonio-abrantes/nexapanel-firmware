#pragma once

#include "lvgl.h"
#include "panel_snapshot.h"

typedef void (*panel_widget_click_t)(const panel_widget_t *widget);

bool panel_view_show(lv_obj_t *screen, const panel_snapshot_t *snapshot, uint8_t page,
                     bool built_in, panel_widget_click_t click);
bool panel_view_prepare(lv_obj_t *screen, const panel_snapshot_t *snapshot, uint8_t page,
                        bool built_in, panel_widget_click_t click);
void panel_view_discard(void);
void panel_view_activate(void);
void panel_view_clear(void);
void panel_view_refresh(int64_t now, bool clock_ready, bool online);
void panel_view_action_feedback(uint16_t widget_id, const char *feedback);
bool panel_view_volume_dragging(void);
void panel_view_cancel_volume_drag(void);
