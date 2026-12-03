/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "http_server_priv.h"

extern const uint8_t index_html_gz_start[] asm("_binary_index_html_gz_start");
extern const uint8_t index_html_gz_end[]   asm("_binary_index_html_gz_end");

extern const uint8_t favicon_ico_start[] asm("_binary_favicon_ico_start");
extern const uint8_t favicon_ico_end[]   asm("_binary_favicon_ico_end");

static esp_err_t favicon_handler(httpd_req_t *req)
{
    return http_server_send_embedded_file(req,
                                          favicon_ico_start,
                                          favicon_ico_end,
                                          "image/x-icon");
}

static esp_err_t index_handler(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Vary", "Accept-Encoding");
    return http_server_send_embedded_file(req,
                                          index_html_gz_start,
                                          index_html_gz_end,
                                          "text/html; charset=utf-8");
}

static const char VPS_SETUP_HTML[] =
    "<!DOCTYPE html><html lang='pt-BR'><head><meta charset='UTF-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Ze_buddy_AI Setup</title>"
    "<style>body{font-family:system-ui;background:#0b0f17;color:#e2e8f0;margin:0;padding:24px}"
    ".c{max-width:440px;margin:auto;background:#141b2a;padding:22px;border-radius:14px;border:1px solid #263147}"
    "label{display:block;margin-top:12px;font-size:14px}input{width:100%;box-sizing:border-box;padding:10px;margin-top:4px;border-radius:8px;border:1px solid #334155;background:#0f172a;color:#fff}"
    "button{width:100%;margin-top:18px;padding:12px;border:0;border-radius:8px;background:#38bdf8;color:#06121e;font-weight:700;cursor:pointer}"
    "#st{margin-top:12px;font-size:13px;color:#94a3b8}</style></head><body>"
    "<div class='c'><h2>Ze_buddy_AI · Wi-Fi &amp; VPS</h2>"
    "<label>Wi-Fi SSID<input id='ws'></label>"
    "<label>Wi-Fi Senha<input id='wp' type='password'></label>"
    "<label>VPS WebSocket URL<input id='vu' placeholder='wss://ze.kaitek.com.br/ws/device'></label>"
    "<label>VPS Token (256-bit)<input id='vt' type='password'></label>"
    "<label>Device ID<input id='vd' value='esp-mosaico-1'></label>"
    "<button onclick='sv()'>Salvar e Reiniciar</button><div id='st'></div></div>"
    "<script>fetch('/api/config').then(r=>r.json()).then(d=>{"
    "ws.value=d.wifi?.wifi_ssid||'';vu.value=d.vps?.vps_ws_url||'';vd.value=d.vps?.vps_device_id||'esp-mosaico-1';});"
    "async function sv(){st.textContent='Salvando...';"
    "await fetch('/api/config',{method:'POST',headers:{'Content-Type':'application/json'},"
    "body:JSON.stringify({wifi:{wifi_ssid:ws.value,wifi_password:wp.value},"
    "vps:{vps_ws_url:vu.value,vps_auth_token:vt.value,vps_device_id:vd.value,ui_mode:'xiaozhi'}})});"
    "st.textContent='Salvo! Reiniciando placa...';await fetch('/api/restart',{method:'POST'});}</script></body></html>";

static esp_err_t vps_setup_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, VPS_SETUP_HTML, HTTPD_RESP_USE_STRLEN);
}

esp_err_t http_server_register_assets_routes(httpd_handle_t server)
{
    const httpd_uri_t handlers[] = {
        { .uri = "/",           .method = HTTP_GET, .handler = index_handler },
        { .uri = "/index.html", .method = HTTP_GET, .handler = index_handler },
        { .uri = "/vps",        .method = HTTP_GET, .handler = vps_setup_handler },
        { .uri = "/favicon.ico", .method = HTTP_GET, .handler = favicon_handler },
    };

    for (size_t i = 0; i < sizeof(handlers) / sizeof(handlers[0]); ++i) {
        esp_err_t err = httpd_register_uri_handler(server, &handlers[i]);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}
