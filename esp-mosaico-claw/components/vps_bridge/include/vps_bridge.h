/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_config.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Callback executado quando a VPS retorna transcrição STT. */
typedef void (*vps_bridge_stt_cb_t)(const char *text, void *user_ctx);

/** Callback executado quando a VPS envia o texto da resposta TTS. */
typedef void (*vps_bridge_tts_text_cb_t)(const char *text, void *user_ctx);

/** Callback executado quando a checagem de wake-word foi ignorada. */
typedef void (*vps_bridge_wake_ignored_cb_t)(void *user_ctx);

/** Callback executado ao receber chunks de áudio PCM (TTS) da VPS. */
typedef void (*vps_bridge_tts_pcm_cb_t)(const uint8_t *pcm, size_t len, bool is_start, bool is_end, void *user_ctx);

/** Callback executado quando uma tool MCP da placa é chamada pela VPS. */
typedef esp_err_t (*vps_bridge_tool_cb_t)(
    const char *tool_name,
    const char *args_json,
    char *result_buf,
    size_t result_buf_len,
    void *user_ctx);

/** Callback executado quando a VPS envia uma atualização de config. */
typedef void (*vps_bridge_config_cb_t)(const app_config_t *new_cfg, void *user_ctx);

/** Callback executado quando o WebSocket conecta ou desconecta da VPS. */
typedef void (*vps_bridge_conn_cb_t)(bool connected, void *user_ctx);

/** Callback executado durante o pareamento por código de 6 dígitos. */
typedef void (*vps_bridge_pair_cb_t)(const char *code, bool paired, void *user_ctx);

typedef struct {
    vps_bridge_stt_cb_t on_stt;
    vps_bridge_tts_text_cb_t on_tts_text;
    vps_bridge_wake_ignored_cb_t on_wake_ignored;
    vps_bridge_tts_pcm_cb_t on_tts_pcm;
    vps_bridge_tool_cb_t on_tool_call;
    vps_bridge_config_cb_t on_config_updated;
    vps_bridge_conn_cb_t on_connection_changed;
    void *user_ctx;
} vps_bridge_callbacks_t;

esp_err_t vps_bridge_init(const vps_bridge_callbacks_t *callbacks);
esp_err_t vps_bridge_start(const app_config_t *cfg);
esp_err_t vps_bridge_start_pairing(const app_config_t *cfg, vps_bridge_pair_cb_t cb, void *user_ctx);
void vps_bridge_stop(void);
bool vps_bridge_is_connected(void);

esp_err_t vps_bridge_sync_config(const app_config_t *cfg);
esp_err_t vps_bridge_send_audio_start(uint32_t sample_rate);
esp_err_t vps_bridge_send_audio_chunk(const uint8_t *pcm, size_t len);
esp_err_t vps_bridge_send_audio_end(void);
esp_err_t vps_bridge_send_audio_end_ex(bool wake_check);
esp_err_t vps_bridge_request_tts(const char *text, const char *voice);

/** Chama uma tool MCP hospedada na VPS (ESP -> VPS). */
esp_err_t vps_bridge_call_mcp(
    const char *method,
    const char *params_json,
    char *out_buf,
    size_t out_len,
    uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
