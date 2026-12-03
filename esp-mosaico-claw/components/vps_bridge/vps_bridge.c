/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "vps_bridge.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "vps_bridge";

typedef struct {
    bool initialized;
    bool connected;
    bool tts_streaming;
    esp_websocket_client_handle_t client;
    vps_bridge_callbacks_t callbacks;
    app_config_t cfg;
    SemaphoreHandle_t lock;
    SemaphoreHandle_t rpc_sem;
    char pending_rpc_id[48];
    char *pending_rpc_result;
    size_t pending_rpc_result_len;
    char *rx_accum;
    size_t rx_accum_len;
    size_t rx_accum_cap;
} vps_bridge_ctx_t;

static vps_bridge_ctx_t s_ctx;

static cJSON *build_tools_array(void)
{
    cJSON *arr = cJSON_CreateArray();
    struct {
        const char *name;
        const char *desc;
    } tools[] = {
        {"audio.speak", "Reproduz texto via TTS no alto-falante da ESP-Mosaico"},
        {"audio.set_volume", "Ajusta o volume de áudio (0-100)"},
        {"ui.show_message", "Exibe mensagem ou notificação na tela 480x480"},
        {"ui.set_brightness", "Ajusta o brilho da tela (10-100)"},
        {"ui.open_app", "Abre um app na tela (ai_create, settings, camera, etc.)"},
        {"system.get_status", "Retorna status de memória, Wi-Fi, uptime e versão"},
        {"system.update_config", "Atualiza configurações em NVS na placa"},
        {"system.reboot", "Reinicia a placa ESP-Mosaico"},
        {"lua.eval", "Executa um script Lua no runtime ESP-Claw"},
        {"camera.capture", "Captura foto da câmera da placa"},
    };
    for (size_t i = 0; i < sizeof(tools) / sizeof(tools[0]); i++) {
        cJSON *t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "name", tools[i].name);
        cJSON_AddStringToObject(t, "description", tools[i].desc);
        cJSON *schema = cJSON_CreateObject();
        cJSON_AddStringToObject(schema, "type", "object");
        cJSON_AddItemToObject(t, "inputSchema", schema);
        cJSON_AddItemToArray(arr, t);
    }
    return arr;
}

static cJSON *build_sync_config_json(const app_config_t *cfg)
{
    cJSON *c = cJSON_CreateObject();
    cJSON_AddNumberToObject(c, "version", atoi(cfg->vps_cfg_version));
    cJSON_AddNumberToObject(c, "updated_at", strtoll(cfg->vps_cfg_updated_at, NULL, 10));
    cJSON_AddStringToObject(c, "llm_base_url", cfg->llm_base_url);
    cJSON_AddStringToObject(c, "llm_api_key", cfg->llm_api_key);
    cJSON_AddStringToObject(c, "llm_model", cfg->llm_model);
    cJSON_AddStringToObject(c, "ui_theme", cfg->ui_mode[0] ? cfg->ui_mode : "xiaozhi");
    return c;
}

static esp_err_t send_json_obj(cJSON *obj)
{
    if (!s_ctx.client || !esp_websocket_client_is_connected(s_ctx.client)) {
        return ESP_ERR_INVALID_STATE;
    }
    char *txt = cJSON_PrintUnformatted(obj);
    if (!txt) {
        return ESP_ERR_NO_MEM;
    }
    int sent = esp_websocket_client_send_text(s_ctx.client, txt, (int)strlen(txt), pdMS_TO_TICKS(3000));
    cJSON_free(txt);
    return sent >= 0 ? ESP_OK : ESP_FAIL;
}

static void apply_vps_config(const cJSON *cfg_obj)
{
    if (!cJSON_IsObject(cfg_obj)) {
        return;
    }
    bool changed = false;
    const cJSON *v = cJSON_GetObjectItem(cfg_obj, "version");
    const cJSON *ts = cJSON_GetObjectItem(cfg_obj, "updated_at");
    const cJSON *url = cJSON_GetObjectItem(cfg_obj, "llm_base_url");
    const cJSON *key = cJSON_GetObjectItem(cfg_obj, "llm_api_key");
    const cJSON *model = cJSON_GetObjectItem(cfg_obj, "llm_model");
    const cJSON *theme = cJSON_GetObjectItem(cfg_obj, "ui_theme");

    if (cJSON_IsNumber(v)) {
        snprintf(s_ctx.cfg.vps_cfg_version, sizeof(s_ctx.cfg.vps_cfg_version), "%d", v->valueint);
        changed = true;
    }
    if (cJSON_IsNumber(ts)) {
        snprintf(s_ctx.cfg.vps_cfg_updated_at, sizeof(s_ctx.cfg.vps_cfg_updated_at), "%lld", (long long)ts->valuedouble);
        changed = true;
    }
    if (cJSON_IsString(url) && url->valuestring[0]) {
        snprintf(s_ctx.cfg.llm_base_url, sizeof(s_ctx.cfg.llm_base_url), "%s", url->valuestring);
        snprintf(s_ctx.cfg.llm_endpoint_provider, sizeof(s_ctx.cfg.llm_endpoint_provider), "custom");
        changed = true;
    }
    if (cJSON_IsString(key) && key->valuestring[0]) {
        snprintf(s_ctx.cfg.llm_api_key, sizeof(s_ctx.cfg.llm_api_key), "%s", key->valuestring);
        changed = true;
    }
    if (cJSON_IsString(model) && model->valuestring[0]) {
        snprintf(s_ctx.cfg.llm_model, sizeof(s_ctx.cfg.llm_model), "%s", model->valuestring);
        changed = true;
    }
    if (cJSON_IsString(theme) && theme->valuestring[0]) {
        snprintf(s_ctx.cfg.ui_mode, sizeof(s_ctx.cfg.ui_mode), "%s", theme->valuestring);
        changed = true;
    }

    if (changed) {
        esp_err_t err = app_config_save(&s_ctx.cfg);
        ESP_LOGI(TAG, "Configuração sincronizada da VPS salva em NVS (%s)", esp_err_to_name(err));
        if (s_ctx.callbacks.on_config_updated) {
            s_ctx.callbacks.on_config_updated(&s_ctx.cfg, s_ctx.callbacks.user_ctx);
        }
    }
}

static void handle_device_mcp_request(const cJSON *payload)
{
    const cJSON *id_item = cJSON_GetObjectItem(payload, "id");
    const cJSON *method_item = cJSON_GetObjectItem(payload, "method");
    const cJSON *params = cJSON_GetObjectItem(payload, "params");

    cJSON *env = cJSON_CreateObject();
    cJSON_AddStringToObject(env, "type", "mcp_response");
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddStringToObject(resp, "jsonrpc", "2.0");
    if (id_item) {
        cJSON_AddItemReferenceToObject(resp, "id", (cJSON *)id_item);
    }

    const char *method = cJSON_IsString(method_item) ? method_item->valuestring : "";
    if (strcmp(method, "tools/list") == 0) {
        cJSON *result = cJSON_CreateObject();
        cJSON_AddItemToObject(result, "tools", build_tools_array());
        cJSON_AddItemToObject(resp, "result", result);
    } else if (strcmp(method, "tools/call") == 0 && cJSON_IsObject(params)) {
        const cJSON *name_item = cJSON_GetObjectItem(params, "name");
        const cJSON *args_item = cJSON_GetObjectItem(params, "arguments");
        const char *tool_name = cJSON_IsString(name_item) ? name_item->valuestring : "";
        char *args_str = args_item ? cJSON_PrintUnformatted(args_item) : strdup("{}");

        char out_buf[1024] = {0};
        esp_err_t err = ESP_ERR_NOT_SUPPORTED;
        if (strcmp(tool_name, "system.get_status") == 0) {
            snprintf(out_buf, sizeof(out_buf),
                     "{\"free_heap\":%lu,\"uptime_s\":%lld,\"device_id\":\"%s\"}",
                     (unsigned long)esp_get_free_heap_size(),
                     (long long)(esp_timer_get_time() / 1000000LL),
                     s_ctx.cfg.vps_device_id);
            err = ESP_OK;
        } else if (strcmp(tool_name, "system.update_config") == 0 && cJSON_IsObject(args_item)) {
            apply_vps_config(args_item);
            snprintf(out_buf, sizeof(out_buf), "{\"updated\":true}");
            err = ESP_OK;
        } else if (strcmp(tool_name, "system.reboot") == 0) {
            snprintf(out_buf, sizeof(out_buf), "{\"rebooting\":true}");
            err = ESP_OK;
        } else if (s_ctx.callbacks.on_tool_call) {
            err = s_ctx.callbacks.on_tool_call(
                tool_name, args_str ? args_str : "{}", out_buf, sizeof(out_buf), s_ctx.callbacks.user_ctx);
        }

        if (args_str) {
            free(args_str);
        }

        if (err == ESP_OK) {
            cJSON *result = cJSON_CreateObject();
            cJSON *content = cJSON_CreateArray();
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "type", "text");
            cJSON_AddStringToObject(item, "text", out_buf[0] ? out_buf : "{\"ok\":true}");
            cJSON_AddItemToArray(content, item);
            cJSON_AddItemToObject(result, "content", content);
            cJSON_AddItemToObject(resp, "result", result);
        } else {
            cJSON *e = cJSON_CreateObject();
            cJSON_AddNumberToObject(e, "code", -32000);
            cJSON_AddStringToObject(e, "message", esp_err_to_name(err));
            cJSON_AddItemToObject(resp, "error", e);
        }

        if (strcmp(tool_name, "system.reboot") == 0) {
            cJSON_AddItemToObject(env, "payload", resp);
            send_json_obj(env);
            cJSON_Delete(env);
            vTaskDelay(pdMS_TO_TICKS(300));
            esp_restart();
            return;
        }
    } else {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddNumberToObject(e, "code", -32601);
        cJSON_AddStringToObject(e, "message", "Method not found");
        cJSON_AddItemToObject(resp, "error", e);
    }

    cJSON_AddItemToObject(env, "payload", resp);
    send_json_obj(env);
    cJSON_Delete(env);
}

static void handle_text_message(const char *data, size_t len)
{
    cJSON *root = cJSON_ParseWithLength(data, len);
    if (!root) {
        return;
    }
    const cJSON *type_item = cJSON_GetObjectItem(root, "type");
    const char *type = cJSON_IsString(type_item) ? type_item->valuestring : "";

    if (strcmp(type, "hello_ack") == 0 || strcmp(type, "config_sync_ack") == 0 || strcmp(type, "config_push") == 0) {
        const cJSON *sync_action = cJSON_GetObjectItem(root, "sync_action");
        if (!cJSON_IsString(sync_action) || strcmp(sync_action->valuestring, "push_to_device") == 0 || strcmp(type, "config_push") == 0) {
            apply_vps_config(cJSON_GetObjectItem(root, "config"));
        }
    } else if (strcmp(type, "mcp_request") == 0) {
        handle_device_mcp_request(cJSON_GetObjectItem(root, "payload"));
    } else if (strcmp(type, "mcp_response") == 0) {
        const cJSON *payload = cJSON_GetObjectItem(root, "payload");
        const cJSON *id_item = cJSON_GetObjectItem(payload, "id");
        if (cJSON_IsString(id_item) && strcmp(id_item->valuestring, s_ctx.pending_rpc_id) == 0) {
            if (s_ctx.pending_rpc_result && s_ctx.pending_rpc_result_len > 0) {
                char *printed = cJSON_PrintUnformatted(payload);
                if (printed) {
                    snprintf(s_ctx.pending_rpc_result, s_ctx.pending_rpc_result_len, "%s", printed);
                    cJSON_free(printed);
                }
            }
            xSemaphoreGive(s_ctx.rpc_sem);
        }
    } else if (strcmp(type, "stt_result") == 0) {
        const cJSON *text_item = cJSON_GetObjectItem(root, "text");
        if (cJSON_IsString(text_item) && s_ctx.callbacks.on_stt) {
            s_ctx.callbacks.on_stt(text_item->valuestring, s_ctx.callbacks.user_ctx);
        }
    } else if (strcmp(type, "tts_text") == 0) {
        const cJSON *text_item = cJSON_GetObjectItem(root, "text");
        if (cJSON_IsString(text_item) && s_ctx.callbacks.on_tts_text) {
            s_ctx.callbacks.on_tts_text(text_item->valuestring, s_ctx.callbacks.user_ctx);
        }
    } else if (strcmp(type, "wake_ignored") == 0) {
        if (s_ctx.callbacks.on_wake_ignored) {
            s_ctx.callbacks.on_wake_ignored(s_ctx.callbacks.user_ctx);
        }
    } else if (strcmp(type, "error") == 0) {
        const cJSON *err_msg = cJSON_GetObjectItem(root, "message");
        ESP_LOGW(TAG, "Erro da VPS: %s", cJSON_IsString(err_msg) ? err_msg->valuestring : "desconhecido");
        if (s_ctx.callbacks.on_wake_ignored) {
            s_ctx.callbacks.on_wake_ignored(s_ctx.callbacks.user_ctx);
        }
    } else if (strcmp(type, "tts_start") == 0) {
        s_ctx.tts_streaming = true;
        if (s_ctx.callbacks.on_tts_pcm) {
            s_ctx.callbacks.on_tts_pcm(NULL, 0, true, false, s_ctx.callbacks.user_ctx);
        }
    } else if (strcmp(type, "tts_end") == 0) {
        s_ctx.tts_streaming = false;
        if (s_ctx.callbacks.on_tts_pcm) {
            s_ctx.callbacks.on_tts_pcm(NULL, 0, false, true, s_ctx.callbacks.user_ctx);
        }
    }

    cJSON_Delete(root);
}

static void ws_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)handler_args;
    (void)base;
    esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;

    switch (event_id) {
    case WEBSOCKET_EVENT_CONNECTED: {
        s_ctx.connected = true;
        ESP_LOGI(TAG, "Conectado à VPS via WebSocket");
        cJSON *hello = cJSON_CreateObject();
        cJSON_AddStringToObject(hello, "type", "hello");
        cJSON_AddStringToObject(hello, "device_id", s_ctx.cfg.vps_device_id);
        cJSON_AddStringToObject(hello, "firmware_version", "esp-mosaico-claw-vps-1.0");
        cJSON_AddItemToObject(hello, "tools", build_tools_array());
        cJSON_AddItemToObject(hello, "config", build_sync_config_json(&s_ctx.cfg));
        send_json_obj(hello);
        cJSON_Delete(hello);
        if (s_ctx.callbacks.on_connection_changed) {
            s_ctx.callbacks.on_connection_changed(true, s_ctx.callbacks.user_ctx);
        }
        break;
    }
    case WEBSOCKET_EVENT_DISCONNECTED:
        s_ctx.connected = false;
        s_ctx.tts_streaming = false;
        ESP_LOGW(TAG, "Desconectado da VPS");
        if (s_ctx.callbacks.on_connection_changed) {
            s_ctx.callbacks.on_connection_changed(false, s_ctx.callbacks.user_ctx);
        }
        break;
    case WEBSOCKET_EVENT_DATA:
        if (data->op_code == 0x2) {
            if (s_ctx.tts_streaming && s_ctx.callbacks.on_tts_pcm && data->data_len > 0) {
                s_ctx.callbacks.on_tts_pcm((const uint8_t *)data->data_ptr, (size_t)data->data_len, false, false, s_ctx.callbacks.user_ctx);
            }
        } else if (data->op_code == 0x1 || data->op_code == 0x0) {
            if (data->payload_offset == 0) {
                s_ctx.rx_accum_len = 0;
            }
            size_t needed = (size_t)data->payload_offset + (size_t)data->data_len + 1U;
            if (needed > s_ctx.rx_accum_cap) {
                char *nb = heap_caps_realloc(s_ctx.rx_accum, needed, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (!nb) {
                    break;
                }
                s_ctx.rx_accum = nb;
                s_ctx.rx_accum_cap = needed;
            }
            memcpy(s_ctx.rx_accum + data->payload_offset, data->data_ptr, (size_t)data->data_len);
            s_ctx.rx_accum_len = (size_t)data->payload_offset + (size_t)data->data_len;
            s_ctx.rx_accum[s_ctx.rx_accum_len] = '\0';
            if (s_ctx.rx_accum_len >= (size_t)data->payload_len) {
                handle_text_message(s_ctx.rx_accum, s_ctx.rx_accum_len);
            }
        }
        break;
    default:
        break;
    }
}

esp_err_t vps_bridge_init(const vps_bridge_callbacks_t *callbacks)
{
    if (!s_ctx.initialized) {
        s_ctx.lock = xSemaphoreCreateMutex();
        s_ctx.rpc_sem = xSemaphoreCreateBinary();
        s_ctx.initialized = true;
    }
    if (callbacks) {
        s_ctx.callbacks = *callbacks;
    }
    return ESP_OK;
}

esp_err_t vps_bridge_start(const app_config_t *cfg)
{
    if (!cfg || !cfg->vps_ws_url[0]) {
        ESP_LOGI(TAG, "vps_ws_url não configurado; bridge VPS em espera");
        return ESP_OK;
    }
    if (!s_ctx.initialized) {
        vps_bridge_init(NULL);
    }
    vps_bridge_stop();
    s_ctx.cfg = *cfg;

    char uri[512];
    snprintf(uri, sizeof(uri), "%s?device_id=%s", cfg->vps_ws_url, cfg->vps_device_id[0] ? cfg->vps_device_id : "esp-mosaico-1");

    char auth_hdr[384] = {0};
    if (cfg->vps_auth_token[0]) {
        snprintf(auth_hdr, sizeof(auth_hdr), "Authorization: Bearer %s\r\n", cfg->vps_auth_token);
    }

    esp_websocket_client_config_t ws_cfg = {
        .uri = uri,
        .headers = auth_hdr[0] ? auth_hdr : NULL,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .reconnect_timeout_ms = 5000,
        .network_timeout_ms = 10000,
        .buffer_size = 4096,
    };
    s_ctx.client = esp_websocket_client_init(&ws_cfg);
    if (!s_ctx.client) {
        return ESP_ERR_NO_MEM;
    }
    esp_websocket_register_events(s_ctx.client, WEBSOCKET_EVENT_ANY, ws_event_handler, NULL);
    return esp_websocket_client_start(s_ctx.client);
}

void vps_bridge_stop(void)
{
    if (s_ctx.client) {
        esp_websocket_client_stop(s_ctx.client);
        esp_websocket_client_destroy(s_ctx.client);
        s_ctx.client = NULL;
    }
    s_ctx.connected = false;
}

bool vps_bridge_is_connected(void)
{
    return s_ctx.connected;
}

esp_err_t vps_bridge_sync_config(const app_config_t *cfg)
{
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    s_ctx.cfg = *cfg;
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "type", "config_sync");
    cJSON_AddItemToObject(msg, "config", build_sync_config_json(cfg));
    esp_err_t err = send_json_obj(msg);
    cJSON_Delete(msg);
    return err;
}

esp_err_t vps_bridge_send_audio_start(uint32_t sample_rate)
{
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "type", "audio_start");
    cJSON_AddNumberToObject(msg, "sample_rate", sample_rate);
    esp_err_t err = send_json_obj(msg);
    cJSON_Delete(msg);
    return err;
}

esp_err_t vps_bridge_send_audio_chunk(const uint8_t *pcm, size_t len)
{
    if (!s_ctx.client || !esp_websocket_client_is_connected(s_ctx.client)) {
        return ESP_ERR_INVALID_STATE;
    }
    int sent = esp_websocket_client_send_bin(s_ctx.client, (const char *)pcm, (int)len, pdMS_TO_TICKS(2000));
    return sent >= 0 ? ESP_OK : ESP_FAIL;
}

esp_err_t vps_bridge_send_audio_end_ex(bool wake_check)
{
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "type", "audio_end");
    if (wake_check) {
        cJSON_AddBoolToObject(msg, "wake_check", true);
    }
    esp_err_t err = send_json_obj(msg);
    cJSON_Delete(msg);
    return err;
}

esp_err_t vps_bridge_send_audio_end(void)
{
    return vps_bridge_send_audio_end_ex(false);
}

esp_err_t vps_bridge_request_tts(const char *text, const char *voice)
{
    if (!text || !text[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "type", "tts_request");
    cJSON_AddStringToObject(msg, "text", text);
    if (voice && voice[0]) {
        cJSON_AddStringToObject(msg, "voice", voice);
    }
    esp_err_t err = send_json_obj(msg);
    cJSON_Delete(msg);
    return err;
}

esp_err_t vps_bridge_call_mcp(
    const char *method,
    const char *params_json,
    char *out_buf,
    size_t out_len,
    uint32_t timeout_ms)
{
    if (!method || !s_ctx.connected) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    snprintf(s_ctx.pending_rpc_id, sizeof(s_ctx.pending_rpc_id), "esp-%lld", (long long)esp_timer_get_time());
    s_ctx.pending_rpc_result = out_buf;
    s_ctx.pending_rpc_result_len = out_len;
    xSemaphoreTake(s_ctx.rpc_sem, 0);

    cJSON *env = cJSON_CreateObject();
    cJSON_AddStringToObject(env, "type", "mcp_request");
    cJSON *payload = cJSON_CreateObject();
    cJSON_AddStringToObject(payload, "jsonrpc", "2.0");
    cJSON_AddStringToObject(payload, "id", s_ctx.pending_rpc_id);
    cJSON_AddStringToObject(payload, "method", method);
    cJSON *params = params_json ? cJSON_Parse(params_json) : cJSON_CreateObject();
    cJSON_AddItemToObject(payload, "params", params ? params : cJSON_CreateObject());
    cJSON_AddItemToObject(env, "payload", payload);

    esp_err_t err = send_json_obj(env);
    cJSON_Delete(env);
    if (err == ESP_OK) {
        if (xSemaphoreTake(s_ctx.rpc_sem, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
            err = ESP_ERR_TIMEOUT;
        }
    }
    s_ctx.pending_rpc_result = NULL;
    s_ctx.pending_rpc_result_len = 0;
    xSemaphoreGive(s_ctx.lock);
    return err;
}

typedef struct {
    vps_bridge_pair_cb_t cb;
    void *user_ctx;
} pairing_task_arg_t;

static void build_http_base_from_ws(const char *ws_url, char *out, size_t out_len)
{
    if (strncmp(ws_url, "wss://", 6) == 0) {
        snprintf(out, out_len, "https://%s", ws_url + 6);
    } else if (strncmp(ws_url, "ws://", 5) == 0) {
        snprintf(out, out_len, "http://%s", ws_url + 5);
    } else {
        snprintf(out, out_len, "%s", ws_url);
    }
    char *ws_path = strstr(out, "/ws/");
    if (ws_path) {
        *ws_path = '\0';
    }
}

static esp_err_t http_json_call(
    const char *url,
    esp_http_client_method_t method,
    const char *body,
    char *resp_buf,
    size_t resp_len)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .method = method,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 10000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        return ESP_ERR_NO_MEM;
    }
    if (body) {
        esp_http_client_set_header(client, "Content-Type", "application/json");
        esp_http_client_set_post_field(client, body, (int)strlen(body));
    }
    esp_err_t err = esp_http_client_open(client, body ? (int)strlen(body) : 0);
    if (err == ESP_OK) {
        if (body) {
            esp_http_client_write(client, body, (int)strlen(body));
        }
        (void)esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);
        int read_len = esp_http_client_read_response(client, resp_buf, (int)resp_len - 1);
        if (read_len >= 0) {
            resp_buf[read_len] = '\0';
        }
        if (status < 200 || status >= 300) {
            err = ESP_FAIL;
        }
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return err;
}

static void pairing_task(void *arg)
{
    pairing_task_arg_t *p = (pairing_task_arg_t *)arg;
    char base[320];
    build_http_base_from_ws(s_ctx.cfg.vps_ws_url, base, sizeof(base));

    char req_url[384];
    snprintf(req_url, sizeof(req_url), "%s/api/pair/request", base);
    char req_body[128];
    snprintf(req_body, sizeof(req_body), "{\"device_id\":\"%s\"}",
             s_ctx.cfg.vps_device_id[0] ? s_ctx.cfg.vps_device_id : "esp-mosaico-1");

    char resp[512] = {0};
    char code[16] = {0};
    for (int attempt = 0; attempt < 20 && code[0] == '\0'; attempt++) {
        if (http_json_call(req_url, HTTP_METHOD_POST, req_body, resp, sizeof(resp)) == ESP_OK) {
            cJSON *json = cJSON_Parse(resp);
            const cJSON *c = json ? cJSON_GetObjectItem(json, "code") : NULL;
            if (cJSON_IsString(c)) {
                snprintf(code, sizeof(code), "%s", c->valuestring);
            }
            if (json) cJSON_Delete(json);
        }
        if (code[0] == '\0') {
            vTaskDelay(pdMS_TO_TICKS(3000));
        }
    }

    if (code[0] == '\0') {
        ESP_LOGE(TAG, "Falha ao obter código de pareamento da VPS");
        free(p);
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "Código de pareamento gerado: %s", code);
    if (p->cb) {
        p->cb(code, false, p->user_ctx);
    }

    char status_url[448];
    snprintf(status_url, sizeof(status_url), "%s/api/pair/status?code=%s&device_id=%s",
             base, code, s_ctx.cfg.vps_device_id[0] ? s_ctx.cfg.vps_device_id : "esp-mosaico-1");

    for (int i = 0; i < 100; i++) {
        vTaskDelay(pdMS_TO_TICKS(3000));
        memset(resp, 0, sizeof(resp));
        if (http_json_call(status_url, HTTP_METHOD_GET, NULL, resp, sizeof(resp)) == ESP_OK) {
            cJSON *json = cJSON_Parse(resp);
            const cJSON *st = json ? cJSON_GetObjectItem(json, "status") : NULL;
            const cJSON *tk = json ? cJSON_GetObjectItem(json, "token") : NULL;
            if (cJSON_IsString(st) && strcmp(st->valuestring, "paired") == 0 && cJSON_IsString(tk)) {
                snprintf(s_ctx.cfg.vps_auth_token, sizeof(s_ctx.cfg.vps_auth_token), "%s", tk->valuestring);
                app_config_save(&s_ctx.cfg);
                ESP_LOGI(TAG, "Pareamento concluído! Token salvo em NVS.");
                if (p->cb) {
                    p->cb(code, true, p->user_ctx);
                }
                if (json) cJSON_Delete(json);
                vps_bridge_start(&s_ctx.cfg);
                free(p);
                vTaskDelete(NULL);
                return;
            }
            if (json) cJSON_Delete(json);
        }
    }

    free(p);
    vTaskDelete(NULL);
}

esp_err_t vps_bridge_start_pairing(const app_config_t *cfg, vps_bridge_pair_cb_t cb, void *user_ctx)
{
    if (!cfg || !cfg->vps_ws_url[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_ctx.initialized) {
        vps_bridge_init(NULL);
    }
    s_ctx.cfg = *cfg;
    pairing_task_arg_t *arg = calloc(1, sizeof(pairing_task_arg_t));
    if (!arg) {
        return ESP_ERR_NO_MEM;
    }
    arg->cb = cb;
    arg->user_ctx = user_ctx;
    if (xTaskCreate(pairing_task, "vps_pair", 6144, arg, 4, NULL) != pdPASS) {
        free(arg);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
