#include "web.h"

#include <ArduinoJson.h>
#include <LittleFS.h>
#include <Update.h>
#include <WiFi.h>
#include <Wire.h>
#include <atomic>
#include <esp_task_wdt.h>
#include <time.h>
#include <utility>

#include "leds.h"
#include "display.h"
#include "mqtt.h"
#include "net.h"
#include "ota.h"
#include "sensor.h"
#include "settings.h"
#include "index_html.h"  // generated from data/index.html by scripts/embed_index.py
#include "favicon_svg.h"  // generated from data/favicon.svg by scripts/embed_index.py

// ===========================================================================
// Tiny synchronous HTTP/1.1 server on a plain WiFiServer.
//
// Why not ESPAsyncWebServer: that stack closes the TCP connection after
// EVERY response. With arduino-esp32 lwip defaults (16 tcp pcbs total,
// TIME_WAIT = 2 x 60 s) a single page polling /api/status every 2.5 s
// parks 48 pcbs in TIME_WAIT and exhausts the pool within ~40 s - every
// NEW client is then dropped at SYN level (Chrome shows
// ERR_TOO_MANY_RETRIES, other browsers just look hung).
//
// This server speaks proper keep-alive instead: connections stay
// ESTABLISHED for minutes and TIME_WAIT is never produced. Everything -
// socket reads, parsing, handlers, JSON - runs inside webLoop() in the
// main Arduino loop, the same context as settings/display/leds, so there
// are no cross-task races by construction. Intended load: 1-2 clients.
//
// Responses are QUEUED, never written blocking. A handler only builds the
// head and the body (a String moved into the slot, or PROGMEM it points
// at), and the socket is fed from serviceSlot() with whatever it takes per
// pass. A peer with a closed TCP window (bad link, phone in power save) used
// to park the WHOLE device inside write() - up to 3 s per write, and for as
// long as a trickling 48 KB page kept making "progress". Now such a client
// only occupies its own slot, until TX_STALL_MS pass without progress.
// ===========================================================================

// 4 slots, 4 KB each. The page is one keep-alive connection, a second phone
// is another: 1-2 clients is the real load, 4 leaves headroom. 6 x 8 KB was
// 48 KB of .bss for bodies that never exceed 2.1 KB (a display image is a
// 2048-char hex string in JSON); 4 KB is also the ceiling of one NVS string,
// so nothing storable could be POSTed in a larger body anyway.
#define HTTP_MAX_CLIENTS 4
#define REQ_HEAD_MAX 2048    // request line + headers
#define BODY_MAX 4096        // JSON bodies; /api/update streams instead
#define KEEPALIVE_IDLE_MS 6000
#define BODY_STALL_MS 15000  // body announced but stopped arriving
#define TX_STALL_MS 3000     // peer stopped reading the response: drop it
#define TX_CHUNK 1024        // bytes per socket write while sending a response
// absolute deadlines, on top of the per-byte activity ones: a peer feeding
// one byte every few seconds made "progress" forever and kept its slot
#define HEAD_MAX_MS 10000UL   // request line + headers must be in by then
#define REQ_MAX_MS 30000UL    // ...and a regular body too (the OTA stream has its own stall logic)

// Security headers of the page (sent by serveIndex). The UI is one
// self-contained file - no external script, style, font or image, every
// request goes back to this device - and the policy states exactly that:
// whatever a hostile network could make the page load from elsewhere, the
// browser refuses. script/style keep 'unsafe-inline' because the whole UI IS
// inline; a hash-based policy (which would also disarm injected inline
// handlers) needs a build-time hash and a real browser to validate against.
#define INDEX_SECURITY_HEADERS                                                  \
  "Content-Security-Policy: default-src 'self'; script-src 'self' "             \
  "'unsafe-inline'; style-src 'self' 'unsafe-inline'; img-src 'self' blob: "     \
  "data:; connect-src 'self'; object-src 'none'; base-uri 'none'; "             \
  "form-action 'self'; frame-ancestors 'none'\r\n"                              \
  "X-Frame-Options: DENY\r\n"                                                   \
  "X-Content-Type-Options: nosniff\r\n"                                         \
  "Referrer-Policy: no-referrer\r\n"

static WiFiServer http(80);
static uint32_t restartAt = 0;
static uint8_t imgBuf[IMG_SIZE];

// loop-context side effects (I2C/NeoPixel) — plain byte, single context
enum ApplyBits : uint8_t {
  EFF_PINS = 1,   // settings.applyPins()
  EFF_LEDS = 2,   // ledsApply()
  EFF_DRV = 4,    // displayReinit()
  EFF_FLIP = 8,   // displayApplyFlip()
};
static uint8_t applyEffects = 0;

static void scheduleRestart(uint32_t delayMs = 500) {
  restartAt = millis() + delayMs;
}

// ---------------- connection slots ----------------

struct HttpSlot {
  WiFiClient cli;
  String head;  // request line + headers while being read
  String method, path, query;
  uint8_t body[BODY_MAX];
  size_t bodyLen = 0, contentLen = 0;
  bool headDone = false;
  bool keepAlive = true, stream = false;  // stream = /api/update -> Update.h
  uint32_t lastActivity = 0;
  uint32_t reqAt = 0;  // first byte of the CURRENT request: base of the absolute deadlines

  // response in flight (see the TX note on top)
  bool sending = false;
  String txHead;                   // status line + headers
  String txBody;                   // heap body: JSON, errors
  const uint8_t *txMem = nullptr;  // or a static body (PROGMEM): referenced, not copied
  size_t txLen = 0;                // body length
  size_t txPos = 0;                // bytes of [head + body] handed to the socket so far
  uint32_t txProgressAt = 0;       // when the socket last took something
};
static HttpSlot slot[HTTP_MAX_CLIENTS];

static void resetSlot(HttpSlot &s, bool close) {
  // A peer that vanished mid-upload must release the OTA slot: Update.isRunning()
  // is just `_size > 0` and would stay true until reboot - locking BOTH update
  // paths with 409 and taking MQTT offline with them (mqttLoop watches it).
  if (close && s.stream && Update.isRunning()) Update.abort();
  if (close) {
    s.cli.stop();
    s.cli = WiFiClient();
  }
  s.head = "";
  s.method = s.path = s.query = "";
  s.bodyLen = 0;
  s.contentLen = 0;
  s.headDone = false;
  s.stream = false;
  s.reqAt = 0;
  s.sending = false;
  s.txHead = "";
  s.txBody = "";
  s.txMem = nullptr;
  s.txLen = 0;
  s.txPos = 0;
}

// ---------------- response plumbing ----------------
// Handlers only QUEUE a response; serviceSlot() pushes it to the socket from
// then on (txPump). Two body flavours: a String that is moved into the slot,
// or static/PROGMEM memory that is referenced, not copied - the ~48 KB page
// never passes through the heap.

static const char *statusText(int code) {
  switch (code) {
    case 200: return "OK";
    case 202: return "Accepted";
    case 302: return "Found";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 408: return "Request Timeout";
    case 409: return "Conflict";
    case 413: return "Payload Too Large";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    default: return "Unknown";  // never lie with "OK" on an unmapped code
  }
}

static String responseHead(int code, const char *type, size_t len, bool keepAlive,
                           const char *cache, const char *extraHeader) {
  String h = "HTTP/1.1 ";
  h += code;
  h += ' ';
  h += statusText(code);
  h += "\r\nContent-Type: ";
  h += type;
  h += "\r\nContent-Length: ";
  h += (unsigned)len;
  h += "\r\nConnection: ";
  h += keepAlive ? "keep-alive" : "close";
  h += "\r\nCache-Control: ";
  h += cache;
  h += "\r\n";
  if (extraHeader) h += extraHeader;
  h += "\r\n";
  return h;
}

// body must outlive the transfer: static / PROGMEM storage only
static void respondMem(HttpSlot &s, int code, const char *type, const uint8_t *body,
                       size_t len, const char *cache = "no-store",
                       const char *extraHeader = nullptr) {
  s.txHead = responseHead(code, type, len, s.keepAlive, cache, extraHeader);
  s.txBody = "";
  s.txMem = body;
  s.txLen = len;
  s.txPos = 0;
  s.txProgressAt = millis();
  s.sending = true;
}

static void respondStr(HttpSlot &s, int code, const char *type, String body,
                       const char *cache = "no-store", const char *extraHeader = nullptr) {
  size_t len = body.length();
  s.txHead = responseHead(code, type, len, s.keepAlive, cache, extraHeader);
  s.txBody = std::move(body);
  s.txMem = nullptr;
  s.txLen = len;
  s.txPos = 0;
  s.txProgressAt = millis();
  s.sending = true;
}

// a status line + headers the caller built itself, and no body (304)
static void respondHead(HttpSlot &s, String head) {
  s.txHead = std::move(head);
  s.txBody = "";
  s.txMem = nullptr;
  s.txLen = 0;
  s.txPos = 0;
  s.txProgressAt = millis();
  s.sending = true;
}

static void sendJson(HttpSlot &s, int code, String body) {
  respondStr(s, code, "application/json", std::move(body));
}

// A JSON string literal, whatever the text: quotes, backslashes and control
// characters are escaped. The text is not always a literal of ours -
// Update.errorString() reaches this too, and one unescaped quote used to turn
// the whole error document into something JSON.parse() rejects.
static String jsonEscaped(const char *s) {
  String out;
  if (!s) return out;
  for (; *s; s++) {
    unsigned char c = (unsigned char)*s;
    if (c == '"' || c == '\\') {
      out += '\\';
      out += (char)c;
    } else if (c < 0x20) {
      char b[7];
      snprintf(b, sizeof(b), "\\u%04x", c);
      out += b;
    } else {
      out += (char)c;
    }
  }
  return out;
}

static void sendErr(HttpSlot &s, int code, const char *msg) {
  sendJson(s, code, String("{\"error\":\"") + jsonEscaped(msg) + "\"");
}

static void sendRedirect(HttpSlot &s, const String &to) {
  String loc = "Location: " + to + "\r\n";
  respondStr(s, 302, "text/plain", String(), "no-store", loc.c_str());
}

// Hand the queued response to the socket; true once everything is in.
// WiFiClient::write() is non-blocking (MSG_DONTWAIT) - 0 means the send
// buffer is full: come back on a later pass, never spin here.
static bool txPump(HttpSlot &s) {
  const size_t headLen = s.txHead.length(), total = headLen + s.txLen;
  while (s.txPos < total) {
    const uint8_t *p;
    size_t n;
    if (s.txPos < headLen) {
      p = (const uint8_t *)s.txHead.c_str() + s.txPos;
      n = headLen - s.txPos;
    } else {
      p = (s.txMem ? s.txMem : (const uint8_t *)s.txBody.c_str()) + (s.txPos - headLen);
      n = total - s.txPos;
    }
    if (n > TX_CHUNK) n = TX_CHUNK;
    size_t w = s.cli.write(p, n);
    if (w == 0) return false;         // socket full
    s.txPos += w;
    s.txProgressAt = millis();
    if (w < n) return false;          // partial write: the buffer is full now
  }
  return true;
}

// one pass of response service for a slot with something queued: push what
// the socket takes; recycle the slot when done, drop it when stalled
static void txService(HttpSlot &s) {
  if (txPump(s)) {
    bool ka = s.keepAlive;
    resetSlot(s, !ka);
  } else if (millis() - s.txProgressAt > TX_STALL_MS) {
    resetSlot(s, true);
  }
}

// The one remaining blocking writer: the legacy LittleFS fallback in
// serveIndex() streams a file it cannot reference by pointer. It only runs
// on a hand-built firmware without the embedded page.
static bool writeAll(WiFiClient &cli, const uint8_t *d, size_t n) {
  size_t off = 0;
  uint32_t stall = millis();
  while (off < n) {
    // the loop task is subscribed to the task watchdog (setup()): a slow
    // peer must not turn this blocking writer into a watchdog reset
    esp_task_wdt_reset();
    if (!cli.connected()) return false;
    size_t w = cli.write(d + off, n - off);
    if (w) {
      off += w;
      stall = millis();
    } else if (millis() - stall > 3000) {
      return false;
    } else {
      delay(1);
    }
  }
  return true;
}

static String queryParam(const String &q, const char *name) {
  int pos = 0;
  while (pos >= 0 && pos < (int)q.length()) {
    int amp = q.indexOf('&', pos);
    String pair = (amp < 0) ? q.substring(pos) : q.substring(pos, amp);
    int eq = pair.indexOf('=');
    if (eq > 0 && pair.substring(0, eq) == name) {
      String v = pair.substring(eq + 1), out;
      for (int i = 0; i < (int)v.length(); i++) {
        char ch = v[i];
        if (ch == '+') {
          out += ' ';
        } else if (ch == '%' && i + 2 < (int)v.length()) {
          out += (char)strtol(v.substring(i + 1, i + 3).c_str(), nullptr, 16);
          i += 2;
        } else {
          out += ch;
        }
      }
      return out;
    }
    pos = (amp < 0) ? -1 : amp + 1;
  }
  return "";
}

// ---------------- hex helpers (no raw binary over JSON) ----------------

static int hexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

static String toHex(const uint8_t *d, size_t n) {
  static const char *H = "0123456789ABCDEF";
  String s;
  s.reserve(n * 2);
  for (size_t i = 0; i < n; i++) {
    s += H[d[i] >> 4];
    s += H[d[i] & 0x0F];
  }
  return s;
}

static bool fromHex(const String &s, uint8_t *out, size_t n) {
  if (s.length() != n * 2) return false;
  for (size_t i = 0; i < n; i++) {
    int a = hexVal(s[i * 2]);
    int b = hexVal(s[i * 2 + 1]);
    if (a < 0 || b < 0) return false;
    out[i] = (uint8_t)((a << 4) | b);
  }
  return true;
}

static String addrStr(uint8_t addr) {
  char b[6];
  snprintf(b, sizeof(b), "0x%02X", addr);
  return String(b);
}

// accepts "0x3C"/"0x3D" (and plain 60/61)
static bool parseAddr(const String &s, uint8_t &out) {
  if (!s.length()) return false;
  long v = strtol(s.c_str(), nullptr, 0);
  if (v == DISP_ADDR0 || v == DISP_ADDR1) {
    out = (uint8_t)v;
    return true;
  }
  return false;
}

// ---------------- json ----------------

static void fillStatus(JsonDocument &d) {
  d["ok"] = true;
  d["version"] = FW_VERSION;
  d["build"] = buildStamp();  // tells local builds apart (same FW_VERSION)
  d["uptime"] = millis() / 1000;
  d["heap"] = ESP.getFreeHeap();
  {
    // локальное время устройства (для карточек расписания в Обзоре):
    // unix-время; смещение зоны страница считает из cfg.tz (все зоны в
    // TZ_LIST простые UTC±N, POSIX-формат)
    d["now"] = (uint32_t)time(nullptr);
  }
  d["portal"] = netIsPortal();
  d["wifiConfigured"] = settings.wifiConfigured;

  JsonObject sta = d["sta"].to<JsonObject>();
  sta["connected"] = (WiFi.status() == WL_CONNECTED);
  // full portal: the STA interface is off and forgets its SSID — take it
  // from the saved settings so the page can say which network failed
  String ssid = WiFi.SSID();
  if (!ssid.length()) ssid = settings.wifiSsid;
  sta["ssid"] = ssid;
  sta["ip"] = WiFi.localIP().toString();
  sta["rssi"] = WiFi.RSSI();
  sta["mac"] = WiFi.macAddress();
  sta["hostname"] = settings.hostname;
  // why the last connection attempt failed (shown on the portal page)
  sta["disconnect"] = netLastDisconnectReason();
  sta["disconnectName"] = netLastDisconnectName();

  if (netIsPortal()) {
    JsonObject ap = d["ap"].to<JsonObject>();
    ap["active"] = true;
    ap["ssid"] = WiFi.softAPSSID();
    ap["ip"] = WiFi.softAPIP().toString();
    ap["clients"] = WiFi.softAPgetStationNum();
    ap["failed"] = netApFailed();  // AP never came up: UI is unreachable
  } else {
    d["ap"]["active"] = false;
  }

  d["panels"] = settings.panels;
  d["leds"] = settings.ledCount();
  d["anim"] = settings.anim;
  d["animOn"] = settings.animOn;
  d["brightness"] = settings.brightness;
  // HA-side edits (MQTT) land here: without these the page's next save
  // shipped the whole cfg with the OLD speed/color/colorRandom and
  // reverted them (syncCfgFromStatus pulls these into cfg)
  d["speed"] = settings.speed;
  d["colorRandom"] = settings.colorRandom;
  d["color"] = settings.colorHex();  // the same "#RRGGBB" the cfg carries
  {
    JsonArray ma = d["displayModes"].to<JsonArray>();
    ma.add(dispModeStr(settings.displayMode[0]));
    ma.add(dispModeStr(settings.displayMode[1]));
  }
  {
    JsonArray ap = d["animPresets"].to<JsonArray>();
    ap.add(animPresetStr(settings.animPreset[0]));
    ap.add(animPresetStr(settings.animPreset[1]));
  }
  d["addonPower"] = settings.addonPower;
  d["ledMa"] = ledsCurrentMa();  // live strip draw, for the Панели tab
  d["mqtt"] = mqttStateStr();    // online | offline | off
  d["mdnsSelf"] = netMdnsSelfOk();  // false = ".local dead, IP alive" state

  uint8_t plist[DISP_NUM];
  int pn = displayPresentList(plist, DISP_NUM);
  JsonArray da = d["displays"].to<JsonArray>();
  for (int i = 0; i < pn; i++) {
    JsonObject o = da.add<JsonObject>();
    o["addr"] = addrStr(plist[i]);
    o["hasImage"] = displayHasImage(plist[i]);
  }

  JsonObject g0 = d["gpio0"].to<JsonObject>();
  g0["mode"] = gpioModeStr(settings.gpio0.mode);
  g0["value"] = settings.gpio0.value;
  g0["state"] = digitalRead(PIN_IO0);
  JsonObject g1 = d["gpio1"].to<JsonObject>();
  g1["mode"] = gpioModeStr(settings.gpio1.mode);
  g1["value"] = settings.gpio1.value;
  g1["state"] = digitalRead(PIN_IO1);

  JsonObject sen = d["sensor"].to<JsonObject>();
  sen["present"] = sensorPresent();
  if (sensorPresent()) {
    sen["addr"] = addrStr(sensorAddr());
    sen["chip"] = sensorChip();
    if (!isnan(sensorTemp())) {
      sen["temp"] = (double)sensorTemp();
      if (!isnan(sensorHum())) sen["hum"] = (double)sensorHum();
      sen["pres"] = (double)sensorPres();
    }
  }

  JsonArray an = d["anims"].to<JsonArray>();
  for (int i = 0; i < NUM_ANIMS; i++) an.add(ledsAnimName(i));
}

static String docStr(JsonDocument &d) {
  String out;
  serializeJson(d, out);
  return out;
}

static bool applyConfig(JsonVariantConst d) {
  // Which fields exist - types, ranges, legacy keys, "empty password keeps
  // the stored one" - is Settings' business (Settings::fromJson, the same
  // schema the NVS blob uses). Here the result is only turned into effects.
  SettingsImpact imp;
  settings.fromJson(d, true, imp);
  settings.sanitize();
  settings.save();
  applyEffects |= EFF_PINS | EFF_LEDS;  // cheap, idempotent
  if (imp.driver) applyEffects |= EFF_DRV;
  if (imp.flip) applyEffects |= EFF_FLIP;
  if (imp.mqtt) mqttRestart();  // reconnect with the new broker config
  return imp.hostname;
}

// ---------------- handlers ----------------

static void handleStatus(HttpSlot &s) {
  JsonDocument d;
  fillStatus(d);
  sendJson(s, 200, docStr(d));
}

static void handleConfigGet(HttpSlot &s) {
  JsonDocument d;
  settings.toJson(d.to<JsonObject>(), true);  // the API copy: without mqttPass
  sendJson(s, 200, docStr(d));
}

static void handleConfigPost(HttpSlot &s) {
  JsonDocument d;
  if (deserializeJson(d, s.body, s.bodyLen)) {
    sendErr(s, 400, "bad json");
    return;
  }
  bool reboot = applyConfig(d.as<JsonVariantConst>());
  sendJson(s, 200, reboot ? "{\"ok\":true,\"reboot\":true}" : "{\"ok\":true}");
  if (reboot) scheduleRestart();
}

// Reveal the stored MQTT broker password — ONLY on this explicit POST.
// GET /api/config never carries it, so the password does not ride every
// page load (DOM/JS-heap/browser extensions/cache surface). The POST shape
// keeps it out of caches, prefetch and automated scanners; within the
// deliberate no-auth LAN model it is not a secret from an ACTIVE attacker
// (who owns /api/factory anyway) — this closes the PASSIVE leak only.
static void handleMqttPass(HttpSlot &s) {
  JsonDocument d;
  d["pass"] = settings.mqttPass;
  sendJson(s, 200, docStr(d));
}

// ---------------- wifi ----------------

// Async scan: the first request starts it, polling requests collect the
// result. (Everything runs in the same loop, the async scan just keeps
// the radio sweeping in the background instead of blocking us.)
// scanStarted/scanAt are read by the mDNS WATCHDOG TASK through
// webScanRecent() while webLoop writes them - atomics, like everything
// that crosses a task border (see net.cpp failCount & co). Relaxed is
// enough: a torn read costs one stale "recent" verdict, no other state
// is published through them.
static std::atomic<bool> scanStarted{false};
static std::atomic<uint32_t> scanAt{0};  // when the scan was kicked off

#define SCAN_STALE_MS 30000UL  // result uncollected this long = garbage

bool webScanRecent() {
  // true while a /api/networks scan is recent enough that the radio may
  // still be hopping channels. The core's SCANNING bit times out after
  // max_ms_per_chan*20 while the driver keeps scanning — net.cpp's mDNS
  // watchdog needs a source of truth that does not lie.
  return scanStarted.load(std::memory_order_relaxed) &&
         millis() - scanAt.load(std::memory_order_relaxed) < SCAN_STALE_MS;
}

static void handleNetworks(HttpSlot &s) {
  if (!scanStarted) {
    // the reconnect fallback may own the radio with ITS scan right now
    // (net.cpp): a scan start would bounce off it, and collecting or
    // deleting that result from under it wastes the attempt - answer
    // "busy" and start ours on a later poll
    if (netDirectedScanning()) {
      sendJson(s, 202, "{\"scanning\":true}");
      return;
    }
    // show_hidden=true: hidden APs surface as records with an empty SSID,
    // otherwise the driver drops them and the "Скрытая сеть" row never
    // appears no matter what the handler does with them.
    // 120 ms/channel keeps an idle-radio scan at ~2 s.
    // The RETURN CODE matters: WIFI_SCAN_RUNNING = the driver took it.
    // A refused start (< 0, driver busy) must NOT latch scanStarted -
    // otherwise /api/networks answers "scanning" for the whole 30 s
    // window; without the latch the next poll retries the start at once.
    if (WiFi.scanNetworks(true, true, false, 120) == WIFI_SCAN_RUNNING) {
      scanStarted = true;
      scanAt = millis();
    }
    sendJson(s, 202, "{\"scanning\":true}");
    return;
  }
  int st = WiFi.scanComplete();
  bool stale = millis() - scanAt > SCAN_STALE_MS;
  if (st == WIFI_SCAN_RUNNING) {
    // a wedged scan must not leave the page polling "scanning" forever
    if (stale) {
      if (!netDirectedScanning()) WiFi.scanDelete();  // not ours to delete
      scanStarted = false;
    }
    sendJson(s, 202, "{\"scanning\":true}");
    return;
  }
  if (st < 0) {
    // The core declares a scan failed after max_ms_per_chan*20 (a mere
    // 2.4 s at our 120 ms/channel) and clears its SCANNING bit — but a
    // scan running on a CONNECTED STA routinely takes 10-20+ s (the
    // driver keeps popping back to the home channel to serve our own
    // traffic) and keeps running in the driver regardless of the core's
    // status bits. This was the "won't scan from the web while
    // connected" bug: the core's premature FAILED made us drop the scan
    // on every poll and restart it into ESP_ERR_WIFI_STATE forever.
    // Trust OUR deadline (SCAN_STALE_MS) instead: keep answering
    // "scanning" — the DONE event still arrives and the result is
    // collected normally below.
    if (!stale) {
      sendJson(s, 202, "{\"scanning\":true}");
      return;
    }
    WiFi.scanDelete();
    scanStarted = false;
    sendJson(s, 202, "{\"scanning\":true}");
    return;
  }
  if (stale) {
    // finished long ago but nobody collected it (the tab was closed mid
    // scan): the radio picture may have changed since — drop it and let
    // the next request start a fresh scan instead of serving the old one
    WiFi.scanDelete();
    scanStarted = false;
    sendJson(s, 202, "{\"scanning\":true}");
    return;
  }
  int n = st;
  struct Net {
    String ssid;
    int32_t rssi;
    bool sec;
    bool hidden;
  };
  Net list[24];
  int cnt = 0;
  for (int i = 0; i < n && cnt < 24; i++) {
    String s = WiFi.SSID(i);
    // hidden APs show up in scan results with an empty SSID — keep them
    // (flagged), otherwise the user thinks the radio is blind
    bool hidden = !s.length();
    bool sec = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
    int32_t rssi = WiFi.RSSI(i);
    bool dup = false;
    for (int j = 0; j < cnt; j++) {
      // all hidden APs collapse into ONE row: they are indistinguishable
      // in the list anyway (the name is typed by hand)
      if (list[j].hidden == hidden && (hidden || list[j].ssid == s)) {
        if (rssi > list[j].rssi) {
          list[j].rssi = rssi;
          list[j].sec = sec;
        }
        dup = true;
        break;
      }
    }
    if (!dup) {
      list[cnt].ssid = s;
      list[cnt].rssi = rssi;
      list[cnt].sec = sec;
      list[cnt].hidden = hidden;
      cnt++;
    }
  }
  for (int i = 0; i < cnt; i++) {
    for (int j = i + 1; j < cnt; j++) {
      if (list[j].rssi > list[i].rssi) {
        Net t = list[i];
        list[i] = list[j];
        list[j] = t;
      }
    }
  }
  WiFi.scanDelete();
  scanStarted = false;

  JsonDocument d;
  JsonArray arr = d["networks"].to<JsonArray>();
  for (int i = 0; i < cnt; i++) {
    JsonObject o = arr.add<JsonObject>();
    o["ssid"] = list[i].ssid;
    o["rssi"] = list[i].rssi;
    o["secure"] = list[i].sec;
    o["hidden"] = list[i].hidden;
  }
  sendJson(s, 200, docStr(d));
}

static void handleWifiPost(HttpSlot &s) {
  JsonDocument d;
  if (deserializeJson(d, s.body, s.bodyLen)) {
    sendErr(s, 400, "bad json");
    return;
  }
  String ssid = d["ssid"] | "";
  String pass = d["pass"] | "";
  if (!ssid.length()) {
    sendErr(s, 400, "empty ssid");
    return;
  }
  if (ssid.length() > 32 || pass.length() > 63) {
    // 63, not 64: a WPA-PSK passphrase is 8..63 chars by spec — the 64th
    // would be silently rejected by the AP, and the user would hunt a
    // "wrong password" that was actually a truncated one
    sendErr(s, 400, "ssid/pass too long");
    return;
  }
  settings.setWifi(ssid, pass);
  if (netIsPortal()) {
    // no reboot: keep the AP (and the phone's page) alive through the
    // transition — netLoop closes the portal once STA connects, the page
    // follows the device by its new IP (works on Android too, .local doesn't)
    netPortalTrySta();
    sendJson(s, 200, "{\"ok\":true,\"msg\":\"Сохранено, подключаюсь...\"}");
  } else {
    // changing Wi-Fi from the normal UI: plain reboot into the new network
    sendJson(s, 200, "{\"ok\":true,\"msg\":\"Сохранено, перезагрузка...\"}");
    scheduleRestart(700);
  }
}

static void handleWifiForget(HttpSlot &s) {
  settings.clearWifi("web");
  sendJson(s, 200, "{\"ok\":true,\"msg\":\"Сеть забыта\"}");
  scheduleRestart(700);
}

// ---------------- display image ----------------

static void handleImageGet(HttpSlot &s) {
  uint8_t addr;
  if (!parseAddr(queryParam(s.query, "addr"), addr)) {
    sendErr(s, 400, "addr=0x3C|0x3D");
    return;
  }
  static uint8_t buf[IMG_SIZE];  // loop context, no reentry -> .bss, not stack
  ::memset(buf, 0, IMG_SIZE);
  bool exists = displayHasImage(addr);
  if (exists) displayCopyImage(addr, buf);
  JsonDocument d;
  d["addr"] = addrStr(addr);
  d["exists"] = exists;
  d["size"] = IMG_SIZE;
  d["data"] = toHex(buf, IMG_SIZE);
  sendJson(s, 200, docStr(d));
}

static void handleImagePost(HttpSlot &s) {
  JsonDocument d;
  if (deserializeJson(d, s.body, s.bodyLen)) {
    sendErr(s, 400, "bad json");
    return;
  }
  uint8_t addr;
  if (!parseAddr(d["addr"] | "", addr)) {
    sendErr(s, 400, "addr=0x3C|0x3D");
    return;
  }
  String data = d["data"] | "";
  if (!fromHex(data, imgBuf, IMG_SIZE)) {
    sendErr(s, 400, "need 1024 bytes hex");
    return;
  }
  if (!displaySaveImage(addr, imgBuf, IMG_SIZE)) {
    sendErr(s, 500, "save failed");
    return;
  }
  displayToast("Image " + addrStr(addr));
  sendJson(s, 200, "{\"ok\":true}");
}

static void handleImageDelete(HttpSlot &s) {
  uint8_t addr;
  if (!parseAddr(queryParam(s.query, "addr"), addr)) {
    sendErr(s, 400, "addr=0x3C|0x3D");
    return;
  }
  displayClearImage(addr);
  displayToast("Deleted " + addrStr(addr));
  sendJson(s, 200, "{\"ok\":true}");
}

// ---------------- system ----------------

static void handleReboot(HttpSlot &s) {
  sendJson(s, 200, "{\"ok\":true}");
  scheduleRestart(600);
}

static void handleSensorHistory(HttpSlot &s) {
  static int16_t bt[HIST_N], bh[HIST_N], bp[HIST_N];  // .bss, not stack
  static uint32_t bts[HIST_N];
  int n = sensorHistory(bt, bh, bp, bts, HIST_N);
  JsonDocument d;
  d["interval"] = settings.histStepMin;  // minutes between points
  d["now"] = (uint32_t)time(nullptr);
  JsonArray ta = d["t"].to<JsonArray>();
  JsonArray ha = d["h"].to<JsonArray>();
  JsonArray pa = d["p"].to<JsonArray>();
  JsonArray ts = d["ts"].to<JsonArray>();
  for (int i = 0; i < n; i++) {
    ta.add(bt[i]);
    ha.add(bh[i]);
    pa.add(bp[i]);
    ts.add(bts[i]);
  }
  sendJson(s, 200, docStr(d));
}

static void handleFactory(HttpSlot &s) {
  mqttCancelSave();  // first: a deferred MQTT save must not outlive the wipe
  settings.factoryReset();  // wipes NVS AND the RAM copy (see impl)
  sensorHistClear();  // same for the history ring (flush runs pre-restart)
  LittleFS.remove("/img_3c.xbm");  // legacy images (pre-NVS firmware)
  LittleFS.remove("/img_3d.xbm");
  applyEffects |= EFF_PINS;
  sendJson(s, 200, "{\"ok\":true}");
  scheduleRestart(800);
}

// ---------------- OTA from the GitHub release feed ----------------

static void handleUpdateCheck(HttpSlot &s) {
  const OtaState o = otaState();  // mutex-protected snapshot
  // a failed check (no internet yet / rate limit) is retried after a minute,
  // a successful one is cached for the full TTL — «Ошибка проверки» must
  // not sit there for 10 minutes after the router comes back
  uint32_t ttl = o.netError ? 60000UL : CHECK_TTL_MS;
  if (o.checking || !o.checked || millis() - o.checkedAt > ttl) {
    if (!o.checking) otaCheckAsync();
    sendJson(s, 202, "{\"checking\":true}");
    return;
  }
  if (o.netError) {
    sendJson(s, 200, "{\"current\":\"" + String(FW_VERSION) + "\",\"error\":\"check failed\"}");
    return;
  }
  JsonDocument d;
  d["current"] = FW_VERSION;
  d["latest"] = o.latest;
  d["available"] = otaNewerThan(o.latest);
  sendJson(s, 200, docStr(d));
}

static void handleOtaStart(HttpSlot &s) {
  String err;
  if (!otaStart(err)) {
    sendErr(s, 409, err.c_str());
    return;
  }
  sendJson(s, 202, "{\"ok\":true}");
}

static void handleOtaStatus(HttpSlot &s) {
  const OtaState o = otaState();  // mutex-protected snapshot
  JsonDocument d;
  d["state"] = o.stage;
  d["progress"] = o.progress;
  if (o.error.length()) d["error"] = o.error;
  sendJson(s, 200, docStr(d));
}

// ---------------- static ----------------

// If-None-Match check against the raw request head. Header names are
// case-insensitive, so scan a lowercased copy; the hex etag is unique
// enough that a substring match after the header name cannot false-positive.
static bool etagMatches(HttpSlot &s, uint32_t etag) {
  // Header names are case-insensitive (lowercased copy), and the HEADER is
  // found by its own line start - not as a substring of some other value.
  // Its value is a list of entity tags (or *): a WHOLE tag is compared,
  // quotes included. A substring search used to do the job here.
  String h = s.head;
  h.toLowerCase();
  int p = h.indexOf("\nif-none-match:");
  if (p < 0) return false;
  p += 15;
  int e = h.indexOf("\r\n", p);
  String v = (e < 0) ? h.substring(p) : h.substring(p, e);
  const String want = "\"" + String(etag, 16) + "\"";
  int pos = 0;
  for (;;) {
    int c = v.indexOf(',', pos);
    String item = (c < 0) ? v.substring(pos) : v.substring(pos, c);
    item.trim();
    if (item.startsWith("w/")) item = item.substring(2);  // If-None-Match compares weakly
    if (item == "*" || item == want) return true;
    if (c < 0) return false;
    pos = c + 1;
  }
}

static void serveIndex(HttpSlot &s) {
  if (INDEX_HTML_GZ_LEN) {
    // ETag = FNV-1a over the gzipped page (changes with every build), so
    // a revisiting browser gets a bodyless 304 instead of ~50 KB again
    static uint32_t etag = 0;
    if (!etag) {
      etag = 2166136261u;
      for (size_t i = 0; i < INDEX_HTML_GZ_LEN; i++) {
        etag = (etag ^ INDEX_HTML_GZ[i]) * 16777619u;
      }
    }
    if (etagMatches(s, etag)) {
      String h = "HTTP/1.1 304 Not Modified\r\nETag: \"" + String(etag, 16) +
                 "\"\r\nCache-Control: no-cache\r\nConnection: " +
                 String(s.keepAlive ? "keep-alive" : "close") + "\r\n\r\n";
      respondHead(s, std::move(h));
      return;
    }
    // embedded (gzip) page: OTA updates it together with the firmware
    String extra = String(INDEX_SECURITY_HEADERS) + "Content-Encoding: gzip\r\nETag: \"" +
                   String(etag, 16) + "\"\r\n";
    respondMem(s, 200, "text/html; charset=utf-8", INDEX_HTML_GZ, INDEX_HTML_GZ_LEN,
               "no-cache", extra.c_str());
    return;
  }
  // fallback for a hand-built firmware without the embedded page
  if (LittleFS.exists("/index.html")) {
    File f = LittleFS.open("/index.html", "r");
    if (f) {
      size_t len = f.size();
      String h = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                 "Content-Length: " + String((unsigned)len) +
                 "\r\nConnection: " + String(s.keepAlive ? "keep-alive" : "close") +
                 "\r\nCache-Control: no-cache\r\n" INDEX_SECURITY_HEADERS "\r\n";
      if (writeAll(s.cli, (const uint8_t *)h.c_str(), h.length())) {
        uint8_t buf[1024];
        while (len) {
          size_t n = f.read(buf, sizeof(buf));
          if (!n || !writeAll(s.cli, buf, n)) break;
          len -= n;
        }
      }
      f.close();
      return;
    }
  }
  respondStr(s, 500, "text/plain; charset=utf-8", "index.html is not built in");
}

static void serveFavicon(HttpSlot &s) {
  if (!FAVICON_SVG_LEN) {  // data/favicon.svg was missing at build time
    sendErr(s, 404, "no favicon");
    return;
  }
  respondMem(s, 200, "image/svg+xml", FAVICON_SVG, FAVICON_SVG_LEN, "max-age=86400");
}

static void handleNotFound(HttpSlot &s) {
  if (netIsPortal()) {
    // captive portal: redirect probes and everything else to the setup page
    sendRedirect(s, String("http://") + WiFi.softAPIP().toString() + "/");
    return;
  }
  if ((s.method == "GET" || s.method == "HEAD") && !s.path.startsWith("/api/")) {
    serveIndex(s);
    return;
  }
  sendErr(s, 404, "not found");
}

// ---------------- request parsing / dispatch ----------------

static bool parseHead(HttpSlot &s) {
  int blank = s.head.indexOf("\r\n\r\n");
  int lineEnd = s.head.indexOf("\r\n");
  if (blank < 0 || lineEnd < 0) return false;
  String reqLine = s.head.substring(0, lineEnd);
  int sp1 = reqLine.indexOf(' ');
  int sp2 = reqLine.lastIndexOf(' ');
  if (sp1 <= 0 || sp2 <= sp1 + 1) return false;
  s.method = reqLine.substring(0, sp1);
  String target = reqLine.substring(sp1 + 1, sp2);
  String version = reqLine.substring(sp2 + 1);
  int q = target.indexOf('?');
  if (q >= 0) {
    s.query = target.substring(q + 1);
    target = target.substring(0, q);
  } else {
    s.query = "";
  }
  s.path = target;
  s.keepAlive = !version.equalsIgnoreCase("HTTP/1.0");
  s.contentLen = 0;

  int pos = lineEnd + 2;
  while (pos < blank) {
    int e = s.head.indexOf("\r\n", pos);
    if (e < 0 || e > blank) e = blank;
    String ln = s.head.substring(pos, e);
    int c = ln.indexOf(':');
    if (c > 0) {
      String name = ln.substring(0, c);
      String val = ln.substring(c + 1);
      name.trim();
      name.toLowerCase();
      val.trim();
      if (name == "content-length") {
        s.contentLen = (size_t)strtoull(val.c_str(), nullptr, 10);
      } else if (name == "connection") {
        String v = val;
        v.toLowerCase();
        if (v.indexOf("close") >= 0) s.keepAlive = false;
        else if (v.indexOf("keep-alive") >= 0) s.keepAlive = true;
      }
    }
    pos = e + 2;
  }
  return true;
}

static void dispatch(HttpSlot &s) {
  // HEAD is routed like GET; dispatchAndSend() strips the body afterwards
  bool get = (s.method == "GET" || s.method == "HEAD"),
        post = (s.method == "POST"), del = (s.method == "DELETE");
  const String &p = s.path;

  if (get && p == "/") return (void)serveIndex(s);
  if (get && (p == "/favicon.svg" || p == "/favicon.ico")) return (void)serveFavicon(s);
  if (get && p == "/api/status") return (void)handleStatus(s);
  if (get && p == "/api/sensor/history") return (void)handleSensorHistory(s);
  if (get && p == "/api/config") return (void)handleConfigGet(s);
  if (post && p == "/api/config") return (void)handleConfigPost(s);
  if (post && p == "/api/mqtt-pass") return (void)handleMqttPass(s);
  if (get && p == "/api/networks") return (void)handleNetworks(s);
  if (post && p == "/api/wifi") return (void)handleWifiPost(s);
  if (post && p == "/api/wifi/forget") return (void)handleWifiForget(s);
  if (get && p == "/api/display/image") return (void)handleImageGet(s);
  if (post && p == "/api/display/image") return (void)handleImagePost(s);
  if (del && p == "/api/display/image") return (void)handleImageDelete(s);
  if (post && p == "/api/reboot") return (void)handleReboot(s);
  if (post && p == "/api/factory") return (void)handleFactory(s);
  if (get && p == "/api/update/check") return (void)handleUpdateCheck(s);
  if (get && p == "/api/update/ota") return (void)handleOtaStatus(s);
  if (post && p == "/api/update/ota") return (void)handleOtaStart(s);
  handleNotFound(s);
}

// Build the response and start pushing it. HEAD gets exactly the headers a
// GET would send - same status line, same Content-Length - and never a body
// (RFC 9110 §9.3.2); it used to be answered with a 404.
static void dispatchAndSend(HttpSlot &s) {
  dispatch(s);
  if (s.method == "HEAD" && s.sending && s.txLen) {
    s.txBody = "";
    s.txMem = nullptr;
    s.txLen = 0;
  }
  txService(s);  // push the response; recycles the slot once it is out
}

// POST /api/update - the firmware .bin as a RAW body (no multipart): the
// bytes are streamed straight into the inactive OTA slot as they arrive.
// Returns false with the error response already QUEUED (the caller delivers
// it and closes).
static bool startUpdateStream(HttpSlot &s) {
  if (otaDownloadActive() || Update.isRunning()) {
    sendErr(s, 409, "another update is in progress");
    return false;
  }
  if (!s.contentLen) {
    sendErr(s, 400, "empty body");
    return false;
  }
  uint32_t left;
  if (otaOnProbation(left)) {  // a fresh image is on probation: refused before a byte is taken
    String m = String(F("the device is still verifying the current firmware, retry in ")) + (unsigned)left + F(" s");
    sendErr(s, 409, m.c_str());
    return false;
  }
  if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
    sendErr(s, 500, Update.errorString());
    return false;
  }
  s.stream = true;
  s.bodyLen = 0;
  Serial.printf("[ota] upload: streaming %u bytes\n", (unsigned)s.contentLen);
  return true;
}

static void finishUpdateStream(HttpSlot &s) {
  bool ok = Update.end(true);
  Serial.printf("[ota] upload: %u bytes, %s\n", (unsigned)s.bodyLen, ok ? "ok" : "FAIL");
  if (ok) {
    sendJson(s, 200, "{\"ok\":true}");
    scheduleRestart(600);
  } else {
    Update.printError(Serial);
    sendErr(s, 500, Update.errorString());
  }
}

static void serviceSlot(HttpSlot &s) {
  if (!s.cli) return;
  if (!s.cli.connected() && !s.cli.available()) {
    resetSlot(s, true);
    return;
  }

  // A response is in flight: feed the socket. Nothing else happens on this
  // slot until it is out (a pipelined request just waits in the socket).
  if (s.sending) {
    txService(s);
    return;
  }

  uint32_t now = millis();
  int avail = s.cli.available();

  // Absolute deadlines, on top of the per-byte activity ones below (those
  // only ever saw "progress"): a head or a regular body that has not arrived
  // by now belongs to a peer feeding one byte at a time - it does not get to
  // keep a slot for ever. The OTA upload has its own stall logic.
  if (s.reqAt && !s.stream && now - s.reqAt > (s.headDone ? REQ_MAX_MS : HEAD_MAX_MS)) {
    s.keepAlive = false;
    sendErr(s, 408, "request timeout");
    txService(s);
    return;
  }
  if (!avail) {
    if (s.contentLen) {  // mid-request: waiting for the body to arrive
      if (now - s.lastActivity > BODY_STALL_MS) resetSlot(s, true);
    } else if (now - s.lastActivity > KEEPALIVE_IDLE_MS) {  // idle keep-alive
      resetSlot(s, true);
    }
    return;
  }
  s.lastActivity = now;
  if (!s.reqAt) s.reqAt = now;  // the first byte of this request

  if (!s.headDone) {
    while (s.cli.available()) {
      char c = (char)s.cli.read();
      s.head += c;
      if (s.head.length() >= 4 && s.head.endsWith("\r\n\r\n")) {
        s.headDone = true;
        break;
      }
      if (s.head.length() > REQ_HEAD_MAX) {
        s.keepAlive = false;
        sendErr(s, 431, "headers too large");
        txService(s);
        return;
      }
    }
    if (!s.headDone) return;
    if (!parseHead(s)) {
      s.keepAlive = false;
      sendErr(s, 400, "bad request");
      txService(s);
      return;
    }
    if (s.method == "POST" && s.path == "/api/update") {
      if (!startUpdateStream(s)) {
        s.keepAlive = false;
        txService(s);
      }
      return;  // body bytes are streamed on the next passes
    }
    if (s.contentLen > BODY_MAX) {
      s.keepAlive = false;
      sendErr(s, 413, "too large");
      txService(s);
      return;
    }
    if (!s.contentLen) {
      dispatchAndSend(s);
      return;
    }
    return;  // body arrives on the next passes
  }

  if (s.stream) {  // /api/update: bytes go straight into the OTA slot
    uint8_t buf[1024];
    bool done = false;
    while (!done && s.cli.available()) {
      int n = s.cli.read(buf, sizeof(buf));
      if (n <= 0) break;
      if (!s.bodyLen && buf[0] != 0xE9) {
        // not an ESP image (magic byte): reject before burning the slot
        Update.end(false);
        sendErr(s, 400, "not a firmware image");
        done = true;
      } else if (Update.write(buf, n) != (size_t)n) {
        Update.printError(Serial);
        // end(false) is a no-op after a write error: it keeps the message
        // that errorString() reports below
        Update.end(false);
        sendErr(s, 500, Update.errorString());
        done = true;
      } else {
        s.bodyLen += n;
        if (s.contentLen && s.bodyLen >= s.contentLen) {
          finishUpdateStream(s);
          done = true;
        }
      }
    }
    if (done) {
      s.keepAlive = false;
      txService(s);  // deliver the verdict, then close: the device reboots anyway
    }
    return;
  }

  // regular body: accumulate until contentLen, then dispatch
  while (s.bodyLen < s.contentLen && s.cli.available()) {
    size_t want = s.contentLen - s.bodyLen;
    int n = s.cli.read(s.body + s.bodyLen, want);
    if (n <= 0) break;
    s.bodyLen += n;
  }
  if (s.bodyLen >= s.contentLen) dispatchAndSend(s);
}

void webBegin() {
  http.begin();
  http.setNoDelay(true);
}

void webLoop() {
  // accept new clients into free slots. NOTE: never assign slot[i] =
  // HttpSlot() here - that would materialize a whole temporary on the
  // loopTask stack (16 KB here) just to throw it away, body buffer
  // included: ~4 KB now, half the stack back when BODY_MAX was 8 KB.
  // resetSlot() clears in place.
  while (http.hasClient()) {
    bool placed = false;
    for (int i = 0; i < HTTP_MAX_CLIENTS && !placed; i++) {
      if (!slot[i].cli) {
        resetSlot(slot[i], false);
        slot[i].cli = http.accept();
        slot[i].lastActivity = millis();
        placed = true;
      }
    }
    if (!placed) {  // full: accept and drop politely
      WiFiClient extra = http.accept();
      extra.stop();
    }
  }

  // heartbeat, synced with the [net] one: how many connection slots are
  // busy. "slots=6/6" while the page is dead = clients leaking sockets;
  // "slots=0/6" = the packets do not even reach us (WiFi/lwip level)
  static uint32_t hbAt = 0;
  if ((int32_t)(millis() - hbAt) >= 0) {
    hbAt = millis() + 30000;
    int used = 0;
    for (int i = 0; i < HTTP_MAX_CLIENTS; i++)
      if (slot[i].cli) used++;
    Serial.printf("[web] hb slots=%d/%d scan=%d\n", used, HTTP_MAX_CLIENTS,
                  (int)WiFi.scanComplete());
  }

  for (int i = 0; i < HTTP_MAX_CLIENTS; i++) serviceSlot(slot[i]);

  // side effects deferred out of handlers (kept for clarity only — the
  // handlers already run in the loop context here)
  if (applyEffects) {
    uint8_t eff = applyEffects;
    applyEffects = 0;
    if (eff & EFF_PINS) settings.applyPins();
    if (eff & EFF_LEDS) ledsApply();
    if (eff & EFF_DRV) displayReinit();
    if (eff & EFF_FLIP) displayApplyFlip();
  }
  // signed diff: correct across millis() overflow (49 days)
  if (restartAt && (int32_t)(millis() - restartAt) >= 0) {
    restartAt = 0;
    otaRollbackConfirm();  // asked for over HTTP: a fresh image must not be rolled back
    sensorHistFlush();     // the chart must survive this reboot
    mqttFlushSave();       // ...and a value an HA slider set seconds ago
    delay(150);
    ESP.restart();
  }
}
