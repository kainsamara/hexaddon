#pragma once

#include <Arduino.h>

// Home Assistant / Alice integration. Pure MQTT with HA auto-discovery:
// the broker settings live in Settings (mqttEnable/Host/Port/User/Pass),
// the topic base is settings.hostname. Everything runs from mqttLoop() in
// the main Arduino loop — no cross-task races by construction.
void mqttBegin();
void mqttLoop();

// Settings changed over HTTP: drop the current session and reconnect with
// the new broker config on the next loop pass (no reboot).
void mqttRestart();

// "online" | "offline" | "off" (disabled) — for /api/status and the UI card
const char *mqttStateStr();

// Commands that move a CONTINUOUS value (the speed number, the light's
// brightness and color) only schedule an NVS write: it lands SAVE_QUIET_MS
// after the last step. The other side of that contract:
//   mqttFlushSave()  - write it now; every graceful restart path calls it,
//                      or a reboot inside the quiet window loses the change
//   mqttCancelSave() - forget it; a factory reset calls it BEFORE wiping
//                      NVS, or the pending write brings the old settings back
void mqttFlushSave();
void mqttCancelSave();
