# Ze_buddy_AI (ESP-Mosaico + VPS MCP)

Assistente de voz e agente autônomo rodando na placa **ESP-Mosaico (ESP32-S31NRV32)** conectado via **WebSocket + MCP bidirecional** a uma VPS própria.

## Estrutura
- `esp-mosaico-claw/` — Firmware ESP-IDF `release/v6.2` com `vps_bridge`, sincronização de configurações em NVS, UI focada em voz (estilo Xiaozhi) e gesto de **>10s na tela** para abrir Ajustes locais.
- `vps-server/` — Serviço Python/FastAPI + Docker com WebSocket `/ws/device`, endpoint MCP `POST /mcp`, pipeline STT/TTS (Whisper/OpenAI-compatible) e API `/api/config`.
