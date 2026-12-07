#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>

#define FW_VERSION "1.0.0"

// Wi-Fi TX power, dBm (0 = auto/max 19.5). Serial command "TXPWR x"
// overrides it at runtime for experiments. Lower it when the antenna is
// mistuned: a strong PA into a bad SWR deafens the receiver's own
// handshake.
#define WIFI_TX_POWER_DBM 11.0f

// ---------------- Pins ----------------
#define PIN_LED   3   // WS2812 data
#define PIN_SDA   4   // display I2C
#define PIN_SCL   5   // display I2C
#define PIN_PWR   7   // addon power enable (HIGH = on)
#define PIN_BTN   9   // button to GND (internal pullup); GPIO9 = BOOT strap: held at reset -> bootloader mode
#define PIN_IO0   0   // free pin -> addon
#define PIN_IO1   1   // free pin -> addon

// ---------------- Limits ----------------
#define MAX_PANELS  32
#define PANEL_LEDS  5
#define MAX_LEDS    (MAX_PANELS * PANEL_LEDS)
#define NUM_ANIMS   16

// A wall clock older than this (14 Nov 2023) was never synced by NTP: the
// device came up without a valid time. ONE definition for the display Clock,
// the scheduler and the history ring's timestamps (it used to be copied).
#define TIME_SYNCED_AFTER 1700000000L

enum class Scope : uint8_t { Chain = 0, Panel = 1 };
enum class DispMode : uint8_t { Info = 0, Image = 1, Off = 2, Sensors = 3, Anim = 4, Clock = 5 };
enum class AnimPreset : uint8_t { Offzone2024 = 0, Offzone2026 = 1, Addon2022 = 2 };
enum class GpioMode : uint8_t { Input = 0, PullUp = 1, Output = 2 };

// Scheduler rule (Панели → Включение по расписанию), executed by scheduler.cpp
// against the synced NTP clock. days bit mask: bit0=Mon .. bit6=Sun; 0 = no
// day selected, the rule never fires (the UI shows «Дни не выбраны»).
struct SchedRule {
  bool used = false;          // slot occupied (false = free, not sent to UI)
  // The default is OFF on purpose: a default-constructed rule must be inert.
  // The 19:00 defaults below are a starting point for NEW rules (the UI sends
  // them explicitly) — with `on = true` every free slot was a live daily
  // "19:00 turn the backlight on" rule.
  bool on = false;
  uint8_t days = 0x7F;        // every day
  uint8_t hour = 19, minute = 0;
  bool enable = true;         // action: true = turn on, false = turn off
  uint16_t durationMin = 0;   // >0: turn back off after N minutes
  uint8_t target = 0;         // 0 = LED backlight (animOn), 1 = addon power
};
#define MAX_SCHED_RULES 8

// configurable button gestures: btnAct[0]=single click, [1]=double click,
// [2]=hold 2s, [3]=hold 10s. GPIO1 = PIN_IO0, GPIO2 = PIN_IO1.
// Stored in NVS as strings, so renumbering the enum is safe.
enum BtnAction : uint8_t {
  BTN_LIGHT = 0,     // toggle backlight
  BTN_POWER = 1,     // toggle addon power
  BTN_DISPLAY0 = 2,  // cycle display mode, 0x3C
  BTN_GPIO1 = 3,     // toggle GPIO1 (PIN_IO0)
  BTN_GPIO2 = 4,     // toggle GPIO2 (PIN_IO1)
  BTN_REBOOT = 5,
  BTN_WIFI = 6,      // forget wifi + restart
  BTN_DISPLAY1 = 7,  // cycle display mode, 0x3D
  BTN_ACTIONS = 8
};
#define BTN_SLOTS 4

struct GpioCfg {
  GpioMode mode = GpioMode::Input;
  uint8_t value = 0;
};

// What a Settings::fromJson() call touched — the caller turns it into side
// effects (web.cpp: applyEffects / mqttRestart / reboot); load() ignores it.
struct SettingsImpact {
  bool hostname = false;  // hostname changed -> reboot (mDNS + DHCP name)
  bool driver = false;    // display driver changed -> displayReinit()
  bool flip = false;      // display rotation changed -> displayApplyFlip()
  bool mqtt = false;      // broker settings changed -> mqttRestart()
};

struct Settings {
  // LEDs
  uint8_t panels = 1;          // 1..MAX_PANELS
  bool reverse = false;        // reverse chain order
  uint8_t brightness = 128;    // 0..255 (default 50%)
  uint8_t speed = 60;          // 0..100
  uint8_t anim = 0;            // 0..NUM_ANIMS-1
  bool animOn = true;
  Scope scope = Scope::Panel;
  uint8_t colR = 255, colG = 128, colB = 0;
  bool colorRandom = false;    // effects pick random colors
  String order = "GRB";        // wire color order
  uint16_t powerMa = 500;     // power limit, 0 = unlimited

  // GPIO / addon
  bool addonPower = true;
  GpioCfg gpio0;
  GpioCfg gpio1;

  // Display (per address: [0]=0x3C, [1]=0x3D)
  DispMode displayMode[2] = {DispMode::Info, DispMode::Info};
  String driver[2] = {"ssd1306", "ssd1306"};  // ssd1306 | sh1106
  // ANIM presets per display (index 0 = 0x3C, 1 = 0x3D)
  AnimPreset animPreset[2] = {AnimPreset::Offzone2024, AnimPreset::Offzone2024};
  bool flip[2] = {true, false};  // rotate 180: [0]=0x3C, [1]=0x3D (0x3C is mounted upside down by default)

  // Button gestures: single / double / hold 2s / hold 10s
  uint8_t btnAct[BTN_SLOTS] = {BTN_POWER, BTN_LIGHT, BTN_REBOOT, BTN_WIFI};

  // Sensor temperature correction, °C (-15..15, step 0.5)
  float tempOffset = 0.0f;

  // Sensor history sample period, minutes (1/2/5/10/15/30). The ring keeps
  // the last HIST_N samples, so this also sets the chart window; a change
  // resets the ring (mixed spacing would lie on the time axis).
  uint8_t histStepMin = 5;

  // Scheduler (see SchedRule above)
  SchedRule sched[MAX_SCHED_RULES];

  // Timezone: POSIX TZ string (e.g. "UTC-3" = UTC+3, the sign is inverted
  // by the POSIX standard), validated against TZ_LIST and pushed into libc
  // via setenv("TZ")/tzset() in sanitize()
  String tz = "UTC-3";

  // Web UI theme: "dark" (default) | "light" — stored for the page only
  String theme = "dark";

  // Network
  String hostname = "hexaddon";
  String wifiSsid;
  String wifiPass;
  bool wifiConfigured = false;

  // MQTT (Home Assistant / Alice). Host is a LAN address; TLS is not used —
  // the broker lives at home. Topic base = hostname (see mqtt.cpp).
  bool mqttEnable = false;
  String mqttHost;
  uint16_t mqttPort = 1883;
  String mqttUser = "hexaddon";
  String mqttPass;
  // forward the BME280/BMP280 readings as HA sensor entities. Off = the
  // entities are removed from HA (and never announced), on = they follow
  // the sensor. The default is on; a config saved before this key keeps it.
  bool mqttSensor = true;

  int ledCount() const { return panels * PANEL_LEDS; }

  // ---- the settings JSON, defined ONCE ------------------------------------
  // The NVS blob and /api/config carry the same JSON, so toJson()/fromJson()
  // are the only two doors to it (schema in settings.cpp: scalarFields() for
  // the scalar members, the compound ones right below it). Adding a setting
  // = a member here + one line there (+ the UI).
  //
  // toJson(forApi): the API copy leaves mqttPass out — it is revealed only by
  // POST /api/mqtt-pass (see web.cpp).
  void toJson(JsonObject d, bool forApi) const;
  // Partial update from a JSON object; missing or mistyped keys keep their
  // value. fromApi: clamp the numbers and treat an EMPTY mqttPass as "keep the
  // stored one" (the UI never receives it, so an untouched field must not
  // wipe it); a config blob from NVS is trusted as-is until sanitize().
  // `imp` tells the caller which side effects the new values call for.
  void fromJson(JsonVariantConst d, bool fromApi, SettingsImpact &imp);

  void load();
  void save();
  void setWifi(const String &ssid, const String &pass);
  void clearWifi(const char *src = "unknown");  // src: audit tag ("btn"/"web")
  void factoryReset();
  void applyPins();
  void sanitize();

  String colorHex() const;
  void setColorHex(const String &hex);
};

extern Settings settings;

// compile date/time as a readable one-liner: "27 Oct 2026 18:32"
String buildStamp();

const char *gpioModeStr(GpioMode m);
GpioMode gpioModeFromStr(const String &s);
String sanitizeHostname(const String &in);  // used by web.cpp (reboot check)
const char *dispModeStr(DispMode m);
DispMode dispModeFromStr(const String &s);
const char *btnActionStr(uint8_t a);
uint8_t btnActionFromStr(const String &s, uint8_t def);
const char *animPresetStr(AnimPreset p);
AnimPreset animPresetFromStr(const String &s);