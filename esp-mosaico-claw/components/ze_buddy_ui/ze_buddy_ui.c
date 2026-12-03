/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "ze_buddy_ui.h"

#include <stdio.h>
#include <string.h>

#include "display_service.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

static const char *TAG = "ze_buddy_ui";

#define EYE_WIDTH_PX   92
#define EYE_HEIGHT_PX  118
#define EYE_BLINK_H_PX 12
#define HOLD_10S_US    (10000000LL)

static struct {
    bool active;
    display_service_session_handle_t session;
    ze_buddy_ui_callbacks_t callbacks;
    ze_buddy_ui_state_t state;
    char subtitle[96];
    lv_obj_t *screen;
    lv_obj_t *eye_left;
    lv_obj_t *eye_right;
    lv_obj_t *status_label;
    lv_obj_t *sub_label;
    lv_obj_t *setup_btn;
    lv_timer_t *anim_timer;
    esp_timer_handle_t hold_timer;
    bool pressed;
    bool hold_triggered;
    uint32_t tick;
} s_ui;

static void hold_10s_cb(void *arg)
{
    (void)arg;
    if (!s_ui.pressed || !s_ui.active) {
        return;
    }
    s_ui.hold_triggered = true;
    ESP_LOGI(TAG, "Toque >10s detectado na tela de olhos -> abrindo Ajustes");
    if (s_ui.callbacks.on_long_press_10s) {
        s_ui.callbacks.on_long_press_10s(s_ui.callbacks.user_ctx);
    }
}

static void screen_touch_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        s_ui.pressed = true;
        s_ui.hold_triggered = false;
        if (s_ui.hold_timer) {
            esp_timer_stop(s_ui.hold_timer);
            esp_timer_start_once(s_ui.hold_timer, HOLD_10S_US);
        }
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        bool was_short = s_ui.pressed && !s_ui.hold_triggered;
        s_ui.pressed = false;
        if (s_ui.hold_timer) {
            esp_timer_stop(s_ui.hold_timer);
        }
        if (was_short && code == LV_EVENT_RELEASED && s_ui.callbacks.on_tap) {
            s_ui.callbacks.on_tap(s_ui.callbacks.user_ctx);
        }
    }
}

static void setup_btn_cb(lv_event_t *e)
{
    (void)e;
    if (s_ui.callbacks.on_long_press_10s) {
        s_ui.callbacks.on_long_press_10s(s_ui.callbacks.user_ctx);
    }
}

static void apply_eye_visuals(bool blink)
{
    if (!s_ui.eye_left || !s_ui.eye_right) {
        return;
    }
    lv_color_t eye_color = lv_color_hex(0x38BDF8);
    int32_t target_h = EYE_HEIGHT_PX;
    int32_t radius = 38;

    if (s_ui.state == ZE_BUDDY_UI_LISTENING) {
        eye_color = lv_color_hex(0x22C55E);
        target_h = 130;
    } else if (s_ui.state == ZE_BUDDY_UI_SPEAKING) {
        eye_color = lv_color_hex(0x60A5FA);
        target_h = (s_ui.tick % 2 == 0) ? 72 : 96;
        radius = 32;
    } else if (s_ui.state == ZE_BUDDY_UI_CONNECTING) {
        eye_color = lv_color_hex(0xF59E0B);
    }

    if (blink) {
        target_h = EYE_BLINK_H_PX;
        radius = 6;
    }

    lv_obj_set_style_bg_color(s_ui.eye_left, eye_color, 0);
    lv_obj_set_style_bg_color(s_ui.eye_right, eye_color, 0);
    lv_obj_set_style_radius(s_ui.eye_left, radius, 0);
    lv_obj_set_style_radius(s_ui.eye_right, radius, 0);
    lv_obj_set_height(s_ui.eye_left, target_h);
    lv_obj_set_height(s_ui.eye_right, target_h);

    int32_t look_x = 0;
    if (s_ui.state == ZE_BUDDY_UI_IDLE) {
        uint32_t phase = (s_ui.tick / 18U) % 4U;
        if (phase == 1) look_x = -14;
        else if (phase == 3) look_x = 14;
    }
    lv_obj_align(s_ui.eye_left, LV_ALIGN_CENTER, -76 + look_x, -26);
    lv_obj_align(s_ui.eye_right, LV_ALIGN_CENTER, 76 + look_x, -26);
}

static void anim_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!s_ui.active) {
        return;
    }
    s_ui.tick++;
    bool blink = (s_ui.tick % 28U == 0U);
    apply_eye_visuals(blink);
}

static void on_display_cleanup(display_service_session_handle_t session, void *user_ctx)
{
    (void)session;
    (void)user_ctx;
    s_ui.active = false;
    s_ui.session = NULL;
    s_ui.anim_timer = NULL;
    s_ui.screen = NULL;
    s_ui.eye_left = NULL;
    s_ui.eye_right = NULL;
    s_ui.status_label = NULL;
    s_ui.sub_label = NULL;
}

static void on_display_exit_request(display_service_session_handle_t session, void *user_ctx)
{
    (void)session;
    (void)user_ctx;
    ze_buddy_ui_stop();
}

esp_err_t ze_buddy_ui_start(const ze_buddy_ui_callbacks_t *callbacks)
{
    if (s_ui.active) {
        return ESP_OK;
    }
    if (callbacks) {
        s_ui.callbacks = *callbacks;
    }
    if (!s_ui.hold_timer) {
        const esp_timer_create_args_t args = {
            .callback = hold_10s_cb,
            .name = "ze_eyes_10s",
        };
        ESP_ERROR_CHECK(esp_timer_create(&args, &s_ui.hold_timer));
    }

    display_service_session_config_t cfg = {
        .owner_name = "ze_buddy_eyes",
        .mode = DISPLAY_SERVICE_MODE_EXCLUSIVE_LVGL,
        .flags = DISPLAY_SERVICE_SESSION_FLAG_RESTORE_DEFAULT_ON_RELEASE,
        .display_config = {
            .buffer_lines = 40,
            .tick_ms = 5,
            .task_period_ms = 20,
        },
        .cleanup_cb = on_display_cleanup,
        .exit_request_cb = on_display_exit_request,
    };

    esp_err_t err = display_service_open(&cfg, &s_ui.session);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "display_service_open falhou: %s", esp_err_to_name(err));
        return err;
    }

    if (display_service_session_lock(s_ui.session) != ESP_OK) {
        display_service_close(s_ui.session);
        s_ui.session = NULL;
        return ESP_FAIL;
    }

    s_ui.screen = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_ui.screen, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_ui.screen, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_ui.screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_ui.screen, screen_touch_cb, LV_EVENT_ALL, NULL);

    s_ui.eye_left = lv_obj_create(s_ui.screen);
    lv_obj_set_size(s_ui.eye_left, EYE_WIDTH_PX, EYE_HEIGHT_PX);
    lv_obj_set_style_border_width(s_ui.eye_left, 0, 0);
    lv_obj_clear_flag(s_ui.eye_left, LV_OBJ_FLAG_CLICKABLE);

    s_ui.eye_right = lv_obj_create(s_ui.screen);
    lv_obj_set_size(s_ui.eye_right, EYE_WIDTH_PX, EYE_HEIGHT_PX);
    lv_obj_set_style_border_width(s_ui.eye_right, 0, 0);
    lv_obj_clear_flag(s_ui.eye_right, LV_OBJ_FLAG_CLICKABLE);

    s_ui.status_label = lv_label_create(s_ui.screen);
    lv_label_set_text(s_ui.status_label, "Ze_buddy_AI");
    lv_obj_set_style_text_color(s_ui.status_label, lv_color_hex(0xE2E8F0), 0);
    lv_obj_align(s_ui.status_label, LV_ALIGN_BOTTOM_MID, 0, -118);

    s_ui.sub_label = lv_label_create(s_ui.screen);
    lv_label_set_long_mode(s_ui.sub_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_ui.sub_label, 420);
    lv_obj_set_style_text_align(s_ui.sub_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_ui.sub_label, s_ui.subtitle[0] ? s_ui.subtitle : "Conectando à VPS...");
    lv_obj_set_style_text_color(s_ui.sub_label, lv_color_hex(0x94A3B8), 0);
    lv_obj_align(s_ui.sub_label, LV_ALIGN_BOTTOM_MID, 0, -76);

    s_ui.setup_btn = lv_button_create(s_ui.screen);
    lv_obj_set_size(s_ui.setup_btn, 220, 44);
    lv_obj_set_style_bg_color(s_ui.setup_btn, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_color(s_ui.setup_btn, lv_color_hex(0x38BDF8), 0);
    lv_obj_set_style_border_width(s_ui.setup_btn, 1, 0);
    lv_obj_set_style_radius(s_ui.setup_btn, 10, 0);
    lv_obj_align(s_ui.setup_btn, LV_ALIGN_BOTTOM_MID, 0, -20);
    lv_obj_clear_flag(s_ui.setup_btn, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_event_cb(s_ui.setup_btn, setup_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *btn_lbl = lv_label_create(s_ui.setup_btn);
    lv_label_set_text(btn_lbl, "Configurar Wi-Fi / Ajustes");
    lv_obj_set_style_text_color(btn_lbl, lv_color_hex(0xE2E8F0), 0);
    lv_obj_center(btn_lbl);
    if (s_ui.state != ZE_BUDDY_UI_CONNECTING) {
        lv_obj_add_flag(s_ui.setup_btn, LV_OBJ_FLAG_HIDDEN);
    }

    s_ui.active = true;
    apply_eye_visuals(false);
    s_ui.anim_timer = lv_timer_create(anim_timer_cb, 140, NULL);

    display_service_session_load_screen_locked(s_ui.session, s_ui.screen);
    display_service_session_unlock(s_ui.session);

    ESP_LOGI(TAG, "Tela do agente com olhos iniciada");
    return ESP_OK;
}

void ze_buddy_ui_stop(void)
{
    if (s_ui.hold_timer) {
        esp_timer_stop(s_ui.hold_timer);
    }
    s_ui.pressed = false;
    if (s_ui.session) {
        display_service_session_handle_t sess = s_ui.session;
        s_ui.active = false;
        display_service_close(sess);
        s_ui.session = NULL;
    }
}

bool ze_buddy_ui_is_active(void)
{
    return s_ui.active;
}

void ze_buddy_ui_set_state(ze_buddy_ui_state_t state, const char *subtitle)
{
    s_ui.state = state;
    if (subtitle) {
        snprintf(s_ui.subtitle, sizeof(s_ui.subtitle), "%s", subtitle);
    }
    if (!s_ui.active || !s_ui.session) {
        return;
    }
    if (display_service_session_lock(s_ui.session) == ESP_OK) {
        apply_eye_visuals(false);
        if (s_ui.sub_label && subtitle) {
            lv_label_set_text(s_ui.sub_label, s_ui.subtitle);
        }
        if (s_ui.setup_btn) {
            if (state == ZE_BUDDY_UI_CONNECTING) {
                lv_obj_clear_flag(s_ui.setup_btn, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(s_ui.setup_btn, LV_OBJ_FLAG_HIDDEN);
            }
        }
        display_service_session_unlock(s_ui.session);
    }
}
