#pragma once
#include <Arduino.h>

// Release-check cache lifetime: the UI polls on every page load, GitHub's
// API is rate limited (60 req/h per IP without a token) - do not query more
// often than this.
#define CHECK_TTL_MS 600000UL

// Online update from the GitHub release feed (see .github/workflows/ci.yml).
// The firmware itself polls the repo, so the browser never talks to GitHub
// directly (no CORS worries) and the same code path works from the display.

struct OtaState {
  // release check (background task, cached ~10 min)
  bool checking = false;    // a check is in flight
  bool checked = false;     // a check has finished at least once
  bool netError = false;    // github unreachable / no releases / rate limited
  uint32_t checkedAt = 0;   // millis() of the last finished check
  String latest;            // tag without the leading 'v', e.g. "0.9.3"
  String url;               // direct download url of the firmware.bin asset

  // download + flash (background task)
  String stage = "idle";    // idle | download | done | error
  int progress = 0;         // 0..100 while downloading
  String error;             // last error text (stage == "error")
};

// The state lives behind a mutex: background tasks write it, web handlers
// read it from the loop context — a plain reference would let a reader
// observe a half-reassigned String (use-after-free). Always take a
// snapshot copy.
OtaState otaState();

// Atomic flag, set right before the download task is spawned and cleared at
// every task exit: /api/update (browser upload) must refuse a second
// writer even inside the gap before the task publishes stage="download"
// (Update.h itself is not thread safe).
bool otaDownloadActive();

// Kick off a background release check (no-op if one is already running).
void otaCheckAsync();

// Is `latest` newer than the compiled-in FW_VERSION? Semantic x.y.z compare.
bool otaNewerThan(const String &latest);

// Start downloading + flashing the cached release url in a background task.
// Returns false (and fills `err`) if it is already running or no url is known.
bool otaStart(String &err);

// ---- bootloader rollback -------------------------------------------------
// CONFIG_APP_ROLLBACK_ENABLE is on in this core, but the core stamps a freshly
// flashed image "valid" inside initArduino(), BEFORE setup() runs - so an
// image that crashloops is never rolled back and needs a USB reflash.
// ota.cpp takes that decision back: the image is confirmed only once it has
// lived long enough to be called alive.
//
// Feed from loop(). Until the running image is confirmed, ANY reset (crash,
// watchdog, brownout) makes the bootloader return to the previous slot.
void otaRollbackTick();
// Call before every INTENTIONAL restart (web reboot, button, serial): an
// unconfirmed image must not be rolled back because its owner rebooted it.
//
// Never call it once a newer image is STAGED (Update.end(true) has switched
// otadata to it): esp_ota_mark_app_valid_cancel_rollback() stamps the ACTIVE
// otadata entry, whatever it points to - there it would cancel the NEW
// image's rollback instead. rollbackConfirm() refuses that case itself.
void otaRollbackConfirm();
// True while the running image is still on probation (unconfirmed). The IDF
// refuses esp_ota_begin() - hence Update.begin() - from such an image
// (ESP_ERR_OTA_ROLLBACK_INVALID_STATE): the inactive slot must only be
// overwritten by an image that has proven it runs. Both update paths ask here
// FIRST, to say it in words (`inSec` = seconds left) instead of failing
// half-way into a download with a bare driver error.
bool otaOnProbation(uint32_t &inSec);
