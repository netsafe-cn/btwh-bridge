#include "net/ota.h"

#include <mbedtls/sha256.h>

#include "net/boot_guard.h"

#include <Arduino.h>
#include <HTTPClient.h>
#include <Update.h>
#include <esp_ota_ops.h>
#include <esp_task_wdt.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <ctype.h>
#include <string.h>

namespace net {
namespace ota {

// 2 KB at a time: big enough to keep the TCP window busy, small enough to yield between
// writes so WiFi/stack housekeeping keeps running during the transfer.
constexpr size_t   kChunk       = 2048;
// Whole-transfer budget. A 2 MB image over a weak 2.4 GHz link is tens of seconds; this
// ceiling exists so a server that stalls mid-stream cannot wedge the board forever - the
// MQTT loop is not running while install() blocks.
constexpr uint32_t kBudgetMs    = 120000;
// Gap between progress lines; one line per chunk would drown the log, and the download
// speed is a per-second number, not a per-chunk one.
constexpr uint32_t kReportMs    = 2000;

// The URL arrives over MQTT, and anything on the LAN can publish to that broker. Without a host
// check, "ota install" is a remote code execution primitive: point it at any server and the board
// flashes whatever comes back. Only the release hosts this project actually publishes to are
// accepted, and the check runs before a socket is opened.
// Set from the serial console; empty means the built-in list is the whole list.
static char gExtraHost[40] = "";

void setExtraHost(const char* host) {
  const char* v = host ? host : "";
  strncpy(gExtraHost, v, sizeof(gExtraHost) - 1);
  gExtraHost[sizeof(gExtraHost) - 1] = 0;
}

const char* extraHost() { return gExtraHost; }

static bool equalsNoCase(const char* a, const char* b) {
  while (*a && *b && tolower((unsigned char)*a) == tolower((unsigned char)*b)) { a++; b++; }
  return *a == 0 && *b == 0;
}

static bool allowedHost(const char* host) {
  static const char* kAllowed[] = {
    "raw.githubusercontent.com",
    "objects.githubusercontent.com",
    "github.com",
    "codeload.github.com",
  };
  if (gExtraHost[0] && equalsNoCase(host, gExtraHost)) return true;
  for (size_t i = 0; i < sizeof(kAllowed) / sizeof(kAllowed[0]); i++) {
    if (equalsNoCase(kAllowed[i], host)) return true;
  }
  return false;
}

bool install(const char* host, uint16_t port, const char* path, bool tls,
             const char* expectedSha256) {
  if (!host || !host[0] || !path || !path[0]) return false;
  if (!allowedHost(host)) {
    Serial.printf("[OTA] x refused host '%s': not a release host\n", host);
    return false;
  }

  if (tls) {
    // Measured on this board on 2026-11-29: accepting an https command panics immediately
    // ("Guru Meditation Error: Core 1, Unhandled debug exception", backtrace through the TLS
    // client) and the board restarts. It recovers - the running image is untouched - but a
    // remote command must never be able to put a device into that loop, especially one whose
    // owner is not at home. The parser stays https-aware so the log says exactly this, instead
    // of "ignored".
    Serial.println("[OTA] x https is disabled in this build: the TLS client panics on this core "
                   "(docs/OTA.md \u00a711). Use the http mirror over the LAN.");
    return false;
  }

  char url[128];
  snprintf(url, sizeof(url), "%s://%s:%u%s", tls ? "https" : "http", host, (unsigned)port, path);

  HTTPClient http;
  WiFiClientSecure secure;
  // Certificate validation is deliberately not attempted (setInsecure) and the reason is not
  // convenience: this device has no owner present to refresh a pinned root when it expires, and
  // what actually makes the image trustworthy is the SHA-256 checked below. TLS here buys
  // reachability - the release lives on a host that serves nothing but https - not authenticity.
  if (tls) {
    secure.setInsecure();
    secure.setHandshakeTimeout(30);
  }
  // 15 s connect/headers: the URL came over MQTT, so a reachable server is the common
  // case and an unreachable one should fail fast enough to stay inside one backoff slot.
  http.setTimeout(15000);
  // GitHub answers a release asset with a redirect to a signed URL on another host; without
  // this the flasher sees a 302 and refuses it as "not 200".
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  const bool begun = tls ? http.begin(secure, host, port, path) : http.begin(url);
  if (!begun) {
    Serial.printf("[OTA] x refused URL locally: %s\n", url);
    return false;
  }

  const int code = http.GET();
  Serial.printf("[OTA] GET %s -> HTTP %d\n", url, code);
  if (code != 200) {
    // 204/206 are refused on purpose: anything but a plain full-body 200 is not an image
    // this flasher agreed to write.
    http.end();
    return false;
  }

  const int len = http.getSize();          // -1 = server did not send Content-Length
  Serial.printf("[OTA] image %s (%d bytes reported)\n", len < 0 ? "of unknown size" : "", len);
  if (len == 0) {
    http.end();
    return false;
  }
  // UPDATE_SIZE_UNKNOWN makes Update size the write against the free space of the slot;
  // with a known length, Update uses it as an exact expectation and refuses a short image.
  if (!Update.begin(len > 0 ? (size_t)len : UPDATE_SIZE_UNKNOWN)) {
    Serial.printf("[OTA] x Update.begin failed (%s)\n", Update.errorString());
    http.end();
    return false;
  }

  // Content verification. The allowlist decides where the image comes from; this decides
  // whether it is the image that was published. Both matter: a release host can serve the wrong
  // file, and the URL arrives over a broker that is only as trustworthy as its password.
  const bool verify = expectedSha256 && expectedSha256[0];
  mbedtls_sha256_context sha;
  if (verify) {
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);           // 0 = SHA-256, not SHA-224
  }

  WiFiClient* stream = http.getStreamPtr();
  if (!stream) {
    Serial.println("[OTA] x no stream to read");
    Update.abort();
    http.end();
    return false;
  }

  uint8_t  buf[kChunk];
  size_t   written      = 0;
  uint32_t t0           = millis();
  uint32_t lastReportMs = 0;

  while (http.connected() && (len < 0 || (int)written < len)) {
    // The task watchdog is armed for this loop task and install() owns it for the whole
    // transfer, so a download slower than the watchdog period panics the board mid-write
    // instead of ending at the budget below: the two timers are the same length and the panic
    // wins the race. Measured on this project's link a 1.4 MB image can take 90 s, close enough
    // that a bad minute on WiFi tips it over. Feeding here leaves the budget as the only thing
    // that can stop a transfer - a clean abort with the running image untouched.
    esp_task_wdt_reset();
    if (millis() - t0 > kBudgetMs) {
      Serial.printf("[OTA] x exceeded %lu ms budget at %u bytes\n",
                    (unsigned long)kBudgetMs, (unsigned)written);
      Update.abort();
      http.end();
      return false;
    }

    // available() returning 0 with the connection still up means "wait for the next TCP
    // segment", not "done" - a small poll delay keeps this from spinning at loop speed.
    const int avail = stream->available();
    if (avail <= 0) {
      delay(10);
      continue;
    }
    const size_t want = (size_t)avail < sizeof(buf) ? (size_t)avail : sizeof(buf);
    const size_t n    = stream->readBytes(buf, want);
    if (n == 0) {
      // readBytes returning 0 on a connected stream with data announced is a transport
      // error as far as this flasher is concerned; Update stays the judge of whether the
      // bytes so far already make a complete image.
      break;
    }
    if (verify) mbedtls_sha256_update(&sha, buf, n);
    if (Update.write(buf, n) != n) {
      Serial.printf("[OTA] x flash write failed at %u bytes (%s)\n",
                    (unsigned)written, Update.errorString());
      Update.abort();
      http.end();
      return false;
    }
    written += n;

    if (millis() - lastReportMs > kReportMs) {
      lastReportMs = millis();
      const uint32_t rate = written / ((millis() - t0) / 1000 + 1);
      if (len < 0) {
        Serial.printf("[OTA]   %u bytes so far (%lu B/s)\n",
                      (unsigned)written, (unsigned long)rate);
      } else {
        Serial.printf("[OTA]   %u / %d bytes (%lu B/s)\n",
                      (unsigned)written, len, (unsigned long)rate);
      }
    }
  }

  if (len > 0 && (int)written != len) {
    Serial.printf("[OTA] x short image: %u of %d bytes\n", (unsigned)written, len);
    Update.abort();
    http.end();
    return false;
  }

  if (verify) {
    uint8_t digest[32];
    char    got[65];
    mbedtls_sha256_finish(&sha, digest);
    mbedtls_sha256_free(&sha);
    for (int i = 0; i < 32; i++) snprintf(got + i * 2, 3, "%02x", digest[i]);
    if (strcmp(got, expectedSha256) != 0) {
      // Abort, do not proceed: the running image is untouched and the next boot still goes to
      // the slot that is known to work.
      Serial.printf("[OTA] x sha256 mismatch\n        expected %s\n        got      %s\n",
                    expectedSha256, got);
      Update.abort();
      http.end();
      return false;
    }
    Serial.printf("[OTA] + sha256 verified %s\n", got);
  } else {
    Serial.println("[OTA] ! installing without a content hash - the image is whatever the URL "
                   "served");
  }

  // end(true): validate (checksum) and mark the slot bootable. A failure here leaves the
  // running firmware fully in charge - the next boot goes to the old partition.
  if (!Update.end(true)) {
    Serial.printf("[OTA] x image failed validation (%s)\n", Update.errorString());
    Update.abort();
    http.end();
    return false;
  }

  http.end();
  Serial.printf("[OTA] + %u bytes written and validated in %lu ms, ready to reboot\n",
                (unsigned)written, (unsigned long)(millis() - t0));
  // Armed here rather than by the caller: the whole point is that it must not be forgotten, and
  // this is the only place that knows a swap just happened.
  bootguard::armBeforeReboot();
  return true;
}

const char* runningSlot() {
  const esp_partition_t* p = esp_ota_get_running_partition();
  return p ? p->label : "?";
}

const char* runningState() {
  const esp_partition_t* p = esp_ota_get_running_partition();
  if (!p) return "?";
  esp_ota_img_states_t st;
  // ESP_ERR_NOT_SUPPORTED means rollback was compiled out; then no state is tracked at all and
  // every image is implicitly valid, so say so rather than inventing a label.
  if (esp_ota_get_state_partition(p, &st) != ESP_OK) return "valid";
  switch (st) {
    case ESP_OTA_IMG_NEW:            return "new";
    case ESP_OTA_IMG_PENDING_VERIFY: return "pending";
    case ESP_OTA_IMG_VALID:          return "valid";
    case ESP_OTA_IMG_INVALID:        return "invalid";
    case ESP_OTA_IMG_ABORTED:        return "aborted";
    default:                         return "direct";   // no otadata entry: flashed over USB
  }
}

bool confirmBoot() {
  const esp_partition_t* p = esp_ota_get_running_partition();
  if (!p) return false;
  esp_ota_img_states_t st;
  if (esp_ota_get_state_partition(p, &st) != ESP_OK) return false;
  if (st != ESP_OTA_IMG_PENDING_VERIFY) return false;
  const esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
  if (err != ESP_OK) {
    Serial.printf("[OTA] x could not confirm this image (%d); it rolls back on the next reset\n",
                  (int)err);
    return false;
  }
  return true;
}

}  // namespace ota
}  // namespace net
