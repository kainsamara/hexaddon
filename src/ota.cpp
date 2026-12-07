#include "ota.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <Update.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <atomic>
#include <esp_ota_ops.h>
#include <esp_partition.h>

#include "settings.h"  // FW_VERSION

// Release feed of this project (keep in sync with the git remote / CI).
// The tag is "v<FW_VERSION>" (see ci.yml), the asset "firmware.bin"
// is the OTA image (same file the web flasher uses).
#define GH_RELEASE_API "https://api.github.com/repos/kainsamara/hexaddon/releases/latest"
#define REBOOT_DELAY_MS 4000UL   // let the UI pick up the final status

static OtaState st;

// st is written by the background check/download tasks and read by async_tcp
// handlers: String assignment is a free+realloc, so every access pair must
// be serialized. Critical sections are a few String copies — microseconds.
static SemaphoreHandle_t stateMutex() {
  static SemaphoreHandle_t m = xSemaphoreCreateMutex();
  return m;
}
struct StateLock {
  StateLock() { xSemaphoreTake(stateMutex(), portMAX_DELAY); }
  ~StateLock() { xSemaphoreGive(stateMutex()); }
};

// set before the download task exists, cleared at every task exit — closes
// the "upload starts before the task manages to publish stage" window
static std::atomic<bool> dlActive{false};
bool otaDownloadActive() { return dlActive.load(std::memory_order_acquire); }

OtaState otaState() {
  StateLock lock;
  return st;  // copy while held: PODs + String refcounts/buffers are stable
}

// ---------------- version compare ----------------

static bool parseVer(const String &v, int out[3]) {
  return sscanf(v.c_str(), "%d.%d.%d", &out[0], &out[1], &out[2]) > 0;
}

bool otaNewerThan(const String &latest) {
  int la[3] = {0, 0, 0}, cu[3] = {0, 0, 0};
  parseVer(latest, la);
  parseVer(FW_VERSION, cu);
  for (int i = 0; i < 3; i++) {
    if (la[i] != cu[i]) return la[i] > cu[i];
  }
  return false;
}

// ---------------- bootloader rollback ------------------------------------

// how long an image must stay up before it is trusted: long enough to cover
// boot, Wi-Fi association, the first page load and the release check
#define ROLLBACK_CONFIRM_MS 60000UL

#ifdef CONFIG_APP_ROLLBACK_ENABLE
// Weak hooks of the core (esp32-hal-misc.c). Telling the core to verify
// "later" is what keeps initArduino() from marking the image valid before
// setup() has even run; the marking moves to otaRollbackTick() below.
extern "C" bool verifyRollbackLater() { return true; }
#endif

static void rollbackConfirm() {
#ifdef CONFIG_APP_ROLLBACK_ENABLE
  const esp_partition_t *running = esp_ota_get_running_partition();
  esp_ota_img_states_t state;
  if (esp_ota_get_state_partition(running, &state) != ESP_OK) return;
  if (state != ESP_OTA_IMG_PENDING_VERIFY) return;  // not a fresh OTA image
  // mark_app_valid() stamps the ACTIVE otadata entry, whatever image it
  // names. Once a newer image is staged (Update.end(true) switched otadata
  // to it) that entry is the NEW one, and a confirm here would cancel ITS
  // rollback instead of ours - so a staged newer image is left alone
  const esp_partition_t *boot = esp_ota_get_boot_partition();
  if (!boot || boot->address != running->address) return;
  if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK)
    Serial.println("[ota] image confirmed, rollback cancelled");
#endif
}

void otaRollbackTick() {
#ifdef CONFIG_APP_ROLLBACK_ENABLE
  // one lookup, once: the state lives in the otadata flash copy
  static bool done = false;
  if (done || millis() < ROLLBACK_CONFIRM_MS) return;
  done = true;
  rollbackConfirm();
#endif
}

void otaRollbackConfirm() { rollbackConfirm(); }

bool otaOnProbation(uint32_t &inSec) {
  inSec = 0;
#ifdef CONFIG_APP_ROLLBACK_ENABLE
  esp_ota_img_states_t state;
  if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) != ESP_OK) return false;
  if (state != ESP_OTA_IMG_PENDING_VERIFY) return false;
  const uint32_t up = millis();
  if (up >= ROLLBACK_CONFIRM_MS) {  // the window is over, the tick just has not run yet
    rollbackConfirm();
    return false;
  }
  inSec = (ROLLBACK_CONFIRM_MS - up + 999) / 1000;  // rounded up: never "retry in 0 s"
  return true;
#else
  return false;
#endif
}

// ---------------- release check (background) ----------------
// GitHub API answers with transfer-encoding: chunked, which HTTPClient cannot
// decode on a raw stream — useHTTP10() forces a plain body instead.
// TLS without a pinned CA (setInsecure): the downloaded image is verified by
// the bootloader's SHA-256 anyway, so a broken download can never boot.

static void checkTask(void *) {
  // build the payload in locals, publish in one shot at the end — a reader
  // in the web handler must never observe a half-written String
  String latest, url;
  bool ok = false;
  WiFiClientSecure cl;
  cl.setInsecure();
  HTTPClient http;
  if (http.begin(cl, GH_RELEASE_API)) {
    http.useHTTP10(true);
    http.setTimeout(12000);
    http.addHeader("Accept", "application/vnd.github+json");
    int code = http.GET();
    if (code == 200) {
      JsonDocument d;
      if (!deserializeJson(d, http.getString())) {
        String tag = d["tag_name"] | "";
        if (tag.length()) {
          if (tag[0] == 'v' || tag[0] == 'V') tag.remove(0, 1);
          for (JsonVariant a : d["assets"].as<JsonArray>()) {
            if (String(a["name"] | "") == "firmware.bin") {
              url = a["browser_download_url"] | "";
              break;
            }
          }
          if (url.length()) {
            latest = tag;
            ok = true;
          }
        }
      }
    } else {
      Serial.printf("[ota] github api http %d\n", code);
    }
    http.end();
  }
  if (ok) {
    StateLock lock;
    st.latest = latest;
    st.url = url;
    st.netError = false;
  } else {
    StateLock lock;
    st.netError = true;
  }
  {
    StateLock lock;
    st.checked = true;
    st.checkedAt = millis();
    st.checking = false;
  }
  vTaskDelete(NULL);
}

void otaCheckAsync() {
  bool already = false;
  {
    StateLock lock;
    already = st.checking;
    st.checking = true;
  }
  if (already) return;
  if (xTaskCreate(checkTask, "otaChk", 16384, nullptr, 5, nullptr) != pdPASS) {
    StateLock lock;
    st.checking = false;
  }
}

// ---------------- download + flash (background) ----------------

static void otaFail(const char *what) {
  {
    StateLock lock;
    st.stage = "error";
    st.error = what;
  }
  dlActive.store(false, std::memory_order_release);
  if (Update.isRunning()) Update.end(false);
  Serial.printf("[ota] %s\n", what);
}

static void downloadTask(void *) {
  String url;
  {
    StateLock lock;
    url = st.url;
    st.progress = 0;
    st.stage = "download";
  }

  WiFiClientSecure cl;
  cl.setInsecure();
  cl.setTimeout(15);  // seconds, WiFiClient API
  HTTPClient http;
  if (!http.begin(cl, url)) {
    otaFail("cannot start download");
    vTaskDelete(NULL);
    return;
  }
  http.useHTTP10(true);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setTimeout(20000);

  int code = http.GET();
  if (code != 200) {
    otaFail("github returned an error");
    http.end();
    vTaskDelete(NULL);
    return;
  }

  int total = http.getSize();  // -1 if unknown; github always sends it
  if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
    otaFail(Update.errorString());
    http.end();
    vTaskDelete(NULL);
    return;
  }

  WiFiClient *s = http.getStreamPtr();
  uint8_t buf[2048];
  uint32_t written = 0, idle = 0;
  while (http.connected() && (total < 0 || written < (uint32_t)total)) {
    int avail = s->available();
    if (avail <= 0) {
      if (++idle > 15000) {  // ~15 s without data
        otaFail("download stalled");
        http.end();
        vTaskDelete(NULL);
        return;
      }
      delay(1);
      continue;
    }
    idle = 0;
    int n = s->readBytes(buf, (size_t)avail < sizeof(buf) ? (size_t)avail : sizeof(buf));
    if (n <= 0) break;
    if (Update.write(buf, n) != n) {
      otaFail(Update.errorString());
      http.end();
      vTaskDelete(NULL);
      return;
    }
    written += n;
    if (total > 0) {
      // same discipline as every other st access: the web handler reads
      // this under StateLock from the loop context
      StateLock lock;
      st.progress = (int)(written * 100 / (uint32_t)total);
    }
  }
  http.end();

  if ((total > 0 && written != (uint32_t)total) || !Update.end(true)) {
    otaFail(written != (uint32_t)total && total > 0 ? "short download"
                                                    : Update.errorString());
    vTaskDelete(NULL);
    return;
  }

  Serial.printf("[ota] github download ok: %u bytes, rebooting\n",
                (unsigned)written);
  {
    StateLock lock;
    st.progress = 100;
    st.stage = "done";
  }
  // give the UI a moment to fetch the final status, then swap slots
  uint32_t t0 = millis();
  while (millis() - t0 < REBOOT_DELAY_MS) delay(100);
  dlActive.store(false, std::memory_order_release);
  ESP.restart();
}

bool otaStart(String &err) {
  // "download" = in flight, "done" = flashed, reboot pending in a few
  // seconds — both must refuse a second task
  {
    StateLock lock;
    if (st.stage == "download" || st.stage == "done") {
      err = "update is already running";
      return false;
    }
  }
  if (otaDownloadActive()) {
    err = "update is starting";
    return false;
  }
  if (Update.isRunning()) {  // a /api/update upload is in flight
    err = "firmware upload in progress";
    return false;
  }
  {
    StateLock lock;
    if (!st.checked || !st.url.length()) {
      err = "no update info, run a check first";
      return false;
    }
  }
  // a fresh image is on probation: refuse here, in words - the alternative is
  // the IDF refusing Update.begin() half-way into the GitHub download
  uint32_t left;
  if (otaOnProbation(left)) {
    err = String(F("the device is still verifying the current firmware, retry in ")) + (unsigned)left + F(" s");
    return false;
  }
  // reserve Update.h before the task exists: a browser upload starting in
  // this gap would write to the same slot from another context
  dlActive.store(true, std::memory_order_release);
  if (xTaskCreate(downloadTask, "otaDl", 16384, nullptr, 5, nullptr) != pdPASS) {
    dlActive.store(false, std::memory_order_release);
    err = "cannot start task";
    return false;
  }
  return true;
}
