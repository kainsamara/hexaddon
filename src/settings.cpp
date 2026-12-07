#include "settings.h"

#include <Preferences.h>
#include <time.h>

Settings settings;

static const char *ORDER_LIST[] = {"GRB", "RGB", "BRG", "BGR", "RBG", "GBR"};

// valid values for settings.tz (POSIX TZ strings; the sign is inverted by
// the standard: "UTC-3" means UTC+3). Must stay in sync with TZ_LIST in
// data/index.html: sanitize() resets anything else to UTC-3 (= Moscow).
static const char *TZ_LIST[] = {
    "UTC0",
    "UTC-1", "UTC-2", "UTC-3", "UTC-4", "UTC-5", "UTC-6",
    "UTC-7", "UTC-8", "UTC-9", "UTC-10", "UTC-11", "UTC-12",
};

const char *gpioModeStr(GpioMode m) {
  switch (m) {
    case GpioMode::PullUp: return "pullup";
    case GpioMode::Output: return "output";
    default: return "input";
  }
}

GpioMode gpioModeFromStr(const String &s) {
  if (s == "pullup") return GpioMode::PullUp;
  if (s == "output") return GpioMode::Output;
  return GpioMode::Input;
}

const char *dispModeStr(DispMode m) {
  switch (m) {
    case DispMode::Image: return "image";
    case DispMode::Anim: return "anim";
    case DispMode::Off: return "off";
    case DispMode::Sensors: return "sensors";
    case DispMode::Clock: return "clock";
    default: return "info";
  }
}

DispMode dispModeFromStr(const String &s) {
  if (s == "image") return DispMode::Image;
  if (s == "anim") return DispMode::Anim;
  if (s == "off") return DispMode::Off;
  if (s == "sensors") return DispMode::Sensors;
  if (s == "clock") return DispMode::Clock;
  return DispMode::Info;
}

const char *btnActionStr(uint8_t a) {
  switch (a) {
    case BTN_POWER: return "power";
    case BTN_DISPLAY0: return "display0";
    case BTN_DISPLAY1: return "display1";
    case BTN_GPIO1: return "gpio1";
    case BTN_GPIO2: return "gpio2";
    case BTN_REBOOT: return "reboot";
    case BTN_WIFI: return "wifireset";
    default: return "light";
  }
}

uint8_t btnActionFromStr(const String &s, uint8_t def) {
  if (s == "light") return BTN_LIGHT;
  if (s == "power") return BTN_POWER;
  // legacy "display" cycled both displays; map it to the 0x3C action
  if (s == "display" || s == "display0") return BTN_DISPLAY0;
  if (s == "display1") return BTN_DISPLAY1;
  if (s == "gpio1") return BTN_GPIO1;
  if (s == "gpio2") return BTN_GPIO2;
  if (s == "reboot") return BTN_REBOOT;
  if (s == "wifireset") return BTN_WIFI;
  return def;
}

String Settings::colorHex() const {
  char buf[8];
  snprintf(buf, sizeof(buf), "#%02X%02X%02X", colR, colG, colB);
  return String(buf);
}

// Shared with web.cpp: the "did the hostname change -> reboot" decision is
// computed by Settings::fromJson() (which runs in the loop context) and must
// match sanitize() exactly
String sanitizeHostname(const String &in) {
  String s = in;
  s.trim();
  s.toLowerCase();
  String clean;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (isalnum((unsigned char)c) || c == '-') clean += c;
  }
  if (clean.length() > 32) clean = clean.substring(0, 32);
  if (clean.length() == 0) clean = "hexaddon";
  return clean;
}

// __DATE__ is "Mmm dd yyyy" (the day is space-padded), __TIME__ "hh:mm:ss" -
// rearranged into "27 Oct 2026 18:32". A compile-time constant: built once
// (it used to be pieced together from a dozen Strings on every status poll).
String buildStamp() {
  static const String stamp = [] {
    String d = __DATE__, t = __TIME__;
    String day = d.substring(4, 6);
    day.trim();
    return day + ' ' + d.substring(0, 3) + ' ' + d.substring(7, 11) + ' ' +
           t.substring(0, 5);
  }();
  return stamp;
}

void Settings::setColorHex(const String &hex) {
  String s = hex;
  s.trim();
  if (s.startsWith("#")) s = s.substring(1);
  if (s.length() != 6) return;
  colR = strtoul(s.substring(0, 2).c_str(), nullptr, 16);
  colG = strtoul(s.substring(2, 4).c_str(), nullptr, 16);
  colB = strtoul(s.substring(4, 6).c_str(), nullptr, 16);
}

// ===========================================================================
// Schema: the ONE definition of the settings JSON
//
// The NVS blob and /api/config carry the same JSON. It used to be spelled
// out four times (save, load, GET, POST) - four places to forget a field.
// Now scalarFields() lists the scalar members with their legal range, the
// compound members are written and read once each, and three visitors walk
// the list: serialize, parse, clamp. Key order is irrelevant to every
// consumer (the page reads by key, NVS is opaque).
// ===========================================================================

template <typename S, typename V>
static void scalarFields(S &s, V &v) {
  //                 member        legal range
  v.num("panels",      s.panels,      1, MAX_PANELS);
  v.flag("reverse",    s.reverse);
  v.num("brightness",  s.brightness,  0, 255);
  v.num("speed",       s.speed,       0, 100);
  v.num("anim",        s.anim,        0, NUM_ANIMS - 1);
  v.flag("animOn",     s.animOn);
  v.flag("colorRandom", s.colorRandom);
  v.num("powerMa",     s.powerMa,     0, 20000);
  v.flag("addonPower", s.addonPower);
  v.num("tempOffset",  s.tempOffset,  -15, 15);
  v.num("histStepMin", s.histStepMin, 1, 30);  // sanitize() snaps to the fixed set
  v.str("hostname",    s.hostname);
  v.str("tz",          s.tz);
  v.str("theme",       s.theme);
  v.flag("mqttEnable", s.mqttEnable);
  v.flag("mqttSensor",  s.mqttSensor);
  v.str("mqttHost",    s.mqttHost);
  v.num("mqttPort",    s.mqttPort,    1, 65535);
  v.str("mqttUser",    s.mqttUser);
}

struct ScalarWriter {
  JsonObject d;
  // the range is part of the list entry, the writer simply has no use for it
  template <typename T> void num(const char *k, const T &v, int, int) const { d[k] = v; }
  void flag(const char *k, bool v) const { d[k] = v; }
  void str(const char *k, const String &v) const { d[k] = v; }
};

// range fix-up; the integer path compares as int (an unsigned `v < 0` is a
// tautology the compiler likes to warn about)
static void clampRange(float &v, int lo, int hi) {
  if (v < (float)lo) v = (float)lo;
  else if (v > (float)hi) v = (float)hi;
}
template <typename T>
static void clampRange(T &v, int lo, int hi) {
  int x = (int)v;
  if (x < lo) v = (T)lo;
  else if (x > hi) v = (T)hi;
}

struct ScalarSanitizer {
  template <typename T> void num(const char *, T &v, int lo, int hi) const {
    clampRange(v, lo, hi);
  }
  void flag(const char *, bool &) const {}
  void str(const char *, String &) const {}
};

// integers: only a JSON integer is accepted - never a float, never a string
template <typename T>
static bool readNum(JsonVariantConst r, bool clamp, int lo, int hi, T &v) {
  if (!r.is<int>()) return false;
  int x = r.as<int>();
  if (clamp) x = constrain(x, lo, hi);
  v = (T)x;
  return true;
}
// the float member also takes a JSON integer ("tempOffset": 5)
static bool readNum(JsonVariantConst r, bool clamp, int lo, int hi, float &v) {
  if (!r.is<float>() && !r.is<int>()) return false;
  float f = r.as<float>();
  if (clamp) f = constrain(f, (float)lo, (float)hi);
  v = f;
  return true;
}

struct ScalarReader {
  JsonVariantConst d;
  bool clamp;  // API input is clamped here; the NVS blob is trusted until sanitize()
  template <typename T> void num(const char *k, T &v, int lo, int hi) const {
    readNum(d[k], clamp, lo, hi, v);
  }
  void flag(const char *k, bool &v) const {
    if (d[k].is<bool>()) v = d[k].as<bool>();
  }
  void str(const char *k, String &v) const {
    if (d[k].is<const char *>()) v = d[k].as<String>();
  }
};

// ---- compound members: one writer and one reader each ----

static void writeGpio(JsonObject d, const GpioCfg &g) {
  d["mode"] = gpioModeStr(g.mode);
  d["value"] = g.value;
}

static void readGpio(JsonVariantConst g, GpioCfg &v) {
  if (g["mode"].is<const char *>()) v.mode = gpioModeFromStr(g["mode"].as<String>());
  if (g["value"].is<int>()) v.value = g["value"].as<int>() ? 1 : 0;
}

// element i of an array as a String; `def` when the element is missing or
// not a string
static String arrStr(JsonArrayConst a, size_t i, const char *def) {
  return i < a.size() ? String(a[i] | def) : String(def);
}

static void writeSched(JsonObject d, const SchedRule *sched) {
  JsonArray sa = d["sched"].to<JsonArray>();
  for (int i = 0; i < MAX_SCHED_RULES; i++) {
    const SchedRule &r = sched[i];
    if (!r.used) continue;
    JsonObject o = sa.add<JsonObject>();
    o["on"] = r.on;
    o["days"] = r.days;
    o["h"] = r.hour;
    o["m"] = r.minute;
    o["act"] = r.enable;
    o["dur"] = r.durationMin;
    o["tgt"] = r.target ? "power" : "light";
  }
}

// The UI sends the full live list: free slots first, then fill in order
// (fromApi clamps, a stored blob is sanitized afterwards)
static void readSched(JsonArrayConst sa, bool fromApi, SchedRule *sched) {
  for (int i = 0; i < MAX_SCHED_RULES; i++) sched[i] = SchedRule();
  int k = 0;
  for (JsonVariantConst e : sa) {
    if (!e.is<JsonObjectConst>() || k >= MAX_SCHED_RULES) continue;
    JsonObjectConst o = e;
    SchedRule &r = sched[k++];
    auto num = [&](const char *key, int def, int lo, int hi) {
      int x = o[key] | def;
      return fromApi ? constrain(x, lo, hi) : x;
    };
    r.used = true;
    r.on = o["on"] | true;  // a rule without "on" is meant to be active (older configs)
    r.days = (uint8_t)num("days", 0x7F, 0, 127);
    r.hour = (uint8_t)num("h", 19, 0, 23);
    r.minute = (uint8_t)num("m", 0, 0, 59);
    r.enable = o["act"] | true;
    r.durationMin = (uint16_t)num("dur", 0, 0, 1440);
    r.target = String(o["tgt"] | "light") == "power" ? 1 : 0;
  }
}

void Settings::toJson(JsonObject d, bool forApi) const {
  ScalarWriter w{d};
  scalarFields(*this, w);

  writeGpio(d["gpio0"].to<JsonObject>(), gpio0);
  writeGpio(d["gpio1"].to<JsonObject>(), gpio1);

  JsonArray ma = d["displayModes"].to<JsonArray>();
  ma.add(dispModeStr(displayMode[0]));
  ma.add(dispModeStr(displayMode[1]));
  JsonArray dr = d["drivers"].to<JsonArray>();
  dr.add(driver[0]);
  dr.add(driver[1]);
  JsonArray fa = d["flips"].to<JsonArray>();
  fa.add(flip[0]);
  fa.add(flip[1]);
  JsonArray ap = d["animPresets"].to<JsonArray>();
  ap.add(animPresetStr(animPreset[0]));
  ap.add(animPresetStr(animPreset[1]));
  JsonArray ba = d["btns"].to<JsonArray>();
  for (int i = 0; i < BTN_SLOTS; i++) ba.add(btnActionStr(btnAct[i]));

  d["scope"] = (scope == Scope::Panel) ? "panel" : "chain";
  d["color"] = colorHex();
  d["order"] = order;
  writeSched(d, sched);

  // mqttPass is DELIBERATELY not in the API copy: the GET goes to anyone on
  // the LAN unauthenticated. applyConfig treats an empty/absent password as
  // "keep the stored one" (see fromJson), so the UI never needs it back.
  if (!forApi) d["mqttPass"] = mqttPass;
}

// d is a CONST variant: ArduinoJson 7 only ever answers is<JsonObject>()
// / is<JsonArray>() with false on those - the Const flavours are the test
void Settings::fromJson(JsonVariantConst d, bool fromApi, SettingsImpact &imp) {
  if (!d.is<JsonObjectConst>()) return;

  // what the side effects are decided on - captured BEFORE anything changes
  const String host0 = hostname, drv0 = driver[0], drv1 = driver[1];
  const bool flip0 = flip[0], flip1 = flip[1], mqEnable = mqttEnable;
  const String mqHost = mqttHost, mqUser = mqttUser, mqPass = mqttPass;
  const uint16_t mqPort = mqttPort;

  ScalarReader r{d, fromApi};
  scalarFields(*this, r);

  if (d["scope"].is<const char *>())
    scope = (String(d["scope"].as<const char *>()) == "chain") ? Scope::Chain
                                                                : Scope::Panel;
  if (d["color"].is<const char *>()) setColorHex(d["color"].as<String>());

  if (d["gpio0"].is<JsonObjectConst>()) readGpio(d["gpio0"], gpio0);
  if (d["gpio1"].is<JsonObjectConst>()) readGpio(d["gpio1"], gpio1);

  // legacy scalar keys (applied to both displays), then the per-display arrays
  if (d["displayModes"].is<JsonArrayConst>()) {
    JsonArrayConst ma = d["displayModes"].as<JsonArrayConst>();
    if (ma.size() > 0) displayMode[0] = dispModeFromStr(arrStr(ma, 0, "info"));
    if (ma.size() > 1) displayMode[1] = dispModeFromStr(arrStr(ma, 1, "info"));
  } else if (d["displayMode"].is<const char *>()) {
    DispMode m = dispModeFromStr(d["displayMode"].as<String>());
    displayMode[0] = displayMode[1] = m;
  }

  if (d["drivers"].is<JsonArrayConst>()) {
    JsonArrayConst da = d["drivers"].as<JsonArrayConst>();
    for (int i = 0; i < 2 && i < (int)da.size(); i++) {
      String drv = arrStr(da, i, "ssd1306");
      if (drv == "ssd1306" || drv == "sh1106") driver[i] = drv;
    }
  } else if (d["driver"].is<const char *>()) {
    String drv = d["driver"].as<String>();
    if (drv == "ssd1306" || drv == "sh1106") driver[0] = driver[1] = drv;
  }

  if (d["flips"].is<JsonArrayConst>()) {
    JsonArrayConst fa = d["flips"].as<JsonArrayConst>();
    // a non-bool element must leave the stored value alone: the old
    // `fa[i] | false` default silently ZEROED it (the "wrong type never
    // zeroes" contract)
    if (fa.size() > 0 && fa[0].is<bool>()) flip[0] = fa[0].as<bool>();
    if (fa.size() > 1 && fa[1].is<bool>()) flip[1] = fa[1].as<bool>();
  }

  if (d["animPresets"].is<JsonArrayConst>()) {
    JsonArrayConst apa = d["animPresets"].as<JsonArrayConst>();
    if (apa.size() > 0) animPreset[0] = animPresetFromStr(arrStr(apa, 0, "offzone2024"));
    if (apa.size() > 1) animPreset[1] = animPresetFromStr(arrStr(apa, 1, "offzone2024"));
  }

  if (d["btns"].is<JsonArrayConst>()) {
    JsonArrayConst ba = d["btns"].as<JsonArrayConst>();
    for (int i = 0; i < BTN_SLOTS && i < (int)ba.size(); i++)
      btnAct[i] = btnActionFromStr(arrStr(ba, i, ""), btnAct[i]);
  }

  if (d["sched"].is<JsonArrayConst>()) readSched(d["sched"].as<JsonArrayConst>(), fromApi, sched);

  if (d["order"].is<const char *>()) order = d["order"].as<String>();

  if (d["mqttPass"].is<const char *>()) {
    // "empty = keep the stored one" contract: GET /api/config does not
    // return the password, so an untouched (blank) UI field must not wipe
    // it. To drop the password, disable MQTT or factory-reset.
    String mp = d["mqttPass"].as<String>();
    if (!fromApi || mp.length()) mqttPass = mp;
  }

  // sanitized against the sanitized: a cosmetic edit (case, bad chars) must not reboot
  imp.hostname = sanitizeHostname(hostname) != host0;
  imp.driver = driver[0] != drv0 || driver[1] != drv1;
  imp.flip = flip[0] != flip0 || flip[1] != flip1;
  // mqttSensor is deliberately NOT here: it is no reason to tear the session
  // down - mqttLoop() sees the new value on its next pass and re-syncs the
  // sensor entities in place
  imp.mqtt = mqttEnable != mqEnable || mqttHost != mqHost || mqttPort != mqPort ||
             mqttUser != mqUser || mqttPass != mqPass;
}

void Settings::sanitize() {
  // "unset" sentinels first: the generic range pass below must not see them
  if (mqttPort == 0) mqttPort = 1883;
  if (tempOffset != tempOffset) tempOffset = 0.0f;  // NaN from a damaged blob
  switch (histStepMin) {
    case 1: case 2: case 5: case 10: case 15: case 30: break;
    default: histStepMin = 5;  // fixed set (the UI select mirrors it exactly)
  }
  ScalarSanitizer fix;
  scalarFields(*this, fix);
  tempOffset = roundf(tempOffset * 2.0f) / 2.0f;

  for (int i = 0; i < MAX_SCHED_RULES; i++) {
    SchedRule &r = sched[i];
    r.days &= 0x7F;  // 0 stays 0: no day selected = never fires, as the UI says
    if (r.hour > 23) r.hour = 23;
    if (r.minute > 59) r.minute = 59;
    if (r.durationMin > 1440) r.durationMin = 1440;
    if (r.target > 1) r.target = 0;
  }

  bool knownOrder = false;
  for (const char *o : ORDER_LIST) {
    if (order == o) { knownOrder = true; break; }
  }
  if (!knownOrder) order = "GRB";

  if (driver[0] != "sh1106") driver[0] = "ssd1306";
  if (driver[1] != "sh1106") driver[1] = "ssd1306";

  static const uint8_t BTN_DEF[BTN_SLOTS] = {BTN_POWER, BTN_LIGHT, BTN_REBOOT,
                                              BTN_WIFI};
  for (int i = 0; i < BTN_SLOTS; i++)
    if (btnAct[i] >= BTN_ACTIONS) btnAct[i] = BTN_DEF[i];

  hostname = sanitizeHostname(hostname);

  // MQTT: no host + enabled would just burn reconnect attempts into the void
  mqttHost.trim();
  if (mqttHost.length() > 63) mqttHost = mqttHost.substring(0, 63);
  mqttUser.trim();
  if (mqttUser.length() > 32) mqttUser = mqttUser.substring(0, 32);
  if (mqttPass.length() > 64) mqttPass = mqttPass.substring(0, 64);
  if (mqttEnable && mqttHost.length() == 0) mqttEnable = false;

  bool tzOk = false;
  for (const char *z : TZ_LIST) {
    if (tz == z) { tzOk = true; break; }
  }
  // legacy saved values used the "MSK-x" spelling — remap, don't reset
  if (!tzOk && tz.startsWith("MSK-")) {
    String remap = "UTC-" + tz.substring(4);
    for (const char *z : TZ_LIST) {
      if (remap == z) { tz = remap; tzOk = true; break; }
    }
  }
  if (!tzOk) tz = "UTC-3";
  // apply right away: load() and applyConfig() both run sanitize()
  setenv("TZ", tz.c_str(), 1);
  tzset();

  if (theme != "light") theme = "dark";
}

static String lastCfgJson;  // avoid rewriting NVS when nothing changed

static void seedLastCfgJson() {
  JsonDocument d;
  settings.toJson(d.to<JsonObject>(), false);
  serializeJson(d, lastCfgJson);
}

void Settings::save() {
  JsonDocument d;
  toJson(d.to<JsonObject>(), false);
  String out;
  serializeJson(d, out);
  if (out == lastCfgJson) return;  // identical config: spare NVS wear
  Preferences p;
  p.begin("hexaddon", false);
  p.putString("cfg", out);
  p.end();
  lastCfgJson = out;
}

void Settings::load() {
  Preferences p;
  p.begin("hexaddon", true);
  String cfg = p.getString("cfg", "");
  wifiSsid = p.getString("ssid", "");
  wifiPass = p.getString("pass", "");
  // the wipe audit record - read while the handle is still OPEN: after end()
  // Preferences answers every getter with the default
  String wipe = wifiSsid.length() ? "" : p.getString("wwipe", "");
  p.end();
  wifiConfigured = wifiSsid.length() > 0;
  // creds absent + a wipe record = somebody/something cleared them (see
  // clearWifi); absent record = factory reset or fresh NVS - no false alarm
  if (!wifiConfigured && wipe.length())
    Serial.printf("[boot] wifi creds ABSENT; last wipe: %s "
                  "(btn=10s hold, web=/api/wifi/forget)\n",
                  wipe.c_str());

  if (cfg.length()) {
    JsonDocument d;
    if (!deserializeJson(d, cfg)) {
      SettingsImpact ign;  // side effects are an API concern
      fromJson(d.as<JsonVariantConst>(), false, ign);
    }
  }
  sanitize();
  seedLastCfgJson();  // an unchanged config must not rewrite NVS after boot
}

void Settings::setWifi(const String &ssid, const String &pass) {
  wifiSsid = ssid;
  wifiPass = pass;
  wifiConfigured = ssid.length() > 0;
  Preferences p;
  p.begin("hexaddon", false);
  p.putString("ssid", ssid);
  p.putString("pass", pass);
  p.end();
}

void Settings::clearWifi(const char *src) {
  wifiSsid = "";
  wifiPass = "";
  wifiConfigured = false;
  Preferences p;
  p.begin("hexaddon", false);
  // audit FIRST (a power cut mid-wipe still leaves the record), then remove.
  // Boot prints it whenever the creds are absent: it told apart a squeezed
  // button from a LAN-side /api/wifi/forget after two days of "worked fine".
  p.putString("wwipe", String(src) + " " + String((uint32_t)time(nullptr)));
  p.remove("ssid");
  p.remove("pass");
  p.end();
}

void Settings::factoryReset() {
  lastCfgJson = "";
  Preferences p;
  p.begin("hexaddon", false);
  p.clear();
  p.end();
  // wipe the RAM copy HERE, not in the caller: a stray settings.save() in
  // the restart window (button action, /api/config) would otherwise write
  // the OLD config back into the just-cleared NVS. Seeding the dedup
  // afterwards makes even that stray save a no-op.
  *this = Settings();
  sanitize();
  seedLastCfgJson();
}

static void applyGpio(uint8_t pin, const GpioCfg &g) {
  switch (g.mode) {
    case GpioMode::Output:
      pinMode(pin, OUTPUT);
      digitalWrite(pin, g.value ? HIGH : LOW);
      break;
    case GpioMode::PullUp:
      pinMode(pin, INPUT_PULLUP);
      break;
    default:
      pinMode(pin, INPUT);
      break;
  }
}

void Settings::applyPins() {
  pinMode(PIN_PWR, OUTPUT);
  digitalWrite(PIN_PWR, addonPower ? HIGH : LOW);
  applyGpio(PIN_IO0, gpio0);
  applyGpio(PIN_IO1, gpio1);
}

const char *animPresetStr(AnimPreset p) {
  if (p == AnimPreset::Addon2022) return "addon2022";
  return (p == AnimPreset::Offzone2026) ? "offzone2026" : "offzone2024";
}

AnimPreset animPresetFromStr(const String &s) {
  if (s == "addon2022") return AnimPreset::Addon2022;
  if (s == "offzone2026") return AnimPreset::Offzone2026;
  return AnimPreset::Offzone2024;
}
