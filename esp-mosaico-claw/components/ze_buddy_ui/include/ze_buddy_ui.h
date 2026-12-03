/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ZE_BUDDY_UI_CONNECTING = 0,
    ZE_BUDDY_UI_IDLE,
    ZE_BUDDY_UI_LISTENING,
    ZE_BUDDY_UI_SPEAKING,
} ze_buddy_ui_state_t;

typedef void (*ze_buddy_ui_cb_t)(void *user_ctx);

typedef struct {
    ze_buddy_ui_cb_t on_tap;
    ze_buddy_ui_cb_t on_long_press_10s;
    void *user_ctx;
} ze_buddy_ui_callbacks_t;

esp_err_t ze_buddy_ui_start(const ze_buddy_ui_callbacks_t *callbacks);
void ze_buddy_ui_stop(void);
bool ze_buddy_ui_is_active(void);
void ze_buddy_ui_set_state(ze_buddy_ui_state_t state, const char *subtitle);

#ifdef __cplusplus
}
#endif
