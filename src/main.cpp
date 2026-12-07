#include <Arduino.h>
#include <LittleFS.h>
#include <WiFi.h>
#include <esp_log.h>
#include <nvs_flash.h>

#include "leds.h"
#include "anim.h"
#include "button.h"
#include "display.h"
#include "net.h"
#include "mqtt.h"
#include "ota.h"
#include "scheduler.h"
#include "sensor.h"
#include "settings.h"
#include "web.h"

// Serial service commands (type in the monitor + Enter):
//   RESET  - wipe the whole NVS partition (settings, Wi-Fi, images, records)
//            and reboot into a factory-fresh portal
//   REBOOT - just restart
static const char *resetReasonName(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:   return "POWERON";   // cable plugged in
    case ESP_RST_SW:        return "SW";        // ESP.restart() (ours)
    case ESP_RST_PANIC:     return "PANIC";     // crash — need the backtrace!
    case ESP_RST_INT_WDT:   return "INT_WDT";
    case ESP_RST_TASK_WDT:  return "TASK_WDT";
    case ESP_RST_WDT:       return "RTC_WDT";
    case ESP_RST_BROWNOUT:  return "BROWNOUT";  // PSU sag — check the 5V rail
    case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
    default:                return "?";
  }
}
static void serialCmd() {
  static String buf;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c != '\n' && c != '\r') {
      if (buf.length() < 12) buf += c;
      continue;
    }
    if (!buf.length()) continue;
    buf.trim();
    buf.toUpperCase();
    if (buf == "RESET") {
      Serial.println(F("[cmd] erasing NVS..."));
      // a deferred MQTT save (a slider moved < 2 s ago) must not land after
      // the wipe and write the old settings into the fresh NVS
      mqttCancelSave();
      nvs_flash_erase();  // every namespace: hexaddon, phy calibration, etc
      nvs_flash_init();
      Serial.println(F("[cmd] NVS erased, rebooting"));
      otaRollbackConfirm();  // an operator asked for this restart: not a crash
      delay(300);
      ESP.restart();
    } else if (buf.startsWith("TXPWR")) {
      // usage: TXPWR 8.5   (valid: 19.5 19 18.5 17 15 13 11 8.5 7 5 2 -1)
      // antenna/SWR diagnostics: if the wifi connects at a LOWER power but
      // dies at 19.5 dBm, the PA is fine and the antenna is mistuned
      float p = buf.substring(6).toFloat();
      if (p > 0 || buf.substring(6) == "-1") {
        // manual=true: SWR diagnostics must sweep the full power range,
        // INCLUDING above the board ceiling — the override is loud in the
        // log and lives until reboot (see the TX ceiling block in net.cpp)
        netSetTxPower(p, true);
        Serial.printf("[cmd] tx power set\n");
        if (netIsPortal()) {
          // no STA to reconnect: in AP mode the power applies to the
          // beacon/data of the portal itself. A reconnect() here would
          // pointlessly bounce the AP interface.
          Serial.println(F("[cmd] portal active: power applied, STA reconnect skipped"));
        } else {
          Serial.println(F("[cmd] reconnecting to apply"));
          WiFi.disconnect();
          WiFi.reconnect();
        }
      } else {
        Serial.println(F("[cmd] usage: TXPWR 19.5|19|18.5|17|15|13|11|8.5|7|5|2|-1"));
      }
    } else if (buf == "REBOOT") {
      Serial.println(F("[cmd] rebooting"));
      otaRollbackConfirm();  // asked for, not crashed: keep a fresh image
      sensorHistFlush();     // keep the chart across this reboot
      mqttFlushSave();       // and what a slider set in the last seconds
      delay(300);
      ESP.restart();
    } else {
      Serial.printf("[cmd] unknown: %s (RESET | REBOOT)\n", buf.c_str());
    }
    buf = "";
  }
}

void setup() {
  Serial.begin(115200);
  delay(200);
  // core libraries spam harmless-but-scary ERROR lines (WebServer
  // "handler not found" for LAN scanners, Wire/NVS probing noise).
  // Our own [boot]/[net]/[disp] logs use Serial.printf and stay.
  esp_log_level_set("*", ESP_LOG_NONE);
  Serial.printf("\n=== HEXADDON v%s ===\n", FW_VERSION);
  Serial.printf("[boot] build: %s\n", buildStamp().c_str());
  Serial.printf("[boot] reset_reason=%d (%s)\n", (int)esp_reset_reason(),
                resetReasonName(esp_reset_reason()));

  settings.load();
  settings.applyPins();
  Serial.println("[boot] settings ok");

  if (!LittleFS.begin(true)) {
    Serial.println("[fs] LittleFS mount failed");
  } else {
    Serial.println("[boot] fs ok");
  }

  ledsInit();
  Serial.println("[boot] leds ok");
  displayBegin();
  Serial.println("[boot] display ok");
  animBegin();
  Serial.println("[boot] anim ok");
  sensorInit();
  netBegin();
  mqttBegin();
  webBegin();
  buttonBegin();
  Serial.println("[boot] ready");

  Serial.printf("[boot] panels=%d leds=%d anim=%d wifi=%s\n", settings.panels,
                settings.ledCount(), settings.anim,
                settings.wifiConfigured ? settings.wifiSsid.c_str() : "(portal)");

  // A hung loop must not be a brick. The task watchdog of this core (5 s,
  // panic -> reset) now watches the loop task: every loop() iteration has
  // to return, so a driver stuck in a loop or a deadlock becomes a reboot —
  // and, right after an OTA, a rollback (ota.cpp) — instead of a device that
  // answers pings and nothing else. Enabled LAST in setup(): the boot
  // sequence has its own legitimate delays. The one blocking writer that can
  // outlive 5 s (web.cpp writeAll) feeds the watchdog itself.
  enableLoopWDT();
}

void loop() {
  serialCmd();
  otaRollbackTick();  // a freshly flashed image is trusted once it lived a minute
  netLoop();
  mqttLoop();
  webLoop();
  buttonLoop();
  ledsLoop();
  sensorLoop();
  schedulerLoop();
  animLoop();
  displayLoop();
  // give idle/WiFi a slice even if something above ran long
  delay(0);
}
