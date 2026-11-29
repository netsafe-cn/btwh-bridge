#include "net/mqtt_client.h"

#include <Arduino.h>
#include <WiFi.h>
#include <esp_system.h>
#include <stdio.h>
#include <string.h>

#include "net/boot_guard.h"
#include "net/discover.h"        // mDNS: setHostname, broker discovery
#include "net/discovery.h"
#include "net/mqtt_contract.h"
#include "net/mqtt_rules.h"
#include "net/mqtt_wire.h"
#include "net/ota.h"
#include "net/station.h"

namespace net {
namespace {

namespace wire = mqtt;

// Transaction buffer. The largest thing ever built is a discovery payload plus its topic and
// the fixed header: the water_heater entry, after the second availability topic, the origin
// block and the device versions, measures 1082 bytes of payload for an 11-character device id,
// and its topic adds 58 more - 1143 in total, which is why this is 1280 and not 1152. A
// payload that does not fit is skipped in silence (see publishDiscovery), so check 7 of the
// discovery self test builds the real packet rather than only expanding the payload.
constexpr size_t kTxCap = 1280;

enum Link : uint8_t {
  kOff = 0,        // no broker configured
  kIdle,           // waiting for the backoff timer
  kWaitConnack,    // TCP up, CONNECT sent, CONNACK outstanding
  kUp,             // published, subscribed, running
};

WiFiClient gSock;

char     gHost[64];
uint16_t gPort = 1883;
char     gDeviceId[20];        // btwh_<last6>
char     gUser[33];
char     gPass[65];

MqttInfo   gInfo{"-", "unpaired", "", 0};   // hw filled from ESP.getChipModel() at boot
SetpointFn gOnSetpoint = nullptr;
CommandFn  gOnCommand  = nullptr;
void*      gHookCtx    = nullptr;

Link     gState       = kOff;
uint32_t gLastAttempt = 0;
uint32_t gBackoffMs   = 2000;
uint32_t gLastPing    = 0;
uint32_t gLastPublish = 0;
uint32_t gLastAttrs   = 0;
uint32_t gLastRx      = 0;
uint16_t gPacketId    = 1;
bool     gWantPublish = false;
// Copy, not a pointer: the reason is often a caller's stack buffer ("broker refused: ..."),
// and `status` reads this minutes later.
char     gWhy[64] = "not started";
// When the broker link last dropped, epoch seconds; 0 = never since boot. Published in the
// attributes payload so a remote user can see a flapping link while it happens to be up.
int64_t  gLastDropAt = 0;
// The retained manifest (update/latest + update/url), re-delivered by the broker on every
// subscribe. RAM only: losing it across a reboot costs one retained replay, which is the
// whole point of publishing the manifest retained. Empty latest means no manifest seen and
// the update entity honestly reports 'unknown' for latest_version.
char     gLatestVersion[32] = "";
char     gManifestUrl[128]  = "";

// Freshness of the heater data, kept separate from the broker link for the same reason the
// contract keeps two topics: "this process is running" and "these numbers are current" are
// different claims, and the interesting failure is the one where the first is true and the
// second is not. `fresh` is what loop() currently believes (it can change while MQTT is
// down); `reported` is what the broker already has, so a reconnect republishes instead of
// trusting the retained value.
bool   gLinkFresh    = false;
int8_t gLinkReported = -1;   // -1 = not published on this connection, 0 = offline, 1 = online

// A device id whose retained documents are being deleted. The first pass runs on the live
// socket, but the socket is then closed without a DISCONNECT, so the broker fires this
// connection's last will - `availability = offline`, retained, on the OLD id's topic tree -
// after the deletion has already gone out. The name is kept until a new session exists, which
// is the first moment the will is provably behind us, and the deletion runs once more.
char gForgetId[20] = {0};
bool gForgetPending = false;

uint8_t gTx[kTxCap];
uint8_t gRx[wire::kMaxPacket];
size_t  gRxLen = 0;
// Bytes still to be thrown away from a packet the buffer cannot hold. MQTT puts no upper bound on
// packet size, so this is a normal condition, not an error: the stream stays in sync as long as
// the body is consumed. Measured 2026-11-14 - a broker delivering a 1083-byte retained document
// (on a topic this client never subscribed to, which is that broker's own bug) turned one
// oversize packet into a reconnect loop that never recovered.
size_t  gSkipBytes = 0;

// ---------------------------------------------------------------- helpers

void makeTopic(char* out, size_t cap, const char* suffix) {
  snprintf(out, cap, "%s/%s/%s", contract::kBaseTopic, gDeviceId, suffix);
}

// Publishes on a topic given in full rather than as a suffix of this device's tree: the only
// caller is mqttForgetDevice(), which writes into a topic tree that belongs to a device id we
// no longer are.
bool publishRaw(const char* topic, const void* payload, size_t len, bool retain) {
  const size_t n = wire::buildPublish(gTx, sizeof(gTx), topic, payload, len, retain);
  if (!n) {
    Serial.printf("[MQTT] x %s does not fit in one packet\n", topic);
    return false;
  }
  return gSock.write(gTx, n) == n;
}

// Deletes every retained document a device id left at the broker. Two kinds outlive the id that
// wrote them: the discovery configs (they are what makes a consumer create the device) and the
// retained availability / link / OTA state (they keep a dead device looking alive). An empty
// retained payload is how MQTT says "delete this topic".
size_t clearRetained(const char* deviceId) {
  size_t cleared = 0;
  char topic[120];
  for (size_t i = 0; i < discovery::entityCount(); i++) {
    if (!discovery::expand(discovery::entityTopic(i), deviceId, nullptr, topic, sizeof(topic))) continue;
    if (publishRaw(topic, "", 0, true)) cleared++;
  }
  static const char* const kRetained[] = {"availability", "link", "update/state"};
  for (size_t i = 0; i < sizeof(kRetained) / sizeof(kRetained[0]); i++) {
    snprintf(topic, sizeof(topic), "%s/%s/%s", contract::kBaseTopic, deviceId, kRetained[i]);
    if (publishRaw(topic, "", 0, true)) cleared++;
  }
  return cleared;
}

bool publish(const char* suffix, const void* payload, size_t len, bool retain) {
  char topic[80];
  makeTopic(topic, sizeof(topic), suffix);
  const size_t n = wire::buildPublish(gTx, sizeof(gTx), topic, payload, len, retain);
  if (!n) {
    Serial.printf("[MQTT] x payload for %s does not fit (%u bytes)\n", suffix, (unsigned)len);
    return false;
  }
  return gSock.write(gTx, n) == n;
}

void publishText(const char* suffix, const char* text, bool retain) {
  publish(suffix, text, strlen(text), retain);
}

// Force the retained freshness marker out. Called on every connect: a consumer that restarts
// while the bridge is up but deaf must not have to wait 90 s to find out.
void publishLink() {
  const char* text = gLinkFresh ? "online" : "offline";
  if (!publish("link", text, strlen(text), true)) return;
  gLinkReported = gLinkFresh ? 1 : 0;
}


void publishAttributes() {
  // Live-only, like state: uptime and RSSI are readings, and a retained reading outlives the
  // bridge that took it. Nothing is lost by dropping the flag - this runs on every connect and
  // on the 60 s heartbeat, so a consumer that restarts is at most a minute behind.
  // The reasons are this file's own literals (no quotes or backslashes), so the JSON needs
  // no escaping; if a reason ever grows punctuation, quote it at the drop() call site.
  //
  // rssi and last_disconnect_at are null when unknown, never 0. A real RSSI is negative and
  // 0 means "never dropped", so both zeros would be numbers nobody measured - the same lie
  // ADR-014/015 removed from the readings. Home Assistant renders JSON null as unknown, and
  // the contract (spec attributes_fields, nullable) says so.
  char rssi[8];
  if (gInfo.rssi) snprintf(rssi, sizeof(rssi), "%d", gInfo.rssi);
  else snprintf(rssi, sizeof(rssi), "null");
  char dropAt[24];
  if (gLastDropAt) snprintf(dropAt, sizeof(dropAt), "%lld", (long long)gLastDropAt);
  else snprintf(dropAt, sizeof(dropAt), "null");
  // null until the first sample, for the same reason rssi is: 0 would be a number nobody
  // measured, and "0 bytes free" reads like an emergency rather than "not taken yet".
  char heapField[12];
  if (gInfo.minFreeHeap) snprintf(heapField, sizeof(heapField), "%lu", (unsigned long)gInfo.minFreeHeap);
  else snprintf(heapField, sizeof(heapField), "null");

  char json[500];
  snprintf(json, sizeof(json),
           "{\"fw\":\"%s\",\"hw\":\"%s\",\"heater\":\"%s\",\"pair_state\":\"%s\","
           "\"uptime\":%lu,\"rssi\":%s,\"last_disconnect\":\"%s\",\"last_disconnect_at\":%s,"
           "\"boot_reason\":\"%s\",\"min_free_heap\":%s,\"ip\":\"%s\"}",
           kFirmwareVersion, gInfo.hardware ? gInfo.hardware : "unknown",
           gInfo.heater ? gInfo.heater : "-", gInfo.pairState ? gInfo.pairState : "unpaired",
           (unsigned long)(millis() / 1000), rssi, gWhy, dropAt, bootReason(),
           heapField, gInfo.ip ? gInfo.ip : "");
  publishText("attributes", json, false);
}

void publishUpdateState() {
  // The update entity's state: installed comes from this binary, latest from the manifest.
  // latest_version is omitted until a manifest has been seen - Home Assistant then shows
  // 'unknown' instead of a fake 'up to date'. Version strings are this file's literals and
  // rules-validated manifest bytes (printable, no quotes), so no JSON escaping is needed.
  if (gLatestVersion[0]) {
    char json[112];
    snprintf(json, sizeof(json),
             "{\"installed_version\":\"%s\",\"latest_version\":\"%s\"}",
             kFirmwareVersion, gLatestVersion);
    publishText("update/state", json, true);
  } else {
    char json[48];
    snprintf(json, sizeof(json), "{\"installed_version\":\"%s\"}", kFirmwareVersion);
    publishText("update/state", json, true);
  }
}

// Discovery is retained and idempotent, so it is republished on every connect: that also
// repairs an entity deleted from Home Assistant without touching the bridge.
void publishDiscovery() {
  static char topic[96];
  static char payload[1280];
  // configuration_url carries the live address: the board is on DHCP, so a name would not
  // resolve on Windows and a build-time address would be wrong by the time it is read.
  static char ipBuf[16];
  snprintf(ipBuf, sizeof(ipBuf), "%s", WiFi.localIP().toString().c_str());
  size_t sent = 0;
  for (size_t i = 0; i < discovery::entityCount(); i++) {
    if (!discovery::expand(discovery::entityTopic(i), gDeviceId, nullptr, topic, sizeof(topic))) continue;
    if (!discovery::expand(discovery::entityPayload(i), gDeviceId, ipBuf, payload, sizeof(payload))) continue;
    const size_t n = wire::buildPublish(gTx, sizeof(gTx), topic, payload, strlen(payload), true);
    if (n && gSock.write(gTx, n) == n) sent++;
  }
  if (sent != discovery::entityCount()) {
    Serial.printf("[MQTT] x discovery: only %u of %u published (entity outgrew the packet)\n",
                  (unsigned)sent, (unsigned)discovery::entityCount());
    return;
  }
  Serial.printf("[MQTT] discovery: %u of %u entities published\n",
                (unsigned)sent, (unsigned)discovery::entityCount());
}

bool subscribeFilter(const char* filter) {
  const size_t n = wire::buildSubscribe(gTx, sizeof(gTx), gPacketId++, filter, 0);
  if (!n) return false;
  return gSock.write(gTx, n) == n;
}

bool subscribe(const char* suffix) {
  char filter[80];
  makeTopic(filter, sizeof(filter), suffix);
  return subscribeFilter(filter);
}

void onConnected() {
  gState       = kUp;
  gBackoffMs   = 2000;          // a good session resets the schedule
  gLastPing    = millis();
  gLastRx      = millis();
  gLastAttrs   = millis();      // the connect just published them
  gWantPublish = true;

  publishText("availability", "online", true);
  publishLink();
  publishAttributes();
  publishUpdateState();
  // Before the new id's discovery goes out, finish deleting the one we left. Only now is the
  // old connection's last will accounted for: the broker publishes it when it notices the old
  // socket died, which happened before this CONNACK. Without this second pass the old id keeps
  // a retained `availability = offline` and Home Assistant shows the ghost beside the real
  // device (measured 2026-11-14: 25 documents cleared, 1 came back).
  if (gForgetPending) {
    const size_t again = clearRetained(gForgetId);
    gForgetPending = false;
    Serial.printf("[MQTT] cleared %u of the %s documents again (the will had restored availability)\n",
                  (unsigned)again, gForgetId);
  }
  publishDiscovery();
  subscribe("set/temperature");
  subscribe("cmd");
  subscribe("ota");
  subscribe("update/latest");
  subscribe("update/url");
  // The only subscription outside this device's own tree: Home Assistant announces itself
  // there when it starts, and that announcement is what repairs a restarted consumer. See
  // handleHaStatus.
  subscribeFilter(contract::kHaStatusTopic);

  // The bootloader rolls back an unconfirmed image at the next reset. A CONNACK is the first
  // moment this firmware has shown it can do its actual job - config read, WiFi joined, MQTT
  // handshake accepted, subscriptions placed - and it deliberately does not wait for the heater,
  // which can stay asleep for hours and would roll back a perfectly good image.
  // A CONNACK is the health signal the boot guard waits for: whatever else is wrong, an image
  // that cannot reach the broker cannot do this job.
  bootguard::markHealthy();

  static bool sBootConfirmed = false;
  if (!sBootConfirmed && ota::confirmBoot()) {
    sBootConfirmed = true;
    Serial.println("[OTA] + this image confirmed; a reset from here keeps it");
  }

  Serial.printf("[MQTT] + connected to %s:%u as %s\n", gHost, (unsigned)gPort, gDeviceId);
}

// Drops the socket and schedules the next attempt. `why` is printed once; the backoff doubles
// up to a minute, which is what keeps a wrong password from hammering the broker.
void drop(const char* why) {
  strncpy(gWhy, why ? why : "", sizeof(gWhy) - 1);
  gWhy[sizeof(gWhy) - 1] = 0;
  gLastDropAt = nowEpoch();
  if (gState == kUp && gSock.connected()) {
    publishText("availability", "offline", true);   // explicit goodbye; the will covers crashes
    const size_t n = wire::buildDisconnect(gTx, sizeof(gTx));
    if (n) gSock.write(gTx, n);
  }
  gSock.stop();
  gRxLen       = 0;
  gSkipBytes   = 0;
  gState       = kIdle;
  // The freshness marker stays retained at the broker while we are away - availability goes
  // offline, and the entities that combine both signals are already unavailable. Forgetting
  // that we published it makes onConnected republish, so a consumer never acts on a value
  // from a previous connection.
  gLinkReported = -1;
  gLastAttempt = millis();
  gBackoffMs   = rules::nextBackoffMs(gBackoffMs);
  Serial.printf("[MQTT] x %s (retry in %lus)\n", why, (unsigned long)(gBackoffMs / 1000));
}

void beginConnect() {
  gLastAttempt = millis();
  gSock.stop();
  gRxLen = 0;
  gSkipBytes = 0;

  if (!gSock.connect(gHost, gPort, 3000)) {
    strncpy(gWhy, "tcp connect failed", sizeof(gWhy) - 1);
    gWhy[sizeof(gWhy) - 1] = 0;
    gLastDropAt = nowEpoch();
    gState = kIdle;
    gBackoffMs = rules::nextBackoffMs(gBackoffMs);
    Serial.printf("[MQTT] x %s:%u unreachable (retry in %lus)\n",
                  gHost, (unsigned)gPort, (unsigned long)(gBackoffMs / 1000));
    return;
  }

  char willTopic[80];
  makeTopic(willTopic, sizeof(willTopic), "availability");

  wire::ConnectOpts o{};
  o.clientId     = gDeviceId;
  o.willTopic    = willTopic;
  o.willMessage  = "offline";
  o.username     = gUser[0] ? gUser : nullptr;
  o.password     = gPass[0] ? gPass : nullptr;
  o.keepAliveSec = 60;
  o.cleanSession = true;

  const size_t n = wire::buildConnect(gTx, sizeof(gTx), o);
  if (!n) { drop("connect packet does not fit"); return; }
  if (gSock.write(gTx, n) != n) { drop("connect write failed"); return; }

  gState = kWaitConnack;
  Serial.printf("[MQTT] connecting to %s:%u ...\n", gHost, (unsigned)gPort);
}

// ---------------------------------------------------------------- inbound

void handleSetpoint(const wire::PublishInfo& in) {
  char text[12];
  const size_t n = in.payloadLen < sizeof(text) - 1 ? in.payloadLen : sizeof(text) - 1;
  memcpy(text, in.payload, n);
  text[n] = 0;

  int celsius = 0;
  const rules::Setpoint r = rules::parseSetpoint(text, &celsius);
  if (r != rules::Setpoint::kOk) {
    // The reason is printed with the raw text on purpose: the categories are for the code,
    // the log is for the human who typed the command (or the automation that built it).
    const char* why = r == rules::Setpoint::kNotANumber ? "not a number"
                    : r == rules::Setpoint::kNotWhole   ? "fractional degrees"
                                                        : "out of range";
    Serial.printf("[MQTT] setpoint ignored: [%s] (%s; whole degrees %d..%d)\n",
                  text, why, contract::kSetpointMin, contract::kSetpointMax);
    return;
  }
  Serial.printf("[MQTT] setpoint -> %d C\n", celsius);
  if (gOnSetpoint) gOnSetpoint(gHookCtx, celsius);
}

void handleCommand(const wire::PublishInfo& in) {
  char text[48];
  const size_t n = in.payloadLen < sizeof(text) - 1 ? in.payloadLen : sizeof(text) - 1;
  memcpy(text, in.payload, n);
  text[n] = 0;

  const char* verb = rules::commandVerb(text);
  if (!verb) {
    Serial.printf("[MQTT] command ignored: [%s]\n", text);
    return;
  }
  Serial.printf("[MQTT] command: %s\n", verb);
  if (strcmp(verb, "refresh") == 0) gWantPublish = true;
  if (gOnCommand) gOnCommand(gHookCtx, verb);
}

void handleOta(const wire::PublishInfo& in) {
  // Big enough for the longest command the grammar allows: an https release URL plus
  // " sha256=<64 hex>" is 145 characters. This was 128 until 1.2.1, which silently truncated a
  // GitHub release URL and then failed to parse it - an update that looked published and was
  // ignored. Truncating a command is never right; refusing it at least says so.
  char text[192];
  if (in.payloadLen >= sizeof(text)) {
    Serial.printf("[MQTT] x ota payload too long (%u bytes, limit %u) - ignored\n",
                  (unsigned)in.payloadLen, (unsigned)(sizeof(text) - 1));
    return;
  }
  memcpy(text, in.payload, in.payloadLen);
  text[in.payloadLen] = 0;

  // Home Assistant's update entity sends the payload_install word ("install"); the bench
  // tool sends a full URL. One topic, two verbs, one flasher.
  char     host[32];
  uint16_t port = 0;
  char     path[64];
  char     hash[65];
  bool     tls = false;
  rules::OtaSource sources[rules::kMaxOtaSources];
  size_t   sourceCount = 0;
  hash[0] = 0;
  if (strcmp(text, "install") == 0) {
    if (!gManifestUrl[0]) {
      Serial.println("[MQTT] ota install refused: no manifest URL seen on update/url");
      return;
    }
    Serial.println("[MQTT] ota: install (URL from update/url)");
    if (!rules::parseOtaUrl(gManifestUrl, host, sizeof(host), &port, path, sizeof(path),
                            &tls)) {
      // The manifest URL was validated when it arrived; if this fires, the cache was
      // corrupted - say so rather than flash garbage.
      Serial.println("[MQTT] x cached manifest URL no longer parses; firmware unchanged");
      return;
    }
  } else if (!rules::parseOtaCommand(text, sources, rules::kMaxOtaSources, &sourceCount,
                                     hash, sizeof(hash))) {
    Serial.printf("[MQTT] ota ignored: [%s] (1-3 URLs, then optional sha256=<64 hex>)\n", text);
    return;
  } else {
    // The single-URL form still fills host/port/path so the 'install' branch above and the log
    // below can stay as they were; multiple sources are tried in the loop underneath.
    if (sourceCount >= 1) {
      snprintf(host, sizeof(host), "%s", sources[0].host);
      port = sources[0].port;
      snprintf(path, sizeof(path), "%s", sources[0].path);
      tls = sources[0].tls;
    }
    Serial.printf("[MQTT] ota: %u source(s), first %s://%s:%u%s%s\n", (unsigned)sourceCount,
                  tls ? "https" : "http", host, (unsigned)port, path,
                  hash[0] ? " (with sha256)" : " (no sha256)");
  }

  // install() blocks for the length of the download (budgeted inside); the MQTT session
  // is idle-but-open during that and the broker may drop it - that is fine, because the
  // only two exits are "validated, reboot now" and "failed, the session recovers on the
  // next poll like any drop".
  // Try the sources in the order they were given. A failure is not fatal: the next mirror may be
  // reachable when this one is not, and the digest is what decides whether an image is accepted.
  bool installed = false;
  if (sourceCount == 0) {
    installed = ota::install(host, port, path, tls, hash);     // the 'install' verb path
  } else {
    for (size_t i = 0; i < sourceCount && !installed; i++) {
      if (i > 0) {
        Serial.printf("[OTA] trying source %u of %u: %s://%s:%u%s\n", (unsigned)(i + 1),
                      (unsigned)sourceCount, sources[i].tls ? "https" : "http",
                      sources[i].host, (unsigned)sources[i].port, sources[i].path);
      }
      installed = ota::install(sources[i].host, sources[i].port, sources[i].path,
                               sources[i].tls, hash);
      if (!installed && i + 1 < sourceCount) {
        Serial.println("[OTA] source failed; moving to the next one");
      }
    }
  }
  if (installed) {
    // Flush before the restart so the last line - the one a debugging human needs - is
    // not still in the UART FIFO when the chip resets.
    Serial.flush();
    delay(100);
    ESP.restart();
  }
  Serial.println("[MQTT] ota failed; firmware unchanged");
}

// The manifest topics are deliberately NOT live-only: they are retained, the broker
// replays them on every (re)subscribe, and replaying state is idempotent - the exact
// opposite of the ota topic one level up, where a retained replay would reflash the chip.
void handleManifestLatest(const wire::PublishInfo& in) {
  char text[48];
  const size_t n = in.payloadLen < sizeof(text) - 1 ? in.payloadLen : sizeof(text) - 1;
  memcpy(text, in.payload, n);
  text[n] = 0;

  char version[32];
  if (!rules::parseManifestVersion(text, version, sizeof(version))) {
    Serial.println("[MQTT] update/latest ignored (empty or not printable text)");
    return;
  }
  if (strcmp(version, gLatestVersion) != 0) {
    snprintf(gLatestVersion, sizeof(gLatestVersion), "%s", version);
    Serial.printf("[MQTT] manifest: latest %s\n", gLatestVersion);
  }
  publishUpdateState();
}

void handleManifestUrl(const wire::PublishInfo& in) {
  // Validate on arrival with the same parser the flash path uses; store only the raw
  // bytes. Revalidate at install time - the cache is two-way consistent then.
  char text[128];
  const size_t n = in.payloadLen < sizeof(text) - 1 ? in.payloadLen : sizeof(text) - 1;
  memcpy(text, in.payload, n);
  text[n] = 0;

  char     host[32];
  uint16_t port = 0;
  char     path[64];
  if (text[0] && !rules::parseOtaUrl(text, host, sizeof(host), &port, path, sizeof(path),
                                     nullptr)) {
    Serial.println("[MQTT] update/url ignored (http(s)://host[:port]/path only)");
    return;
  }
  // An empty payload is a publish-clear (mqtt_watch publishes retained '' to reset);
  // accept it as "no manifest".
  snprintf(gManifestUrl, sizeof(gManifestUrl), "%s", text);
  Serial.printf("[MQTT] manifest: url %s\n", text[0] ? text : "(cleared)");
}

// Home Assistant restarted. The retained discovery documents come back from the broker by
// themselves - what does not come back is the live-only half: attributes and state were never
// retained, so a restarted consumer would show blank diagnostics until the next 60 s heartbeat
// and no measurements until the next A0 frame. Republishing here is the only reason this client
// subscribes outside its own tree. 'offline' (Home Assistant's will) needs nothing: the bridge
// keeps publishing either way, and the next start prints the birth message again.
void handleHaStatus(const wire::PublishInfo& in) {
  char text[16];
  const size_t n = in.payloadLen < sizeof(text) - 1 ? in.payloadLen : sizeof(text) - 1;
  memcpy(text, in.payload, n);
  text[n] = 0;

  if (strcmp(text, contract::kHaStatusOnline) != 0) {
    if (strcmp(text, contract::kHaStatusOffline) != 0) {
      Serial.printf("[MQTT] %s: [%s] ignored\n", contract::kHaStatusTopic, text);
    }
    return;
  }

  Serial.println("[MQTT] home assistant is up; republishing discovery and status");
  publishLink();          // retained, but republishing settles it against the new subscriber
  publishAttributes();    // live-only: a restarted consumer holds no copy at all
  publishUpdateState();
  publishDiscovery();
  gLastAttrs   = millis();   // the heartbeat above just ran; do not repeat it in 60 s
  gWantPublish = true;       // state goes out on the next poll, once a snapshot exists
}

void handle(const wire::Packet& p) {
  switch (p.type) {
    case wire::kTypeConnack: {
      const uint8_t code = p.length >= 2 ? p.body[1] : 0xFF;
      if (code == wire::kAccepted) {
        onConnected();
      } else {
        char why[64];
        snprintf(why, sizeof(why), "broker refused: %s", wire::connackText(code));
        drop(why);
      }
      break;
    }
    case wire::kTypeSuback:
      Serial.printf("[MQTT] subscription acknowledged (return code %02X)\n",
                    p.length ? p.body[p.length - 1] : 0);
      break;
    case wire::kTypePublish: {
      wire::PublishInfo in{};
      if (!wire::parsePublish(p, in)) { drop("malformed PUBLISH"); return; }
      if (in.qos == 1) {
        const size_t n = wire::buildPuback(gTx, sizeof(gTx), in.packetId);
        if (n) gSock.write(gTx, n);
      }
      char topic[80];
      makeTopic(topic, sizeof(topic), "set/temperature");
      if (wire::topicIs(in, topic)) { handleSetpoint(in); return; }
      // The one topic from outside this device's tree, checked before the makeTopic chain
      // below because it is an absolute topic, not a suffix of ours.
      if (wire::topicIs(in, contract::kHaStatusTopic)) { handleHaStatus(in); return; }
      makeTopic(topic, sizeof(topic), "cmd");
      if (wire::topicIs(in, topic)) {
        // Commands are live-only (rules::commandDeliveryAllowed): a retained "reboot" would
        // replay on every reconnect and reboot the board forever; the retained flag on a
        // delivery says exactly that happened. set/temperature is deliberately exempt -
        // replaying the last setpoint is idempotent.
        if (!rules::commandDeliveryAllowed(in.retained)) {
          Serial.println("[MQTT] retained command ignored (commands are live-only)");
          return;
        }
        handleCommand(in);
        return;
      }
      makeTopic(topic, sizeof(topic), "ota");
      if (wire::topicIs(in, topic)) {
        // OTA is live-only for a sharper reason than reboot: a retained URL would reflash
        // the board on every reconnect - a boot loop that overwrites the firmware each
        // time. The same one-line guard, the same one-line cost for forgetting it.
        if (!rules::commandDeliveryAllowed(in.retained)) {
          Serial.println("[MQTT] retained ota ignored (ota is live-only)");
          return;
        }
        handleOta(in);
        return;
      }
      // The manifest topics are the ota topic's mirror image: retained is the point.
      // Everything above refuses a retained delivery; these two cache whatever they see,
      // because state replayed is state restored, not an action repeated.
      makeTopic(topic, sizeof(topic), "update/latest");
      if (wire::topicIs(in, topic)) { handleManifestLatest(in); return; }
      makeTopic(topic, sizeof(topic), "update/url");
      if (wire::topicIs(in, topic)) { handleManifestUrl(in); return; }
      Serial.printf("[MQTT] publish on an unknown topic ignored (%u bytes)\n",
                    (unsigned)in.payloadLen);
      break;
    }
    case wire::kTypePingresp:
      break;
    default:
      Serial.printf("[MQTT] packet type %u ignored\n", (unsigned)p.type);
      break;
  }
}

// Reads whatever the socket has, then decodes as many packets as are complete. Every packet is
// handled before the buffer is compacted, so `body` stays valid while it is being read.
void drainSocket() {
  // Finish throwing away an oversized packet first: its tail is still on the wire and the parser
  // cannot resume until it is gone.
  while (gSkipBytes && gSock.available()) {
    if (gSock.read() < 0) break;
    gSkipBytes--;
    gLastRx = millis();
  }
  if (gSkipBytes) return;

  while (gSock.available() && gRxLen < sizeof(gRx)) {
    const int c = gSock.read();
    if (c < 0) break;
    gRx[gRxLen++] = (uint8_t)c;
    gLastRx = millis();
  }

  for (;;) {
    // A packet bigger than the buffer is legal. Read its size from the header, throw the whole
    // thing away, and carry on: dropping the connection here turns somebody else's kilobyte of
    // JSON on a subscribed topic into a bridge that never reconnects.
    if (gRxLen == 0) break;
    size_t total = 0;
    const int whole = wire::packetLength(gRx, gRxLen, &total);
    if (whole < 0) { drop("malformed length prefix"); return; }
    if (whole > 0 && total > sizeof(gRx)) {
      const size_t held = (gRxLen < total) ? gRxLen : total;
      gSkipBytes = total - held;
      Serial.printf("[MQTT] skipped a %u byte packet (the buffer holds %u)\n",
                    (unsigned)total, (unsigned)sizeof(gRx));
      gRxLen -= held;                        // normally nothing remains; harmless if it does
      if (gSkipBytes) return;                // the rest is still arriving
      continue;
    }

    wire::Packet p{};
    size_t used = 0;
    const int r = wire::decode(gRx, gRxLen, &p, &used);
    if (r == 0) break;
    // -1 here means a length prefix that is not a legal four-byte varint: the stream really is
    // desynchronised and cannot continue. Oversize never reaches this point any more.
    if (r < 0) { drop("malformed length prefix"); return; }
    handle(p);
    if (gState != kUp && gState != kWaitConnack) return;   // handle() dropped the link
    memmove(gRx, gRx + used, gRxLen - used);
    gRxLen -= used;
  }
}

}  // namespace

// ---------------------------------------------------------------- public

// Why this board arrived here. esp_reset_reason() reads a value the ROM leaves in RTC memory,
// so it survives the very reset it describes - and it is the only way to tell a watchdog
// timeout from a power cut once uptime has already gone back to zero. The tokens are this
// file's own literals (no quotes, no backslashes), so the attributes JSON needs no escaping.
const char* bootReason() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:   return "power_on";
    case ESP_RST_EXT:       return "external";
    case ESP_RST_SW:        return "sw_restart";
    case ESP_RST_PANIC:     return "panic";
    case ESP_RST_INT_WDT:   return "int_wdt";
    case ESP_RST_TASK_WDT:  return "task_wdt";
    case ESP_RST_WDT:       return "wdt";
    case ESP_RST_DEEPSLEEP: return "deep_sleep";
    case ESP_RST_BROWNOUT:  return "brownout";
    case ESP_RST_SDIO:      return "sdio";
    default:                return "unknown";
  }
}

// Defined outside the anonymous namespace above because loop() calls it: everything up there is
// internal linkage by design (one translation unit, no name to collide with), and a public
// entry point cannot live inside it. The state it touches is still file-private.
void setLinkAvailable(bool fresh) {
  gLinkFresh = fresh;
  if (gState != kUp) return;               // publishLink() covers the next connect
  if (gLinkReported == (fresh ? 1 : 0)) return;
  const char* text = fresh ? "online" : "offline";
  if (!publish("link", text, strlen(text), true)) return;
  gLinkReported = fresh ? 1 : 0;
}

void mqttBegin(const char* broker, const char* deviceId) {
  uint16_t port = 1883;
  // The broker-address grammar (host, host:port, validation) lives in rules::parseBroker -
  // host-testable, and shared by the console, the portal and boot by construction.
  if (!rules::parseBroker(broker, gHost, sizeof(gHost), &port)) {
    gState = kOff;
    strncpy(gWhy, "no broker configured", sizeof(gWhy) - 1);
    gWhy[sizeof(gWhy) - 1] = 0;
    return;
  }
  gPort = port;
  strncpy(gDeviceId, deviceId && deviceId[0] ? deviceId : "btwh_000000", sizeof(gDeviceId) - 1);
  gDeviceId[sizeof(gDeviceId) - 1] = 0;

  // mDNS name mirrors the device id with hyphens: an underscore is not legal in a hostname, and
  // two bridges on one LAN must not both answer to plain "btwh-bridge".
  char hname[24];
  snprintf(hname, sizeof(hname), "%s", gDeviceId);
  for (char* c = hname; *c; c++) { if (*c == '_') *c = '-'; }
  setHostname(hname);   // net::setHostname, same namespace as this file

  // Credentials are deliberately NOT cleared here. begin() is called whenever the broker
  // address changes (console, portal, boot), and the caller follows it with
  // mqttSetCredentials() in the same breath - resetting here would silently turn an
  // authenticated broker into a refused anonymous connection. Clearing is explicit:
  // mqttSetCredentials("", "").
  gBackoffMs = 2000;
  gState = kIdle;
  gLastAttempt = millis();
  Serial.printf("[MQTT] broker=%s:%u device=%s auth=%s\n", gHost, (unsigned)gPort, gDeviceId,
                gUser[0] ? gUser : "anonymous");
}

// The one entry point main.cpp needs: mark the id as forgotten, delete what we can right now,
// and let onConnected() finish the job once the old connection's will has fired.
bool mqttForgetDevice(const char* deviceId) {
  if (!deviceId || !deviceId[0]) return false;

  // Recording the id is the contract, not deleting it. The caller changes the heater address and
  // the id follows, but nothing says the client is connected at that moment: measured
  // 2026-11-14, an `addr` typed four seconds after boot ran before the first CONNACK, the delete
  // was skipped, and 22 stale discovery documents stayed behind as a ghost device. The pending id
  // is kept in RAM until the next successful connect, which is where the deletion belongs anyway:
  // only then is the previous connection's will provably behind us.
  strncpy(gForgetId, deviceId, sizeof(gForgetId) - 1);
  gForgetId[sizeof(gForgetId) - 1] = 0;
  gForgetPending = true;

  if (gState != kUp) {
    Serial.printf("[MQTT] will clear %s once connected (client is down)\n", deviceId);
    return true;
  }

  const size_t cleared = clearRetained(deviceId);
  // The caller restarts the client straight after this, which closes the socket. flush() waits
  // for lwIP to hand the queue to the network, so the deletions are not lost in that close.
  gSock.flush();
  Serial.printf("[MQTT] cleared %u retained documents left by %s\n", (unsigned)cleared, deviceId);
  return true;
}

void mqttSetCredentials(const char* user, const char* pass) {
  strncpy(gUser, user && user[0] ? user : "", sizeof(gUser) - 1);
  gUser[sizeof(gUser) - 1] = 0;
  strncpy(gPass, pass ? pass : "", sizeof(gPass) - 1);
  gPass[sizeof(gPass) - 1] = 0;
}

void mqttSetInfo(const MqttInfo& info) { gInfo = info; }

void mqttSetHooks(SetpointFn onSetpoint, CommandFn onCommand, void* ctx) {
  gOnSetpoint = onSetpoint;
  gOnCommand  = onCommand;
  gHookCtx    = ctx;
}

bool mqttConfigured() { return gState != kOff; }
bool mqttConnected()  { return gState == kUp && gSock.connected(); }

void mqttRequestPublish() { gWantPublish = true; }

void mqttPoll(const Snapshot* snap, bool newFrame) {
  if (gState == kOff) return;

  // Wi-Fi comes and goes on its own; a socket cannot survive that, and reconnecting before the
  // station is up only wastes attempts.
  if (!stationUp()) {
    if (gState != kIdle) drop("wifi down");
    return;
  }

  uint32_t now = millis();

  if (gState == kIdle) {
    if (rules::elapsedMs(now, gLastAttempt) >= gBackoffMs) beginConnect();
    return;
  }

  if (gState == kWaitConnack) {
    drainSocket();
    if (gState == kWaitConnack && rules::elapsedMs(now, gLastAttempt) > 4000) drop("no CONNACK in 4 s");
    return;
  }

  if (!gSock.connected()) { drop("socket closed"); return; }

  drainSocket();
  if (gState != kUp) return;

  // Re-sample: drainSocket() may have just stamped gLastRx with a millis() newer than the
  // `now` sampled at the top of this call (a SUBACK landing inside this iteration). Every
  // elapsed below goes through rules::elapsedMs(later, earlier) - the argument order the
  // rules self test pins - but the order only helps if the later sample really is later.
  now = millis();

  // A socket can stay "connected" for a long time after the broker stopped answering, so
  // silence is treated as failure: 90 s is three keepalive intervals and far longer than the
  // 4 s A0 cadence, which means nothing here fired for a reason unrelated to the broker.
  if (rules::elapsedMs(now, gLastRx) > 90000) { drop("no traffic in 90 s"); return; }

  // Keepalive at 25 s against a 60 s interval: one lost PINGRESP is forgiven, a dead broker is
  // noticed well inside the interval the broker itself would use to declare us gone.
  if (rules::elapsedMs(now, gLastPing) > 25000) {
    const size_t n = wire::buildPingreq(gTx, sizeof(gTx));
    if (!n || gSock.write(gTx, n) != n) { drop("ping write failed"); return; }
    gLastPing = now;
  }

  const bool heartbeat = rules::elapsedMs(now, gLastPublish) > 60000;
  // The attributes heartbeat rides the same 60 s cadence as the state heartbeat: uptime and
  // RSSI must age at most a minute, or the diagnostics tell a remote user lies about a bridge
  // that is up but deaf. It does not wait for a snapshot - attributes exist before the first
  // A0 frame, which is exactly when the pairing state is worth reading.
  if (rules::elapsedMs(now, gLastAttrs) > 60000) {
    publishAttributes();
    // The update entity rides the same cadence: after an OTA reboot the installed_version
    // must move within a minute, or the entity lies about which firmware is running.
    publishUpdateState();
    gLastAttrs = now;
  }
  if (snap && (newFrame || gWantPublish || heartbeat)) {
    char payload[384];
    const size_t len = buildStateJson(payload, sizeof(payload), *snap);
    if (!len) { drop("state payload does not fit"); return; }
    // Live-only, on purpose. A reading is current or it is nothing; a retained one keeps
    // answering "42.3 C, flame on" from the broker long after the bridge lost power, and any
    // subscriber that does not also read `link` takes it for the truth. The heater's A0 frames
    // arrive every ~4 s, so in practice this flag saves a consumer at most four seconds - and
    // costs a retained write per frame (~900/hour) on the broker's disk. Home Assistant itself
    // recommends the same for sensor state payloads (sensor.mqtt, `expire_after`): the broker
    // replaying an expired value at startup is the failure to design out.
    if (!publish("state", payload, len, false)) { drop("state write failed"); return; }
    gLastPublish = now;
    gWantPublish = false;
  }
}

void mqttStatusText(char* out, size_t cap) {
  if (!out || !cap) return;
  switch (gState) {
    case kOff:
      snprintf(out, cap, "off (%s)", gWhy);
      break;
    case kIdle:
      snprintf(out, cap, "retry in %lus (%s:%u, last: %s)",
               (unsigned long)(gBackoffMs / 1000), gHost, (unsigned)gPort, gWhy);
      break;
    case kWaitConnack:
      snprintf(out, cap, "connecting to %s:%u", gHost, (unsigned)gPort);
      break;
    case kUp:
      snprintf(out, cap, "up %s:%u as %s", gHost, (unsigned)gPort, gDeviceId);
      break;
    default:
      snprintf(out, cap, "unknown");
      break;
  }
}

}  // namespace net
