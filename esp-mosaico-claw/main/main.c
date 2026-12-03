/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "app_claw.h"
#include "app_claw_hw_bridge.h"
#include "app_capabilities.h"
#include "app_settings_service.h"
#include "display_service.h"
#include "app_fs.h"
#include "app_factory_reset.h"
#include "app_recovery.h"
#include "esp_iris.h"
#include "iris_ota_support.h"
#include "claw_version.h"
#include "claw_paths.h"
#include "edge_agent_version.h"
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdio.h>
#include "wifi_manager.h"
#if CONFIG_APP_CLAW_MOSAIC_GSP_ENABLE
#include "cap_im_ai_create.h"
#include "claw_event_router.h"
#include "mosaic_setup.h"
#include "mosaic_ui.h"
#include "mosaic_button_platform.h"
#include "mosaic_ui_diagnostics.h"
#include "mosaic_battery_platform.h"
#include "weather_service.h"
#if CONFIG_ESP_BOARD_ESP_MOSAICO
#include "mosaic_imu_platform.h"
#endif
#include "network_provisioning_service.h"
#include "wechat_binding_service.h"
#include "audio_hub.h"
#endif
#include "time.h"
#include "nvs_flash.h"
#include "http_server.h"
#include "mosaico_camera_service.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_err.h"
#include "esp_check.h"
#include "esp_lcd_touch_mux.h"
#include "esp_board_manager_includes.h"
#include "captive_dns.h"
#include "cmd_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#if CONFIG_APP_CLAW_CAP_IM_WECHAT
#include "cap_im_wechat.h"
#endif
#include "app_config.h"
#include "cJSON.h"
#include "claw_endpoint.h"
#include "vps_bridge.h"
#include "ze_buddy_ui.h"
#include "region_service.h"
#include "trial_provider.h"
#include "cap_system_platform.h"
#include "mosaic_settings_platform.h"
#if CONFIG_ESP_BOARD_ESP_MOSAICO
#include "mosaico_bsp_bmgr_bridge.h"
#endif
#ifdef ESP_MOSAICO_REMOTE_DEBUG
#include "esp_remote_mosaic_adapter.h"
#endif

#define APP_ENABLE_MEM_LOG        (0)
#define APP_ENABLE_CLAW_TASKS     (1)
#define APP_WEATHER_USER_AGENT \
    "esp-mosaico-claw/1.0 https://github.com/espressif/esp-claw"
#define APP_ASR_PREBUFFER_MS   3000U
#define APP_REGION_REFRESH_TIMEOUT_MS 30000U

static const char *TAG = "app";

static claw_hw_registry_handle_t s_hw_registry;
static EXT_RAM_BSS_ATTR app_config_t *s_config;
static EXT_RAM_BSS_ATTR app_claw_config_t *s_claw_config;
static EXT_RAM_BSS_ATTR app_settings_service_handle_t s_app_settings;
static region_service_handle_t s_region_service;
#if CONFIG_APP_CLAW_MOSAIC_GSP_ENABLE
static EXT_RAM_BSS_ATTR network_provisioning_service_handle_t s_network_provisioning;
static EXT_RAM_BSS_ATTR wechat_binding_service_handle_t s_wechat_binding;
static EXT_RAM_BSS_ATTR asr_service_handle_t s_asr_service;
static SemaphoreHandle_t s_asr_config_lock;

/* Keep the Setup Center model enum locked to the binding service contract. */
#define ASSERT_WECHAT_STATE_MATCH(name)                                      \
    _Static_assert((int)WECHAT_BINDING_STATE_##name ==                       \
                       (int)MOSAIC_SETUP_WECHAT_##name,                      \
                   "Setup Center WeChat state mismatch: " #name)
ASSERT_WECHAT_STATE_MATCH(IDLE);
ASSERT_WECHAT_STATE_MATCH(WAITING_SCAN);
ASSERT_WECHAT_STATE_MATCH(SCANNED);
ASSERT_WECHAT_STATE_MATCH(SAVING);
ASSERT_WECHAT_STATE_MATCH(AWAITING_SAVE);
ASSERT_WECHAT_STATE_MATCH(COMPLETE);
ASSERT_WECHAT_STATE_MATCH(CANCELLED);
ASSERT_WECHAT_STATE_MATCH(EXPIRED);
ASSERT_WECHAT_STATE_MATCH(ERROR);
#undef ASSERT_WECHAT_STATE_MATCH

_Static_assert((int)REGION_SERVICE_AREA_UNKNOWN == (int)MOSAIC_SETUP_REGION_UNKNOWN &&
               (int)REGION_SERVICE_AREA_MAINLAND == (int)MOSAIC_SETUP_REGION_MAINLAND &&
               (int)REGION_SERVICE_AREA_INTERNATIONAL == (int)MOSAIC_SETUP_REGION_INTERNATIONAL,
               "Setup Center region mismatch");

static volatile bool s_voice_capturing;
static volatile bool s_tts_playing;
static volatile bool s_waiting_reply;
static volatile bool s_wake_task_running;
static audio_mixer_track_handle_t s_tts_track;

static uint32_t calc_pcm_rms(const int16_t *samples, size_t count)
{
    if (!samples || count == 0) {
        return 0;
    }
    uint64_t sum = 0;
    for (size_t i = 0; i < count; i++) {
        int32_t s = samples[i];
        sum += (uint64_t)(s * s);
    }
    uint32_t mean = (uint32_t)(sum / count);
    uint32_t x = mean;
    uint32_t y = (x + 1) / 2;
    while (y < x) {
        x = y;
        y = (x + mean / x) / 2;
    }
    return x;
}

typedef struct {
    bool continuous_wait;
    bool wake_check;
} voice_cap_opts_t;

static void voice_capture_task(void *arg)
{
    voice_cap_opts_t opts = arg ? *(voice_cap_opts_t *)arg : (voice_cap_opts_t){0};
    free(arg);

    audio_capture_handle_t cap = NULL;
    if (audio_hub_get_capture(&cap) != ESP_OK || cap == NULL) {
        s_voice_capturing = false;
        ze_buddy_ui_set_state(ZE_BUDDY_UI_IDLE, "Microfone indisponivel");
        vTaskDelete(NULL);
        return;
    }
    audio_capture_sub_format_t fmt = { .sample_rate = 16000, .channels = 1, .bits = 16 };
    audio_capture_sub_handle_t sub = NULL;
    if (audio_capture_open_subscriber(cap, AUDIO_CAPTURE_SUB_APP, &fmt, "ze_voice", &sub) != ESP_OK || !sub) {
        s_voice_capturing = false;
        ze_buddy_ui_set_state(ZE_BUDDY_UI_IDLE, "Erro ao abrir mic");
        vTaskDelete(NULL);
        return;
    }

    audio_capture_sub_flush(sub);

    /* Pre-buffer circular de ~320 ms (10 x 1024 bytes) para nao cortar inicio da fala */
    enum { PREBUF_SLOTS = 10 };
    uint8_t *prebuf = calloc(PREBUF_SLOTS, 1024);
    size_t prebuf_lens[PREBUF_SLOTS] = {0};
    size_t prebuf_idx = 0;
    size_t prebuf_filled = 0;

    uint8_t buf[1024];
    uint8_t send_buf[4096];
    size_t send_len = 0;
    int64_t start_us = esp_timer_get_time();
    int64_t speech_start_us = 0;
    int64_t last_voice_us = start_us;
    bool speech_started = !opts.continuous_wait && !opts.wake_check;
    bool audio_started = false;
    uint32_t noise_floor = 200;

    if (speech_started) {
        audio_started = true;
        vps_bridge_send_audio_start(16000);
    }

    while (s_voice_capturing) {
        int64_t now_us = esp_timer_get_time();
        if (!speech_started && (now_us - start_us) > 4500000LL) {
            /* Timeout aguardando usuario continuar conversa */
            break;
        }
        if (speech_started && (now_us - speech_start_us) > 8000000LL) {
            break;
        }

        size_t n = audio_capture_sub_read(sub, buf, sizeof(buf), 60);
        if (n == 0) {
            continue;
        }
        uint32_t rms = calc_pcm_rms((const int16_t *)buf, n / 2);
        uint32_t thresh = (noise_floor * 5U) / 2U;
        if (thresh < 550U) thresh = 550U;

        if (!speech_started) {
            noise_floor = (noise_floor * 7U + rms) / 8U;
            if (prebuf) {
                memcpy(prebuf + prebuf_idx * 1024, buf, n);
                prebuf_lens[prebuf_idx] = n;
                prebuf_idx = (prebuf_idx + 1) % PREBUF_SLOTS;
                if (prebuf_filled < PREBUF_SLOTS) prebuf_filled++;
            }
            if (rms > thresh) {
                speech_started = true;
                speech_start_us = now_us;
                last_voice_us = now_us;
                if (!opts.wake_check) {
                    ze_buddy_ui_set_state(ZE_BUDDY_UI_LISTENING, "Ouvindo...");
                }
                audio_started = true;
                vps_bridge_send_audio_start(16000);
                if (prebuf) {
                    size_t start_slot = (prebuf_filled == PREBUF_SLOTS) ? prebuf_idx : 0;
                    for (size_t i = 0; i < prebuf_filled; i++) {
                        size_t slot = (start_slot + i) % PREBUF_SLOTS;
                        if (prebuf_lens[slot] > 0) {
                            if (send_len + prebuf_lens[slot] > sizeof(send_buf)) {
                                vps_bridge_send_audio_chunk(send_buf, send_len);
                                send_len = 0;
                            }
                            memcpy(send_buf + send_len, prebuf + slot * 1024, prebuf_lens[slot]);
                            send_len += prebuf_lens[slot];
                        }
                    }
                }
            }
        } else {
            if (speech_start_us == 0) {
                speech_start_us = now_us;
                last_voice_us = now_us;
            }
            if (send_len + n > sizeof(send_buf)) {
                vps_bridge_send_audio_chunk(send_buf, send_len);
                send_len = 0;
            }
            memcpy(send_buf + send_len, buf, n);
            send_len += n;
            if (rms > thresh) {
                last_voice_us = now_us;
            } else if ((now_us - last_voice_us) > 650000LL && (now_us - speech_start_us) > 500000LL) {
                /* 650 ms de silencio apos falar -> envia imediatamente */
                break;
            }
        }
    }

    if (audio_started && send_len > 0) {
        vps_bridge_send_audio_chunk(send_buf, send_len);
    }

    free(prebuf);
    s_voice_capturing = false;
    audio_capture_close_subscriber(sub);

    if (audio_started) {
        s_waiting_reply = true;
        if (!opts.wake_check) {
            ze_buddy_ui_set_state(ZE_BUDDY_UI_CONNECTING, "Pensando...");
        }
        vps_bridge_send_audio_end_ex(opts.wake_check);
    } else {
        ze_buddy_ui_set_state(ZE_BUDDY_UI_IDLE, "Diga 'Ei Zé' ou toque");
    }
    vTaskDelete(NULL);
}

static void start_voice_capture(bool continuous_wait, bool wake_check)
{
    if (s_voice_capturing || s_tts_playing || !vps_bridge_is_connected()) {
        return;
    }
    voice_cap_opts_t *opts = calloc(1, sizeof(voice_cap_opts_t));
    if (!opts) {
        return;
    }
    opts->continuous_wait = continuous_wait;
    opts->wake_check = wake_check;
    s_voice_capturing = true;
    if (!wake_check) {
        ze_buddy_ui_set_state(ZE_BUDDY_UI_LISTENING, continuous_wait ? "Pode falar..." : "Ouvindo...");
    }
    if (xTaskCreate(voice_capture_task, "ze_voice_cap", 6144, opts, 5, NULL) != pdPASS) {
        s_voice_capturing = false;
        free(opts);
    }
}

static void wake_monitor_task(void *arg)
{
    (void)arg;
    audio_capture_handle_t cap = NULL;
    audio_capture_sub_handle_t sub = NULL;
    uint8_t buf[1024];
    uint32_t noise_floor = 180;
    int consecutive_hits = 0;

    while (s_wake_task_running) {
        if (!vps_bridge_is_connected() || s_voice_capturing || s_tts_playing || s_waiting_reply) {
            if (sub) {
                audio_capture_close_subscriber(sub);
                sub = NULL;
            }
            consecutive_hits = 0;
            vTaskDelay(pdMS_TO_TICKS(150));
            continue;
        }
        if (!sub) {
            if (audio_hub_get_capture(&cap) == ESP_OK && cap) {
                audio_capture_sub_format_t fmt = { .sample_rate = 16000, .channels = 1, .bits = 16 };
                (void)audio_capture_open_subscriber(cap, AUDIO_CAPTURE_SUB_APP, &fmt, "ze_wake", &sub);
            }
            if (!sub) {
                vTaskDelay(pdMS_TO_TICKS(300));
                continue;
            }
        }
        size_t n = audio_capture_sub_read(sub, buf, sizeof(buf), 80);
        if (n == 0) {
            continue;
        }
        uint32_t rms = calc_pcm_rms((const int16_t *)buf, n / 2);
        uint32_t thresh = (noise_floor * 3U);
        if (thresh < 850U) thresh = 850U;

        if (rms > thresh) {
            consecutive_hits++;
            if (consecutive_hits >= 4) {
                audio_capture_close_subscriber(sub);
                sub = NULL;
                consecutive_hits = 0;
                start_voice_capture(false, true);
                vTaskDelay(pdMS_TO_TICKS(600));
            }
        } else {
            consecutive_hits = 0;
            noise_floor = (noise_floor * 15U + rms) / 16U;
        }
    }
    if (sub) {
        audio_capture_close_subscriber(sub);
    }
    vTaskDelete(NULL);
}

static void main_on_vps_stt(const char *text, void *user_ctx)
{
    (void)user_ctx;
    if (text && text[0]) {
        ze_buddy_ui_set_state(ZE_BUDDY_UI_CONNECTING, text);
    }
}

static void main_on_vps_tts_text(const char *text, void *user_ctx)
{
    (void)user_ctx;
    if (text && text[0]) {
        ze_buddy_ui_set_state(ZE_BUDDY_UI_SPEAKING, text);
    }
}

static void main_on_vps_wake_ignored(void *user_ctx)
{
    (void)user_ctx;
    s_waiting_reply = false;
    if (!s_tts_playing && !s_voice_capturing) {
        ze_buddy_ui_set_state(ZE_BUDDY_UI_IDLE, "Diga 'Ei Zé' ou toque");
    }
}

static void main_on_tts_pcm(const uint8_t *pcm, size_t len, bool is_start, bool is_end, void *user_ctx)
{
    (void)user_ctx;
    if (is_start) {
        s_waiting_reply = false;
        s_tts_playing = true;
        ze_buddy_ui_set_state(ZE_BUDDY_UI_SPEAKING, NULL);
        audio_mixer_handle_t mixer = NULL;
        if (audio_hub_get_mixer(&mixer) == ESP_OK && mixer && !s_tts_track) {
            (void)audio_mixer_open_track(mixer, AUDIO_MIXER_TRACK_APP, "ze_tts", &s_tts_track);
        }
    } else if (is_end) {
        if (s_tts_track) {
            audio_mixer_close_track(s_tts_track);
            s_tts_track = NULL;
        }
        s_tts_playing = false;
        s_waiting_reply = false;
        if (vps_bridge_is_connected()) {
            /* Conversa fluida: volta a ouvir automaticamente apos a resposta */
            start_voice_capture(true, false);
        } else {
            ze_buddy_ui_set_state(ZE_BUDDY_UI_IDLE, "Diga 'Ei Zé' ou toque");
        }
    } else if (s_tts_track && pcm && len > 0) {
        audio_mixer_track_write(s_tts_track, pcm, len);
    }
}

static void wifi_scan_async_task(void *arg)
{
    (void)arg;
    wifi_manager_scan_record_t recs[20];
    uint16_t count = 0;
    esp_err_t err = ESP_FAIL;
    for (int attempt = 0; attempt < 6; attempt++) {
        count = 0;
        err = wifi_manager_scan_aps(recs, 20, &count);
        if (err == ESP_OK && count > 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (err == ESP_OK && count > 0) {
        char ssids[20][33];
        int8_t rssis[20];
        for (uint16_t i = 0; i < count; i++) {
            snprintf(ssids[i], sizeof(ssids[i]), "%s", recs[i].ssid);
            rssis[i] = recs[i].rssi;
        }
        ze_buddy_ui_show_wifi_list(ssids, rssis, count);
    } else {
        ze_buddy_ui_show_wifi_list(NULL, NULL, 0);
    }
    vTaskDelete(NULL);
}

static void main_on_wifi_scan_req(void *user_ctx)
{
    (void)user_ctx;
    xTaskCreate(wifi_scan_async_task, "ze_wifi_scan", 4096, NULL, 4, NULL);
}

static void main_on_vps_pair_event(const char *code, bool paired, void *user_ctx);

typedef struct {
    char ssid[33];
    char password[65];
} wifi_connect_args_t;

static void main_on_wifi_event(const wifi_manager_event_t *event, void *user_ctx)
{
    (void)user_ctx;
    if (!event || !event->sta_connected) {
        return;
    }
    static bool s_started_after_wifi = false;
    if (s_started_after_wifi) {
        return;
    }
    s_started_after_wifi = true;
    app_config_t *cfg = calloc(1, sizeof(app_config_t));
    if (cfg && app_config_load(cfg) == ESP_OK && cfg->vps_ws_url[0]) {
        if (cfg->vps_auth_token[0]) {
            ze_buddy_ui_set_state(ZE_BUDDY_UI_CONNECTING, "Conectando à VPS...");
            vps_bridge_start(cfg);
        } else {
            ze_buddy_ui_set_state(ZE_BUDDY_UI_CONNECTING, "Gerando codigo de pareamento...");
            vps_bridge_start_pairing(cfg, main_on_vps_pair_event, NULL);
        }
    }
    free(cfg);
}

static void wifi_connect_async_task(void *arg)
{
    wifi_connect_args_t *wargs = (wifi_connect_args_t *)arg;
    if (wargs) {
        app_config_t *cfg = calloc(1, sizeof(app_config_t));
        if (cfg) {
            if (app_config_load(cfg) == ESP_OK) {
                snprintf(cfg->wifi_ssid, sizeof(cfg->wifi_ssid), "%s", wargs->ssid);
                snprintf(cfg->wifi_password, sizeof(cfg->wifi_password), "%s", wargs->password);
                app_config_save(cfg);
            }
            free(cfg);
        }
        wifi_manager_register_event_callback(main_on_wifi_event, NULL);
        wifi_manager_config_t wcfg = {
            .sta_ssid = wargs->ssid,
            .sta_password = wargs->password,
        };
        wifi_manager_apply_sta_config(&wcfg);
        free(wargs);
    }
    vTaskDelete(NULL);
}

static void main_on_wifi_connect(const char *ssid, const char *password, void *user_ctx)
{
    (void)user_ctx;
    wifi_connect_args_t *wargs = calloc(1, sizeof(wifi_connect_args_t));
    if (!wargs) {
        return;
    }
    snprintf(wargs->ssid, sizeof(wargs->ssid), "%s", ssid ? ssid : "");
    snprintf(wargs->password, sizeof(wargs->password), "%s", password ? password : "");
    ze_buddy_ui_set_state(ZE_BUDDY_UI_CONNECTING, "Conectando no Wi-Fi...");
    if (xTaskCreate(wifi_connect_async_task, "ze_wifi_conn", 8192, wargs, 5, NULL) != pdPASS) {
        free(wargs);
    }
}

static void main_on_vps_conn_changed(bool connected, void *user_ctx)
{
    (void)user_ctx;
    if (connected) {
        ze_buddy_ui_set_state(ZE_BUDDY_UI_IDLE, "Diga 'Ei Zé' ou toque");
        if (!s_wake_task_running) {
            s_wake_task_running = true;
            xTaskCreate(wake_monitor_task, "ze_wake_mon", 4096, NULL, 3, NULL);
        }
    } else {
        s_waiting_reply = false;
        ze_buddy_ui_set_state(ZE_BUDDY_UI_CONNECTING, "Reconectando à VPS...");
    }
}

static void main_on_eyes_tap(void *user_ctx)
{
    (void)user_ctx;
    if (!vps_bridge_is_connected()) {
        ze_buddy_ui_open_wifi_setup();
        return;
    }
    if (s_voice_capturing) {
        s_voice_capturing = false;
    } else {
        s_waiting_reply = false;
        start_voice_capture(false, false);
    }
}

static void open_settings_async_task(void *arg)
{
    (void)arg;
    ze_buddy_ui_stop();
    vTaskDelay(pdMS_TO_TICKS(100));
    (void)mosaic_ui_open_settings();
    vTaskDelete(NULL);
}

static void main_on_eyes_long_press_10s(void *user_ctx)
{
    (void)user_ctx;
    xTaskCreate(open_settings_async_task, "open_settings", 4096, NULL, 5, NULL);
}

static void main_on_vps_pair_event(const char *code, bool paired, void *user_ctx)
{
    (void)user_ctx;
    if (!paired && code) {
        char msg[96];
        snprintf(msg, sizeof(msg), "Codigo: %s\nAdicione no + Add Device", code);
        ze_buddy_ui_set_state(ZE_BUDDY_UI_CONNECTING, msg);
    } else if (paired) {
        ze_buddy_ui_set_state(ZE_BUDDY_UI_CONNECTING, "Pareado! Conectando...");
    }
}

static esp_err_t main_on_vps_tool_call(
    const char *tool_name,
    const char *args_json,
    char *result_buf,
    size_t result_buf_len,
    void *user_ctx)
{
    (void)user_ctx;
    cJSON *args = args_json ? cJSON_Parse(args_json) : NULL;
    esp_err_t err = ESP_ERR_NOT_SUPPORTED;

    if (strcmp(tool_name, "ui.open_app") == 0) {
        const cJSON *app = args ? cJSON_GetObjectItem(args, "app") : NULL;
        if (cJSON_IsString(app)) {
            err = mosaic_ui_open_app(app->valuestring);
            snprintf(result_buf, result_buf_len, "{\"opened\":\"%s\"}", app->valuestring);
        } else {
            err = ESP_ERR_INVALID_ARG;
        }
    } else if (strcmp(tool_name, "ui.set_brightness") == 0) {
        const cJSON *val = args ? cJSON_GetObjectItem(args, "brightness") : NULL;
        int br = cJSON_IsNumber(val) ? val->valueint : 80;
        if (br < 10) br = 10;
        if (br > 100) br = 100;
        err = app_settings_service_set_brightness(s_app_settings, br, true);
        snprintf(result_buf, result_buf_len, "{\"brightness\":%d}", br);
    } else if (strcmp(tool_name, "audio.set_volume") == 0) {
        const cJSON *val = args ? cJSON_GetObjectItem(args, "volume") : NULL;
        int vol = cJSON_IsNumber(val) ? val->valueint : 75;
        if (vol < 0) vol = 0;
        if (vol > 100) vol = 100;
        err = app_settings_service_set_volume(s_app_settings, vol, true);
        snprintf(result_buf, result_buf_len, "{\"volume\":%d}", vol);
    } else if (strcmp(tool_name, "audio.speak") == 0) {
        const cJSON *txt = args ? cJSON_GetObjectItem(args, "text") : NULL;
        if (cJSON_IsString(txt)) {
            err = vps_bridge_request_tts(txt->valuestring, NULL);
            snprintf(result_buf, result_buf_len, "{\"tts_requested\":true}");
        } else {
            err = ESP_ERR_INVALID_ARG;
        }
    } else if (strcmp(tool_name, "ui.show_message") == 0) {
        const cJSON *txt = args ? cJSON_GetObjectItem(args, "text") : NULL;
        ESP_LOGI(TAG, "MCP ui.show_message: %s", cJSON_IsString(txt) ? txt->valuestring : "");
        snprintf(result_buf, result_buf_len, "{\"displayed\":true}");
        err = ESP_OK;
    } else if (strcmp(tool_name, "camera.capture") == 0) {
        bool avail = mosaico_camera_service_is_available();
        snprintf(result_buf, result_buf_len, "{\"camera_available\":%s}", avail ? "true" : "false");
        err = avail ? ESP_OK : ESP_ERR_NOT_FOUND;
    } else if (strcmp(tool_name, "lua.eval") == 0) {
        snprintf(result_buf, result_buf_len, "{\"status\":\"queued\"}");
        err = ESP_OK;
    }

    if (args) {
        cJSON_Delete(args);
    }
    return err;
}

static esp_err_t main_register_ai_create_capability(
    const app_claw_config_t *config,
    const app_claw_storage_paths_t *paths)
{
    (void)config;
    (void)paths;
    return cap_im_ai_create_register_group();
}

static bool main_asr_config_changed(
    const app_config_t *before,
    const app_config_t *after)
{
    return before == NULL || after == NULL ||
           strcmp(before->asr_provider, after->asr_provider) != 0 ||
           strcmp(before->asr_endpoint_provider, after->asr_endpoint_provider) != 0 ||
           strcmp(before->asr_api_key, after->asr_api_key) != 0 ||
           strcmp(before->asr_workspace_id, after->asr_workspace_id) != 0 ||
           strcmp(before->asr_language_hint, after->asr_language_hint) != 0 ||
           strcmp(before->asr_model, after->asr_model) != 0 ||
           strcmp(before->asr_endpoint, after->asr_endpoint) != 0;
}

static esp_err_t main_set_asr_unavailable(
    ai_create_voice_readiness_t readiness,
    esp_err_t error)
{
    return mosaic_ui_set_ai_create_voice_status(
        (ai_create_voice_status_t) {
            .readiness = readiness,
            .error = error,
            .retryable = readiness == AI_CREATE_VOICE_READINESS_PROVIDER_ERROR,
        });
}

static esp_err_t main_apply_asr_config(const app_config_t *config)
{
    ESP_RETURN_ON_FALSE(config, ESP_ERR_INVALID_ARG, TAG,
                        "ASR config is NULL");
    if (!s_asr_config_lock) {
        s_asr_config_lock = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(s_asr_config_lock, ESP_ERR_NO_MEM, TAG,
                            "Failed to create ASR config lock");
    }

    xSemaphoreTake(s_asr_config_lock, portMAX_DELAY);
    asr_service_handle_t previous = s_asr_service;
    asr_service_handle_t replacement = NULL;
    audio_capture_handle_t capture = NULL;
    esp_err_t err;
    const char *endpoint_provider = config->asr_endpoint_provider;
    const char *endpoint = config->asr_endpoint[0] ? config->asr_endpoint
                                                   : ASR_SERVICE_DEFAULT_ENDPOINT;

    if (config->asr_provider[0] &&
            strcmp(config->asr_provider, "qwen") != 0) {
        err = main_set_asr_unavailable(
            AI_CREATE_VOICE_READINESS_PROVIDER_ERROR,
            ESP_ERR_NOT_SUPPORTED);
    } else if (!claw_endpoint_is_configured(endpoint_provider, &(claw_endpoint_config_t) {
                   .service = CLAW_ENDPOINT_SERVICE_ASR,
                   .base_url = endpoint,
                   .api_key = config->asr_api_key,
               })) {
        err = main_set_asr_unavailable(
            AI_CREATE_VOICE_READINESS_DISABLED, ESP_ERR_NOT_SUPPORTED);
    } else if (audio_hub_get_capture(&capture) != ESP_OK || capture == NULL) {
        err = main_set_asr_unavailable(
            AI_CREATE_VOICE_READINESS_AUDIO_ERROR,
            ESP_ERR_INVALID_STATE);
    } else {
        err = asr_service_create(&(asr_service_config_t) {
            .capture = capture,
            .provider = ASR_SERVICE_PROVIDER_QWEN,
            .endpoint_provider = endpoint_provider,
            .api_key = config->asr_api_key,
            .workspace_id = config->asr_workspace_id[0]
                                ? config->asr_workspace_id : NULL,
            .endpoint = endpoint,
            .model = config->asr_model[0]
                         ? config->asr_model : ASR_SERVICE_DEFAULT_MODEL,
            .language_hint = config->asr_language_hint[0]
                                 ? config->asr_language_hint
                                 : ASR_SERVICE_DEFAULT_LANGUAGE_HINT,
            .connect_timeout_ms = 30000,
            .send_timeout_ms = 3000,
            .prebuffer_ms = APP_ASR_PREBUFFER_MS,
        }, &replacement);
        if (err == ESP_OK) {
            err = mosaic_ui_set_ai_create_asr(replacement);
        } else {
            ESP_LOGW(TAG, "ASR service unavailable: %s",
                     esp_err_to_name(err));
            esp_err_t status_err = main_set_asr_unavailable(
                AI_CREATE_VOICE_READINESS_PROVIDER_ERROR, err);
            err = status_err;
        }
    }

    if (err == ESP_OK) {
        s_asr_service = replacement;
        replacement = NULL;
    }
    if (replacement) asr_service_delete(replacement);
    if (err == ESP_OK && previous) asr_service_delete(previous);
    xSemaphoreGive(s_asr_config_lock);

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "ASR runtime configuration applied: enabled=%d provider=%s",
                 s_asr_service != NULL,
                 config->asr_provider[0] ? config->asr_provider : "qwen");
    }
    return err;
}

#endif

static esp_err_t app_allocate_runtime_state(void)
{
    if (!s_config) {
        s_config = calloc(1, sizeof(*s_config));
    }
    if (!s_claw_config) {
        s_claw_config = calloc(1, sizeof(*s_claw_config));
    }

    ESP_RETURN_ON_FALSE(s_config && s_claw_config, ESP_ERR_NO_MEM, TAG,
                        "Failed to allocate runtime state");

    return ESP_OK;
}

static void app_free_runtime_state(void)
{
    free(s_claw_config);
    s_claw_config = NULL;

    free(s_config);
    s_config = NULL;
}

static void log_wifi_startup_config(const app_config_t *config)
{
    ESP_LOGI(TAG,
             "Wi-Fi startup STA: ssid=%s pwd_len=%u",
             config->wifi_ssid[0] ? config->wifi_ssid : "(empty)",
             (unsigned)strlen(config->wifi_password));

    ESP_LOGI(TAG,
             "Wi-Fi startup AP: ssid=%s pwd_len=%u behavior=%s",
             config->ap_ssid[0] ? config->ap_ssid : "(auto:mac-suffix)",
             (unsigned)strlen(config->ap_password),
             config->ap_behavior[0] ? config->ap_behavior : "keep");
}

/* Refresh the stored region once per boot; a changed result takes effect
 * for every region-aware service on its next request. */
static void main_refresh_region_once(bool connected)
{
    static bool s_refresh_requested;

    if (!connected || s_refresh_requested) {
        return;
    }
    s_refresh_requested =
        region_service_detect(s_region_service, APP_REGION_REFRESH_TIMEOUT_MS) == ESP_OK;
}

static bool main_network_ready(void *user_ctx)
{
    wifi_manager_status_t status = {0};

    (void)user_ctx;
    wifi_manager_get_status(&status);
    return status.sta_connected;
}

#if CONFIG_APP_CLAW_MOSAIC_GSP_ENABLE
static void on_network_provisioning_changed(
    network_provisioning_service_handle_t service,
    const network_provisioning_status_t *status,
    void *user_ctx)
{
    (void)service;
    (void)user_ctx;

    main_refresh_region_once(status->sta_connected);
    // ESP_LOGI(TAG, "Wi-Fi state: sta_connected=%d ap_active=%d mode=%s ap_ssid=%s",
    //          status->sta_connected,
    //          status->ap_active,
    //          status->sta_connected ? "sta+ap" : "ap",
    //          status->ap_ssid[0] ? status->ap_ssid : "(none)");

    mosaic_settings_platform_notify_network_changed();
}

static void on_device_setup_wechat(
    wechat_binding_service_handle_t service,
    const wechat_binding_status_t *status,
    void *user_ctx)
{
    (void)service;
    (void)user_ctx;
    mosaic_setup_wechat_status_t *model = calloc(1, sizeof(*model));
    if (model == NULL) {
        ESP_LOGE(TAG, "Failed to allocate Setup Center WeChat model");
        return;
    }
    model->active = status->active;
    model->configured = status->configured;
    model->persisted = status->persisted;
    model->state = (mosaic_setup_wechat_state_t)status->state;
    strlcpy(model->message, status->message, sizeof(model->message));
    strlcpy(model->qr_payload, status->qr_payload,
            sizeof(model->qr_payload));
    strlcpy(model->account_id, status->account_id,
            sizeof(model->account_id));
    (void)mosaic_setup_set_wechat_status(model);
    free(model);
}

static esp_err_t device_setup_start_wechat(
    void *user_ctx, const char *account_id, bool force)
{
    (void)user_ctx;
    return wechat_binding_service_start(s_wechat_binding, account_id, force,
        WECHAT_BINDING_PERSIST_AUTOMATIC);
}

static esp_err_t device_setup_cancel_wechat(void *user_ctx)
{
    (void)user_ctx;
    return wechat_binding_service_cancel(s_wechat_binding);
}

static void on_region_changed(region_service_handle_t service,
                              const region_service_status_t *status,
                              void *user_ctx)
{
    (void)service;
    (void)user_ctx;
    (void)mosaic_setup_set_region((mosaic_setup_region_t)status->area);
}

static esp_err_t device_setup_detect_region(void *user_ctx, uint32_t timeout_ms)
{
    (void)user_ctx;
    return region_service_detect(s_region_service, timeout_ms);
}

static esp_err_t device_setup_select_region(void *user_ctx, mosaic_setup_region_t region)
{
    (void)user_ctx;
    return region_service_select_area(s_region_service, (region_service_area_t)region);
}

#else
static void on_wifi_state_changed(bool connected, void *user_ctx)
{
    (void)user_ctx;

    main_refresh_region_once(connected);
    wifi_manager_status_t status = {0};
    wifi_manager_get_status(&status);
    const char *ap_ssid = status.ap_active ? status.ap_ssid : NULL;

    ESP_LOGI(TAG, "Wi-Fi state: sta_connected=%d ap_active=%d mode=%s ap_ssid=%s",
             connected,
             status.ap_active,
             status.mode ? status.mode : "off",
             ap_ssid ? ap_ssid : "(none)");

    esp_err_t err = app_claw_set_network_status(connected, ap_ssid);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to update network UI: %s", esp_err_to_name(err));
    }
}
#endif

static esp_err_t main_load_config(app_config_t *config)
{
    return app_config_load(config);
}

#if CONFIG_APP_CLAW_MOSAIC_GSP_ENABLE
static bool main_wifi_config_changed(
    const app_config_t *before,
    const app_config_t *after)
{
    return before == NULL || after == NULL ||
           strcmp(before->wifi_ssid, after->wifi_ssid) != 0 ||
           strcmp(before->wifi_password, after->wifi_password) != 0 ||
           strcmp(before->ap_ssid, after->ap_ssid) != 0 ||
           strcmp(before->ap_password, after->ap_password) != 0 ||
           strcmp(before->ap_behavior, after->ap_behavior) != 0;
}
#endif

static esp_err_t main_save_config_internal(
    const app_config_t *config, bool apply_wifi)
{
    esp_err_t err;
    app_claw_config_t *claw_config = NULL;
#if CONFIG_APP_CLAW_MOSAIC_GSP_ENABLE
    app_config_t *previous_config = NULL;
    bool wifi_changed = true;
    bool asr_changed = true;
#endif

    ESP_RETURN_ON_FALSE(config, ESP_ERR_INVALID_ARG, TAG, "config is NULL");
    ESP_RETURN_ON_ERROR(app_config_validate_wifi(config, NULL), TAG, "Invalid Wi-Fi config");

#if CONFIG_APP_CLAW_MOSAIC_GSP_ENABLE
    previous_config = calloc(1, sizeof(*previous_config));
    if (previous_config != NULL &&
            app_config_load(previous_config) == ESP_OK) {
        wifi_changed = main_wifi_config_changed(
                           previous_config, config);
        asr_changed = main_asr_config_changed(
                          previous_config, config);
    }
    free(previous_config);
#endif

    err = app_config_save(config);
    if (err != ESP_OK) {
        return err;
    }

    claw_config = calloc(1, sizeof(*claw_config));
    if (!claw_config) {
        ESP_LOGW(TAG, "Failed to allocate Claw config for runtime update");
        return ESP_OK;
    }
    app_config_to_claw(config, claw_config);
    err = app_claw_update_config(claw_config);
    free(claw_config);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "Failed to update running Claw config: %s", esp_err_to_name(err));
    }
#if CONFIG_APP_CLAW_MOSAIC_GSP_ENABLE
    audio_capture_handle_t capture = NULL;
    if (asr_changed && audio_hub_get_capture(&capture) == ESP_OK && capture != NULL) {
        err = main_apply_asr_config(config);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Failed to apply saved ASR config: %s",
                     esp_err_to_name(err));
            return err;
        }
    }
    if (apply_wifi && wifi_changed && s_network_provisioning != NULL) {
        err = network_provisioning_service_reload_and_apply(
                  s_network_provisioning);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Failed to apply saved Wi-Fi config: %s",
                     esp_err_to_name(err));
            return err;
        }
    }
#endif
    return ESP_OK;
}

static esp_err_t main_save_config(const app_config_t *config)
{
    return main_save_config_internal(config, true);
}

static esp_err_t main_save_web_config(const app_config_t *config)
{
    return main_save_config_internal(config, false);
}

static void main_copy_claw_to_app_config(const app_claw_config_t *src, app_config_t *dst)
{
    strlcpy(dst->llm_api_key, src->llm_api_key, sizeof(dst->llm_api_key));
    strlcpy(dst->llm_backend_type, src->llm_backend_type, sizeof(dst->llm_backend_type));
    strlcpy(dst->llm_endpoint_provider, src->llm_endpoint_provider, sizeof(dst->llm_endpoint_provider));
    strlcpy(dst->llm_model, src->llm_model, sizeof(dst->llm_model));
    strlcpy(dst->llm_base_url, src->llm_base_url, sizeof(dst->llm_base_url));
    strlcpy(dst->llm_auth_type, src->llm_auth_type, sizeof(dst->llm_auth_type));
    strlcpy(dst->llm_timeout_ms, src->llm_timeout_ms, sizeof(dst->llm_timeout_ms));
    strlcpy(dst->llm_max_tokens, src->llm_max_tokens, sizeof(dst->llm_max_tokens));
    strlcpy(dst->llm_default_image_max_bytes,
            src->llm_default_image_max_bytes,
            sizeof(dst->llm_default_image_max_bytes));
    strlcpy(dst->llm_max_tokens_field, src->llm_max_tokens_field, sizeof(dst->llm_max_tokens_field));
    strlcpy(dst->llm_reasoning_effort, src->llm_reasoning_effort, sizeof(dst->llm_reasoning_effort));
    strlcpy(dst->llm_supports_tools, src->llm_supports_tools, sizeof(dst->llm_supports_tools));
    strlcpy(dst->llm_supports_vision, src->llm_supports_vision, sizeof(dst->llm_supports_vision));
    strlcpy(dst->llm_image_remote_url_only,
            src->llm_image_remote_url_only,
            sizeof(dst->llm_image_remote_url_only));
}

static esp_err_t main_save_claw_config(const app_claw_config_t *config, void *user_ctx)
{
    esp_err_t err;
    app_config_t *app_config = NULL;

    (void)user_ctx;
    ESP_RETURN_ON_FALSE(config, ESP_ERR_INVALID_ARG, TAG, "config is NULL");

    app_config = calloc(1, sizeof(*app_config));
    ESP_RETURN_ON_FALSE(app_config, ESP_ERR_NO_MEM, TAG, "Failed to allocate app config for Claw save");

    err = app_config_load(app_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to load config for Claw save: %s", esp_err_to_name(err));
        free(app_config);
        return err;
    }
    main_copy_claw_to_app_config(config, app_config);
    err = app_config_save(app_config);
    free(app_config);
    return err;
}

static esp_err_t main_get_wifi_status(http_server_wifi_status_t *status)
{
    ESP_RETURN_ON_FALSE(status, ESP_ERR_INVALID_ARG, TAG, "status is NULL");

    wifi_manager_status_t wifi_status = {0};
    wifi_manager_get_status(&wifi_status);
    status->wifi_connected = wifi_status.sta_connected;
    status->ip = wifi_status.sta_ip;
    status->ap_active = wifi_status.ap_active;
    status->ap_ssid = wifi_status.ap_ssid;
    status->ap_ip = wifi_status.ap_ip;
    status->wifi_mode = wifi_status.mode;
    return ESP_OK;
}

static void main_restart_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(500));
    app_cap_system_platform_restart();
}

static esp_err_t main_restart_device(void)
{
    BaseType_t ok = xTaskCreate(main_restart_task, "http_restart", 2048, NULL, 5, NULL);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "Failed to create restart task");
    return ESP_OK;
}

#if CONFIG_APP_CLAW_CAP_IM_WECHAT
#if CONFIG_APP_CLAW_MOSAIC_GSP_ENABLE
static esp_err_t main_wechat_binding_persist(
    const wechat_binding_credentials_t *credentials,
    void *user_ctx)
{
    (void)user_ctx;
    ESP_RETURN_ON_FALSE(credentials != NULL &&
                        credentials->token[0] != '\0',
                        ESP_ERR_INVALID_ARG, TAG,
                        "WeChat credentials are invalid");

    app_config_t *config = calloc(1, sizeof(*config));
    ESP_RETURN_ON_FALSE(config != NULL, ESP_ERR_NO_MEM, TAG,
                        "Failed to allocate WeChat config");
    esp_err_t err = app_config_load(config);
    if (err == ESP_OK) {
        strlcpy(config->wechat_token,
                credentials->token,
                sizeof(config->wechat_token));
        strlcpy(config->wechat_base_url,
                credentials->base_url,
                sizeof(config->wechat_base_url));
        strlcpy(config->wechat_account_id,
                credentials->account_id,
                sizeof(config->wechat_account_id));
        err = main_save_config(config);
    }
    free(config);
    return err;
}

static esp_err_t main_wechat_login_start(
    const char *account_id, bool force)
{
    ESP_RETURN_ON_FALSE(s_wechat_binding != NULL,
                        ESP_ERR_INVALID_STATE, TAG,
                        "WeChat binding service is not ready");
    return wechat_binding_service_start(
               s_wechat_binding, account_id, force,
               WECHAT_BINDING_PERSIST_MANUAL);
}

static esp_err_t main_wechat_login_get_status(
    http_server_wechat_login_status_t *status)
{
    ESP_RETURN_ON_FALSE(status != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "status is NULL");
    ESP_RETURN_ON_FALSE(s_wechat_binding != NULL,
                        ESP_ERR_INVALID_STATE, TAG,
                        "WeChat binding service is not ready");

    wechat_binding_session_t *session =
        calloc(1, sizeof(*session));
    ESP_RETURN_ON_FALSE(session != NULL, ESP_ERR_NO_MEM, TAG,
                        "Failed to allocate login status");
    esp_err_t err = wechat_binding_service_get_session(
                        s_wechat_binding, session);
    if (err == ESP_OK) {
        memset(status, 0, sizeof(*status));
        status->active = session->active;
        status->configured = session->configured;
        status->completed = session->completed;
        status->persisted = session->persisted;
        strlcpy(status->session_key, session->session_key,
                sizeof(status->session_key));
        strlcpy(status->status, session->status,
                sizeof(status->status));
        strlcpy(status->message, session->message,
                sizeof(status->message));
        strlcpy(status->qr_data_url, session->qr_data_url,
                sizeof(status->qr_data_url));
        strlcpy(status->account_id, session->account_id,
                sizeof(status->account_id));
        strlcpy(status->user_id, session->user_id,
                sizeof(status->user_id));
        strlcpy(status->token, session->token,
                sizeof(status->token));
        strlcpy(status->base_url, session->base_url,
                sizeof(status->base_url));
    }
    free(session);
    return err;
}

static esp_err_t main_wechat_login_cancel(void)
{
    ESP_RETURN_ON_FALSE(s_wechat_binding != NULL,
                        ESP_ERR_INVALID_STATE, TAG,
                        "WeChat binding service is not ready");
    return wechat_binding_service_cancel(s_wechat_binding);
}
#else
static esp_err_t main_wechat_login_start(const char *account_id, bool force)
{
    return cap_im_wechat_qr_login_start(account_id, force);
}

static esp_err_t main_wechat_login_get_status(http_server_wechat_login_status_t *status)
{
    esp_err_t ret = ESP_OK;
    cap_im_wechat_qr_login_status_t *raw = NULL;

    ESP_RETURN_ON_FALSE(status, ESP_ERR_INVALID_ARG, TAG, "status is NULL");

    raw = calloc(1, sizeof(*raw));
    ESP_RETURN_ON_FALSE(raw, ESP_ERR_NO_MEM, TAG, "Failed to allocate login status");

    ESP_GOTO_ON_ERROR(cap_im_wechat_qr_login_get_status(raw), cleanup, TAG,
                      "Failed to query WeChat login status");

    memset(status, 0, sizeof(*status));
    status->active = raw->active;
    status->configured = raw->configured;
    status->completed = raw->completed;
    status->persisted = raw->persisted;
    strlcpy(status->session_key, raw->session_key, sizeof(status->session_key));
    strlcpy(status->status, raw->status, sizeof(status->status));
    strlcpy(status->message, raw->message, sizeof(status->message));
    strlcpy(status->qr_data_url, raw->qr_data_url, sizeof(status->qr_data_url));
    strlcpy(status->account_id, raw->account_id, sizeof(status->account_id));
    strlcpy(status->user_id, raw->user_id, sizeof(status->user_id));
    strlcpy(status->token, raw->token, sizeof(status->token));
    strlcpy(status->base_url, raw->base_url, sizeof(status->base_url));

cleanup:
    free(raw);
    return ret;
}

static esp_err_t main_wechat_login_cancel(void)
{
    return cap_im_wechat_qr_login_cancel();
}

static esp_err_t main_wechat_login_mark_persisted(void)
{
    return cap_im_wechat_qr_login_mark_persisted();
}
#endif
#endif

static esp_err_t init_nvs(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    return err;
}

static esp_err_t init_timezone(const char *timezone)
{
    esp_err_t ret = ESP_OK;

    ESP_GOTO_ON_FALSE(timezone && timezone[0] != '\0', ESP_ERR_INVALID_ARG, tz_default, TAG,
                      "Timezone is empty.");
    ESP_GOTO_ON_FALSE(setenv("TZ", timezone, 1) == 0, ESP_FAIL, tz_default, TAG,
                      "Failed to set TZ env");
    tzset();
    ESP_LOGI(TAG, "Timezone set to %s", timezone);
    return ESP_OK;

tz_default:
    assert(setenv("TZ", "CST-8", 1) == 0);
    tzset();
    ESP_LOGI(TAG, "Timezone set to default: CST-8");
    return ret;
}

#if APP_ENABLE_MEM_LOG

#include "esp_gmf_oal_sys.h"

void print_memory_info(const char *tag)
{
    // Get basic heap memory information
    size_t free_heap = esp_get_free_heap_size();
    size_t min_free_heap = esp_get_minimum_free_heap_size();
    
    // Get memory region information
    size_t total_internal = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
    size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t largest_free_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    
    size_t total_spiram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    size_t free_spiram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t largest_free_spiram = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    
    size_t total_dma = heap_caps_get_total_size(MALLOC_CAP_DMA);
    size_t free_dma = heap_caps_get_free_size(MALLOC_CAP_DMA);
    
    // FreeRTOS heap information
    size_t free_rtos_heap = xPortGetFreeHeapSize();
    size_t min_free_rtos_heap = xPortGetMinimumEverFreeHeapSize();
    
    // Calculate usage percentage
    size_t used_heap = total_internal - free_internal;
    float usage_percent = total_internal > 0 ? (float)used_heap * 100.0f / total_internal : 0.0f;
    
    // Print header
    ESP_LOGI(tag, "╔══════════════════════════════════════════════════════════════╗");
    ESP_LOGI(tag, "║              Memory Detail Report                            ║");
    ESP_LOGI(tag, "╠══════════════════════════════════════════════════════════════╣");
    
    // Overall heap memory information
    ESP_LOGI(tag, "║ Overall Heap Memory:                                         ║");
    ESP_LOGI(tag, "║   Current Free Heap:     %8" PRIu32 " bytes (%6.1f KB)          ║", 
             (uint32_t)free_heap, free_heap / 1024.0f);
    ESP_LOGI(tag, "║   Min Free Ever:         %8" PRIu32 " bytes (%6.1f KB)          ║", 
             (uint32_t)min_free_heap, min_free_heap / 1024.0f);
    ESP_LOGI(tag, "╠══════════════════════════════════════════════════════════════╣");
    
    // Internal memory region (SRAM)
    ESP_LOGI(tag, "║ Internal Memory (SRAM):                                      ║");
    ESP_LOGI(tag, "║   Total Capacity:        %8" PRIu32 " bytes (%6.1f KB)          ║", 
             (uint32_t)total_internal, total_internal / 1024.0f);
    ESP_LOGI(tag, "║   Used:                  %8" PRIu32 " bytes (%6.1f KB) [%5.1f%%] ║", 
             (uint32_t)used_heap, used_heap / 1024.0f, usage_percent);
    ESP_LOGI(tag, "║   Free:                  %8" PRIu32 " bytes (%6.1f KB)          ║", 
             (uint32_t)free_internal, free_internal / 1024.0f);
    ESP_LOGI(tag, "║   Largest Free Block:    %8" PRIu32 " bytes (%6.1f KB)          ║", 
             (uint32_t)largest_free_internal, largest_free_internal / 1024.0f);
    
    // SPI RAM region (if exists)
    if (total_spiram > 0) {
        ESP_LOGI(tag, "╠══════════════════════════════════════════════════════════════╣");
        ESP_LOGI(tag, "║ SPI RAM Memory:                                              ║");
        ESP_LOGI(tag, "║   Total Capacity:        %8" PRIu32 " bytes (%6.1f KB)          ║", 
                 (uint32_t)total_spiram, total_spiram / 1024.0f);
        ESP_LOGI(tag, "║   Free:                  %8" PRIu32 " bytes (%6.1f KB)          ║", 
                 (uint32_t)free_spiram, free_spiram / 1024.0f);
        ESP_LOGI(tag, "║   Largest Free Block:    %8" PRIu32 " bytes (%6.1f KB)          ║", 
                 (uint32_t)largest_free_spiram, largest_free_spiram / 1024.0f);
    }
    
    // DMA memory region
    if (total_dma > 0) {
        ESP_LOGI(tag, "╠══════════════════════════════════════════════════════════════╣");
        ESP_LOGI(tag, "║ DMA Memory:                                                  ║");
        ESP_LOGI(tag, "║   Total Capacity:        %8" PRIu32 " bytes (%6.1f KB)          ║", 
                 (uint32_t)total_dma, total_dma / 1024.0f);
        ESP_LOGI(tag, "║   Free:                  %8" PRIu32 " bytes (%6.1f KB)          ║", 
                 (uint32_t)free_dma, free_dma / 1024.0f);
    }
    
    // FreeRTOS heap information
    ESP_LOGI(tag, "╠══════════════════════════════════════════════════════════════╣");
    ESP_LOGI(tag, "║ FreeRTOS Heap:                                               ║");
    ESP_LOGI(tag, "║   Current Free:          %8" PRIu32 " bytes (%6.1f KB)          ║", 
             (uint32_t)free_rtos_heap, free_rtos_heap / 1024.0f);
    ESP_LOGI(tag, "║   Min Free Ever:         %8" PRIu32 " bytes (%6.1f KB)          ║", 
             (uint32_t)min_free_rtos_heap, min_free_rtos_heap / 1024.0f);
    
    // Memory health status
    ESP_LOGI(tag, "╠══════════════════════════════════════════════════════════════╣");
    if (free_heap < 10 * 1024) {
        ESP_LOGW(tag, "║ WARNING: Free memory below 10KB, possible memory leak!       ║");
    } else if (free_heap < 50 * 1024) {
        ESP_LOGW(tag, "║ CAUTION: Free memory below 50KB, monitor usage carefully     ║");
    } else {
        ESP_LOGI(tag, "║ Status: OK                                                   ║");
    }
    
    // Footer
    ESP_LOGI(tag, "╚══════════════════════════════════════════════════════════════╝");
}

static void memory_monitor_task(void *arg)
{
    (void)arg;
    #define PERF_REPORT_INTERVAL_MS 5000
    
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(PERF_REPORT_INTERVAL_MS));
        
       esp_gmf_oal_sys_get_real_time_stats(PERF_REPORT_INTERVAL_MS, 0);
       print_memory_info(TAG);
        
        ESP_LOGI(TAG, "=====================================================\n");
    }
}
#endif

static void main_restore_display_rotation(void)
{
    esp_err_t err = app_settings_service_restore_display(s_app_settings);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Saved display rotation was not restored: %s",
                 esp_err_to_name(err));
    }
}

static void main_restore_display_brightness(void)
{
    esp_err_t err = app_settings_service_restore_brightness(s_app_settings);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Saved display brightness was not restored: %s",
                 esp_err_to_name(err));
    }
}

static esp_err_t main_install_touch_mux(void)
{
#if CONFIG_ESP_BOARD_DEV_LCD_TOUCH_SUPPORT
    void *device_handle = NULL;
    ESP_RETURN_ON_ERROR(esp_board_manager_get_device_handle(ESP_BOARD_DEVICE_NAME_LCD_TOUCH, &device_handle), TAG,
                        "Get LCD touch handle failed");
    dev_lcd_touch_handles_t *touch_handles = device_handle;
    ESP_RETURN_ON_FALSE(touch_handles != NULL && touch_handles->touch_handle != NULL, ESP_ERR_INVALID_STATE, TAG,
                        "LCD touch handle is invalid");

    esp_lcd_touch_handle_t mux = NULL;
    esp_lcd_touch_mux_config_t config = ESP_LCD_TOUCH_MUX_CONFIG_DEFAULT();
    config.own_physical_handle = true;
    ESP_RETURN_ON_ERROR(esp_lcd_touch_mux_new(touch_handles->touch_handle, &config, &mux), TAG,
                        "Create LCD touch mux failed");
    touch_handles->touch_handle = mux;
    ESP_LOGI(TAG, "LCD touch mux installed");
#endif
    return ESP_OK;
}

void app_main(void)
{
    /* Count early startup crashes toward ESP-Iris crash-loop recovery. */
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_iris_boot_probe());
#if defined(ESP_MOSAICO_REMOTE_DEBUG) && APP_ENABLE_CLAW_TASKS
    (void)esp_remote_mosaic_adapter_start();
#endif
    esp_log_level_set("esp-x509-crt-bundle", ESP_LOG_WARN);
    esp_log_level_set("http_reuse", ESP_LOG_WARN);

    ESP_LOGI(TAG, "Starting app");
    ESP_LOGI(TAG, "ESP-Claw version: %s", claw_get_version());
    ESP_LOGI(TAG, "ESP-Claw git version: %s", claw_get_git_version());
    ESP_LOGI(TAG, "Edge Agent version: %s", edge_agent_get_version());
    ESP_ERROR_CHECK(app_allocate_runtime_state());
    ESP_ERROR_CHECK(init_nvs());
    /* Keep Iris OTA and Vibe Mode entry reachable even if later startup fails. */
    iris_ota_support_start();
    ESP_ERROR_CHECK(app_config_init());
    bool factory_reset_pending = false;
    ESP_ERROR_CHECK(app_factory_reset_is_pending(&factory_reset_pending));
    if (factory_reset_pending) {
        /* Retry the settings erase in case power was lost after the durable
         * reset request but before the UI-side erase completed. */
        ESP_ERROR_CHECK(app_config_reset_all());
    }
    ESP_ERROR_CHECK(app_config_load(s_config));
    app_config_to_claw(s_config, s_claw_config);
    init_timezone(app_config_get_timezone(s_config)); // no need to check error
    /* BSP setup initializes the custom I2C provider through Board Manager. */
    ESP_ERROR_CHECK(claw_hw_registry_create(&s_hw_registry));
    ESP_ERROR_CHECK(app_claw_hw_bridge_init(s_hw_registry));
#if CONFIG_ESP_BOARD_ESP_MOSAICO
    ESP_ERROR_CHECK(mosaico_bsp_bmgr_init());
    ESP_ERROR_CHECK(trial_provider_validate_hmac_efuse_key());
#endif
    ESP_ERROR_CHECK(region_service_create(
        &(region_service_config_t) {
            .geoip_url = CONFIG_REGION_SERVICE_GEOIP_URL,
        },
        &s_region_service));
    ESP_ERROR_CHECK(trial_provider_init(&(trial_provider_config_t) {
        .region_service = s_region_service,
    }));
    ESP_ERROR_CHECK(esp_board_manager_init());
    ESP_ERROR_CHECK(main_install_touch_mux());
#if !CONFIG_APP_CLAW_MOSAIC_GSP_ENABLE
    ESP_ERROR_CHECK(mosaico_camera_service_init());
#endif
    ESP_ERROR_CHECK(app_fs_init());

    if (factory_reset_pending) {
        ESP_LOGW(TAG, "Completing pending factory data reset");
        /* No data-consuming service has started yet, so files cannot be
         * recreated while the reset is in progress. Keep the pending flag
         * until every operation succeeds so an interrupted reset is retried. */
        ESP_ERROR_CHECK(app_fs_factory_reset());
        ESP_ERROR_CHECK(weather_service_erase_cache());
        ESP_ERROR_CHECK(region_service_reset(s_region_service));
        ESP_ERROR_CHECK(app_factory_reset_complete());
        ESP_LOGW(TAG, "Factory data reset complete");
    }

    /* Publish the resolved storage roots so any component can compose paths
     * without knowing whether data lives on flash or an SD card. */
    ESP_ERROR_CHECK(claw_paths_set(CLAW_PATH_DATA, app_fs_storage_base_path()));
    ESP_ERROR_CHECK(claw_paths_set(CLAW_PATH_SYSTEM, app_fs_system_base_path()));
    ESP_ERROR_CHECK(claw_paths_set_space_provider(CLAW_PATH_DATA,
                                                  app_fs_get_storage_space,
                                                  NULL));

    ESP_ERROR_CHECK(app_settings_service_create(&s_app_settings));

#if CONFIG_APP_CLAW_MOSAIC_GSP_ENABLE
    ESP_ERROR_CHECK(weather_service_init(&(weather_service_config_t) {
        .user_agent = APP_WEATHER_USER_AGENT,
        .refresh_interval_ms = 60U * 60U * 1000U,
        .stale_after_ms = 6U * 60U * 60U * 1000U,
    }));
    if (APP_ENABLE_CLAW_TASKS) {
        ESP_ERROR_CHECK(network_provisioning_service_create(
            &s_network_provisioning));
        ESP_ERROR_CHECK(network_provisioning_service_register_cb(
            s_network_provisioning,
            on_network_provisioning_changed,
            NULL));
        ESP_ERROR_CHECK(wechat_binding_service_create(
            &(wechat_binding_service_config_t) {
                .persist = main_wechat_binding_persist,
                .initially_configured =
                    s_config->wechat_token[0] != '\0' &&
                    s_config->wechat_base_url[0] != '\0',
                .initial_account_id = s_config->wechat_account_id,
            },
            &s_wechat_binding));
        ESP_ERROR_CHECK(mosaic_setup_configure_wechat(
            &(mosaic_setup_wechat_ops_t) {
                .start = device_setup_start_wechat,
                .cancel = device_setup_cancel_wechat,
            }));
        ESP_ERROR_CHECK(wechat_binding_service_register_cb(
            s_wechat_binding,
            on_device_setup_wechat,
            NULL));
        wechat_binding_status_t setup_wechat = {0};
        ESP_ERROR_CHECK(wechat_binding_service_get_status(
            s_wechat_binding, &setup_wechat));
        on_device_setup_wechat(s_wechat_binding, &setup_wechat, NULL);
    }
    ESP_ERROR_CHECK(mosaic_setup_configure_region(
        &(mosaic_setup_region_ops_t) {
            .detect = device_setup_detect_region,
            .select = device_setup_select_region,
        }));
    ESP_ERROR_CHECK(region_service_register_cb(s_region_service, on_region_changed, NULL));
    region_service_status_t region_status;
    ESP_ERROR_CHECK(region_service_get_status(s_region_service, &region_status));
    on_region_changed(s_region_service, &region_status, NULL);
    ESP_ERROR_CHECK(mosaic_settings_platform_init(
        &(mosaic_settings_platform_config_t) {
            .settings = s_app_settings,
            .network_provisioning = s_network_provisioning,
            .save_config = main_save_config,
        }));
#if CONFIG_ESP_BOARD_ESP_MOSAICO
    ESP_ERROR_CHECK(mosaic_imu_platform_init());
#endif
#endif

#if !CONFIG_APP_CLAW_MOSAIC_GSP_ENABLE
    ESP_ERROR_CHECK(app_claw_ui_start());
    main_restore_display_rotation();
    main_restore_display_brightness();
#else
    /* Cache display settings before presenter/GSP startup. The presenter
     * applies the target brightness once, before rendering can use the LCD
     * SPI bus. */
    main_restore_display_rotation();
    main_restore_display_brightness();
    ESP_ERROR_CHECK(mosaic_ui_start());
#endif

    if (!APP_ENABLE_CLAW_TASKS) {
        ESP_LOGW(TAG,
                 "Claw background services disabled: Wi-Fi, network, HTTP, "
                 "bindings, audio/ASR, capabilities, and agent not started");
#if CONFIG_APP_CLAW_MOSAIC_GSP_ENABLE
        ESP_ERROR_CHECK(mosaico_camera_service_init());
        esp_err_t battery_monitor_err =
            mosaic_settings_platform_start_battery_monitor();
        if (battery_monitor_err != ESP_OK) {
            ESP_LOGW(TAG, "battery monitor unavailable: %s",
                     esp_err_to_name(battery_monitor_err));
        }
        esp_err_t button_err = mosaic_button_platform_init();
        if (button_err != ESP_OK) {
            ESP_LOGW(TAG, "Mosaic buttons unavailable: %s",
                     esp_err_to_name(button_err));
        }
#endif
        esp_err_t recovery_err = app_fs_wait_recovery();
        if (recovery_err != ESP_OK) {
            ESP_LOGW(TAG, "DATA recovery incomplete: %s", esp_err_to_name(recovery_err));
        } else {
            ESP_ERROR_CHECK_WITHOUT_ABORT(app_recovery_mark_healthy());
        }
        app_free_runtime_state();
        return;
    }

    ESP_ERROR_CHECK(wifi_manager_init());

    ESP_ERROR_CHECK(http_server_init(&(http_server_config_t) {
        .storage_base_path = app_fs_storage_base_path(),
        .services = {
            .load_config = main_load_config,
            .save_config = main_save_web_config,
            .get_wifi_status = main_get_wifi_status,
            .restart_device = main_restart_device,
#if CONFIG_APP_CLAW_CAP_IM_WECHAT
            .wechat_login_start = main_wechat_login_start,
            .wechat_login_get_status = main_wechat_login_get_status,
            .wechat_login_cancel = main_wechat_login_cancel,
#if !CONFIG_APP_CLAW_MOSAIC_GSP_ENABLE
            .wechat_login_mark_persisted = main_wechat_login_mark_persisted,
#endif
#endif
        },
    }));
#if !CONFIG_APP_CLAW_MOSAIC_GSP_ENABLE
    ESP_ERROR_CHECK(wifi_manager_register_state_callback(on_wifi_state_changed, NULL));
#endif

    log_wifi_startup_config(s_config);

    bool wifi_enabled = true;
    esp_err_t wifi_enabled_err = app_settings_service_get_wifi_enabled(
        s_app_settings, &wifi_enabled);
    if (wifi_enabled_err != ESP_OK) {
        ESP_LOGW(TAG, "Saved Wi-Fi state unavailable, defaulting on: %s",
                 esp_err_to_name(wifi_enabled_err));
        wifi_enabled = true;
    }

    esp_err_t wifi_err = wifi_manager_start(&(wifi_manager_config_t) {
        .sta_ssid = s_config->wifi_ssid,
        .sta_password = s_config->wifi_password,
        .ap_ssid = s_config->ap_ssid[0] ? s_config->ap_ssid : NULL,
        .ap_password = s_config->ap_password[0] ? s_config->ap_password : NULL,
        .ap_behavior = s_config->ap_behavior,
        .start_disabled = !wifi_enabled,
    });
    if (wifi_err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi start failed: %s", esp_err_to_name(wifi_err));
    } else {
#if CONFIG_APP_CLAW_MOSAIC_GSP_ENABLE
        ESP_ERROR_CHECK(network_provisioning_service_start(
            s_network_provisioning));
#else
        ESP_ERROR_CHECK(http_server_start());
#endif
        if (captive_dns_start(&(captive_dns_config_t) {
                .ap_netif = wifi_manager_get_ap_netif(),
                .configure_dhcp_dns = true,
            }) != ESP_OK) {
            ESP_LOGW(TAG, "Captive DNS could not start, portal pop-up disabled");
        }

#if !CONFIG_APP_CLAW_MOSAIC_GSP_ENABLE
        if (s_config->wifi_ssid[0] != '\0') {
            esp_err_t wait_err = wifi_manager_wait_connected(30000);
            if (wait_err == ESP_OK) {
                wifi_manager_status_t status = {0};
                wifi_manager_get_status(&status);
                ESP_LOGI(TAG, "Wi-Fi STA ready: %s", status.sta_ip);
            } else if (wait_err == ESP_ERR_TIMEOUT) {
                wifi_manager_status_t status = {0};
                wifi_manager_get_status(&status);
                ESP_LOGW(TAG,
                         "Wi-Fi STA not connected within wait window; retrying in background: mode=%s ap_active=%d ap_ip=%s",
                         status.mode ? status.mode : "off",
                         status.ap_active,
                         status.ap_ip ? status.ap_ip : "0.0.0.0");
            } else {
                ESP_LOGW(TAG, "Wi-Fi STA wait returned error: %s", esp_err_to_name(wait_err));
            }
        }
#endif

        wifi_manager_status_t status = {0};
        wifi_manager_get_status(&status);
        if (status.ap_active) {
            const char *portal_auth = s_config->ap_password[0] ? "wpa2" : "open";
            ESP_LOGW(TAG,
                     "*** Provisioning portal: SSID=\"%s\" (auth=%s) IP=%s URL=http://%s/ ***",
                     status.ap_ssid,
                     portal_auth,
                     status.ap_ip,
                     status.ap_ip);
        }
    }

#if CONFIG_APP_CLAW_MOSAIC_GSP_ENABLE
    ESP_ERROR_CHECK(app_capabilities_register_external_group(
        &(app_capability_external_group_t) {
            .group_id = "cap_im_ai_create",
            .display_name = "Mosaico AI Create",
            .llm_visible_by_default = false,
            .reg = main_register_ai_create_capability,
        }));
#endif
#if CONFIG_APP_CLAW_MOSAIC_GSP_ENABLE
    ESP_ERROR_CHECK(app_cap_system_platform_set_battery_provider(
        mosaic_battery_platform_get_info, NULL));
#endif
    ESP_ERROR_CHECK(app_cap_system_platform_init(s_app_settings));
    ESP_ERROR_CHECK(app_claw_set_save_config_callback(main_save_claw_config, NULL));
    ESP_ERROR_CHECK(app_claw_set_network_ready_callback(main_network_ready, NULL));
#if CONFIG_APP_CLAW_MOSAIC_GSP_ENABLE
    ESP_ERROR_CHECK(mosaico_camera_service_init());
    esp_err_t battery_monitor_err = mosaic_settings_platform_start_battery_monitor();
    if (battery_monitor_err != ESP_OK) {
        ESP_LOGW(TAG, "battery monitor unavailable: %s", esp_err_to_name(battery_monitor_err));
    }
    esp_err_t button_err = mosaic_button_platform_init();
    if (button_err != ESP_OK) {
        ESP_LOGW(TAG, "Mosaic buttons unavailable: %s", esp_err_to_name(button_err));
    }
#endif
    esp_err_t recovery_err = app_fs_wait_recovery();
    if (recovery_err != ESP_OK) {
        ESP_LOGW(TAG, "DATA recovery incomplete before Claw start: %s", esp_err_to_name(recovery_err));
    }
#if CONFIG_ESP_BOARD_ESP_MOSAICO && CONFIG_ESP_BOARD_DEV_AUDIO_CODEC_SUPPORT
    ESP_ERROR_CHECK(esp_board_manager_init_device_by_name(ESP_BOARD_DEVICE_NAME_AUDIO_DAC));
    ESP_ERROR_CHECK(esp_board_manager_init_device_by_name(ESP_BOARD_DEVICE_NAME_AUDIO_ADC));
#endif
    ESP_ERROR_CHECK(app_claw_start(s_claw_config, s_hw_registry));
#if CONFIG_APP_CLAW_MOSAIC_GSP_ENABLE
#if CONFIG_APP_CLAW_ENABLE_CLI
    ESP_ERROR_CHECK_WITHOUT_ABORT(mosaic_ui_diagnostics_register());
#endif
    ESP_ERROR_CHECK(weather_service_start());
#endif
    ESP_ERROR_CHECK(main_apply_asr_config(s_config));
    esp_err_t restore_err = app_settings_service_restore_audio(s_app_settings);
    if (restore_err != ESP_OK) {
        ESP_LOGW(TAG, "Saved audio volume was not restored: %s",
                 esp_err_to_name(restore_err));
    }
#if CONFIG_APP_CLAW_MOSAIC_GSP_ENABLE
    if (wifi_err == ESP_OK) {
        ESP_ERROR_CHECK(http_server_start());
    }
#endif
#if CONFIG_APP_CLAW_CAP_IM_LOCAL
    ESP_ERROR_CHECK(http_server_webim_bind_im());
#endif

    /* Confirm local startup before waiting for Wi-Fi. An offline or unpaired
     * device is healthy; incomplete filesystem recovery is not. */
    if (recovery_err == ESP_OK) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(app_recovery_mark_healthy());
    }

#if CONFIG_APP_CLAW_MOSAIC_GSP_ENABLE
    if (wifi_err == ESP_OK && s_config->wifi_ssid[0] != '\0') {
        esp_err_t wait_err = wifi_manager_wait_connected(30000);
        if (wait_err == ESP_OK) {
            wifi_manager_status_t status = {0};
            wifi_manager_get_status(&status);
            ESP_LOGI(TAG, "Wi-Fi STA ready: %s", status.sta_ip);
        } else if (wait_err == ESP_ERR_TIMEOUT) {
            ESP_LOGW(TAG, "Wi-Fi is reconnecting in the background");
        } else {
            ESP_LOGW(TAG, "Wi-Fi STA wait returned error: %s",
                     esp_err_to_name(wait_err));
        }
    }
#endif

    register_wifi_command();

    const vps_bridge_callbacks_t vps_cbs = {
        .on_stt = main_on_vps_stt,
        .on_tts_text = main_on_vps_tts_text,
        .on_wake_ignored = main_on_vps_wake_ignored,
        .on_tool_call = main_on_vps_tool_call,
        .on_connection_changed = main_on_vps_conn_changed,
        .on_tts_pcm = main_on_tts_pcm,
    };
    ESP_ERROR_CHECK_WITHOUT_ABORT(vps_bridge_init(&vps_cbs));

    const ze_buddy_ui_callbacks_t eyes_cbs = {
        .on_tap = main_on_eyes_tap,
        .on_long_press_10s = main_on_eyes_long_press_10s,
        .on_wifi_scan_req = main_on_wifi_scan_req,
        .on_wifi_connect = main_on_wifi_connect,
    };
    ESP_ERROR_CHECK_WITHOUT_ABORT(ze_buddy_ui_start(&eyes_cbs));

    const bool has_wifi = (s_config->wifi_ssid[0] != '\0');
    const bool has_vps = (s_config->vps_ws_url[0] != '\0');
    const bool has_token = (s_config->vps_auth_token[0] != '\0');
    if (has_wifi && has_vps && has_token) {
        ze_buddy_ui_set_state(ZE_BUDDY_UI_CONNECTING, "Conectando à VPS...");
        ESP_ERROR_CHECK_WITHOUT_ABORT(vps_bridge_start(s_config));
    } else if (has_wifi && has_vps) {
        ze_buddy_ui_set_state(ZE_BUDDY_UI_CONNECTING, "Gerando codigo de pareamento...");
        ESP_ERROR_CHECK_WITHOUT_ABORT(vps_bridge_start_pairing(s_config, main_on_vps_pair_event, NULL));
    } else {
        ze_buddy_ui_set_state(ZE_BUDDY_UI_CONNECTING, "Escolha sua rede Wi-Fi");
        ze_buddy_ui_open_wifi_setup();
    }

#if APP_ENABLE_MEM_LOG
    xTaskCreate(memory_monitor_task, "mem_mon", 4096, NULL, 1, NULL);
#endif

    app_free_runtime_state();
}
