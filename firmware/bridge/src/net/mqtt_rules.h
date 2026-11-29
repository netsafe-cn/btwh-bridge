// Inbound MQTT rules: the parsing that guards the bridge's command surface.
//
// Layer rule (ADR-008): like mqtt_wire, this file compiles with nothing but the C standard
// library. It is the seam between the socket code in mqtt_client.cpp and the contract: every
// byte a consumer sends at this bridge lands in one of these functions before it can affect
// hardware. That is why they live here rather than inline in the client - the exact parsers
// a real Home Assistant (or Node-RED, or mosquitto_pub) exercises are the ones the host self
// test can pin without a broker in the room.
//
// Scope, stated so nobody adds a feature by accident:
//   broker address   "host" or "host:port" -> host + port, defaults 1883
//   setpoint text    "42", "42.0", "42\n" -> whole degrees within the profile's range
//   command verb     refresh / reboot / unpair, by substring
//   live-only rule   a retained command delivery is never executed
//   elapsed time     unsigned milliseconds arithmetic, argument order included
//   OTA URL          "http://host[:port]/path" -> host + port (default 80) + path
#pragma once
// Macro guard as well as #pragma once: arduino-cli compiles a copy of src/ under
// <build>/sketch/, so a header can be reached through two paths.
#ifndef BTWH_NET_MQTT_RULES_H
#define BTWH_NET_MQTT_RULES_H

#include <stddef.h>
#include <stdint.h>

#include "net/selftest.h"

namespace net {
namespace rules {

// ---------------------------------------------------------------- broker address

// "host" or "host:port". Empty, malformed, zero or oversized port, or a host that does not
// fit hostCap returns false and leaves the outputs untouched.
//
// Moved here from mqtt_client.cpp so the whole grammar is host-testable: the console, the
// portal and boot all feed this one parser, and a divergence between them is a config bug.
bool parseBroker(const char* text, char* host, size_t hostCap, uint16_t* port);

// ---------------------------------------------------------------- setpoint text

enum class Setpoint : uint8_t {
  kOk = 0,          // *outCelsius holds the value
  kNotANumber,      // "abc", "", "42x" - not parseable as a number at all
  kNotWhole,        // "41.5" - fractional degrees are a range problem, not a rounding one
  kOutOfRange,      // whole, but outside the profile's setpoint range
};

// Parses what a consumer published to set/temperature. Trailing whitespace is trimmed (some
// clients append a newline); leading is not, because no client does that and "  42" hiding in
// the payload is worth seeing in the log. Range bounds come from the generated contract
// header - the same profile row the app layer validates against, so the two checks cannot
// disagree. Out-of-range is reported, never clamped: a consumer that sends 70 asked for
// something the heater cannot do, and silently turning it into 60 hides the bug.
Setpoint parseSetpoint(const char* text, int* outCelsius);

// ---------------------------------------------------------------- command verb

// The three verbs the cmd topic accepts, matched by substring (case-sensitive; the contract
// documents them lower case). Returns nullptr for anything else. Kept as a parser rather than
// a table: the words are also what gOnCommand hands to the app layer, and one spelling
// authority beats two.
const char* commandVerb(const char* text);

// Commands are live-only. A retained "reboot" would replay on every reconnect and reboot the
// board forever; the retained flag on a delivery says exactly that happened. set/temperature
// is deliberately exempt in the client - replaying the last setpoint is idempotent - so this
// rule is checked at the cmd topic only. Centralised here so the safety property has a name
// a test can refer to.
bool commandDeliveryAllowed(bool retained);

// ---------------------------------------------------------------- elapsed time

// Unsigned elapsed-time arithmetic, argument order included. `newer` is the later sample.
// Returns the elapsed milliseconds; when the arguments arrive reversed (older > newer) the
// subtraction wraps to ~4e9 - deliberately huge, so "elapsed > limit" correctly reads as
// impossible rather than as zero.
//
// This pins the class of the 2.5.1 bug: the MQTT watchdog compared `now - gLastRx` with `now`
// sampled before the socket drain that stamped gLastRx, the subtraction wrapped, and a healthy
// link died 0.1 s after CONNACK. The arithmetic itself is correct; the order of the samples
// was not. Callers must sample their clock AFTER the receive path that updates the timestamp.
uint32_t elapsedMs(uint32_t newer, uint32_t older);

// ---------------------------------------------------------------- backoff

// The reconnect schedule: double after every failed attempt, capped at one minute. Called
// from both the drop path and the TCP-unreachable path, which is why it is a function and
// not an inline expression - the two sites once carried identical copies of it, and a copy
// that drifts is a schedule nobody can reason about. Note the sequence overshoots once
// (32000 -> 64000) before settling at 60000: the cap applies to the output, not the doubling.
// One good session resets the schedule at the caller (onConnected), not here.
uint32_t nextBackoffMs(uint32_t current);

// ---------------------------------------------------------------- OTA URL

// The ota topic's payload: an absolute http URL of a firmware image, exactly what the
// flasher in net/ota.cpp will request. Grammar:
//   "http://" host [":" port] "/" path
// - http only: https needs a TLS stack the flasher deliberately does not carry, and
//   silently pretending to support it would make a "successful" update impossible to
//   diagnose. Other schemes (ftp, file) are refused outright.
// - host: no '/', no whitespace, must fit hostCap. The [IPv6] bracket form is out of
//   scope (same call as parseBroker).
// - port: digits only, 1..65535, defaults to 80.
// - path: must start with '/' and be non-empty; a bare "http://host" is refused - an
//   implicit "/" means the publisher did not finish the URL.
// - trailing whitespace is trimmed (mosquitto_pub and friends append a newline); leading
//   is an error, same reasoning as parseSetpoint.
// - no '?' or '#' handling: the flasher would fetch the literal string and a server
//   answering a query with an image is a server worth configuring properly.
//
// Like commands, OTA is live-only at the client: a retained URL would reflash the board
// on every reconnect, so the retained guard (commandDeliveryAllowed) is applied to this
// topic as well - the two-line cost of forgetting it is a boot loop.
// tls receives true for an https:// URL. Default ports follow the scheme (443/80).
bool parseOtaUrl(const char* text, char* host, size_t hostCap, uint16_t* port,
                 char* path, size_t pathCap, bool* tls);

// "<url>[ sha256=<64 hex>]" - the update command as it arrives on the ota topic.
//
// The hash is optional so an older publisher keeps working, but there is no third form: a
// malformed hash is refused rather than ignored, because a hash that silently does not apply is
// worse than none - it looks like verification happened. hash receives lowercase hex, or an empty
// string when the payload carried none.
// One place an image can be fetched from.
struct OtaSource {
  char     host[48];
  char     path[96];
  uint16_t port;
  bool     tls;
};

// kMaxOtaSources: how many mirrors one command may name. The image is 1.4 MB and the payload
// has to stay small enough to arrive in a single MQTT message, so three is the useful ceiling:
// a LAN mirror, a domestic object store, and the release host as a last resort.
constexpr size_t kMaxOtaSources = 3;

// "<url> [<url>...] [sha256=<64 hex>]" - the update command as it arrives on the ota topic.
//
// Several URLs, tried in order, is what makes a device on a slow or censored link updatable: the
// digest applies to all of them, so a wrong mirror is refused rather than installed and trying
// the next candidate costs nothing. Order is the caller's statement of preference, and the last
// entry is conventionally the release host that is always right but not always reachable.
//
// A malformed hash is refused rather than ignored - a hash that silently does not apply is worse
// than none, because it looks like verification happened.
bool parseOtaCommand(const char* text, OtaSource* out, size_t maxOut, size_t* count,
                     char* hash, size_t hashCap);

// The manifest version from update/latest: one printable line. Whitespace and CRLF around
// it are trimmed (a shell publisher echoes a newline), the inside must be printable ASCII
// (Home Assistant compares versions as strings, so whatever survives is compared verbatim),
// and it must fit the buffer without truncation - a truncated version string silently
// string-matches nothing and the update entity never clears its badge.
bool parseManifestVersion(const char* text, char* out, size_t cap);

// ---------------------------------------------------------------- self test

SelfTestResult runSelfTest(LogFn log, void* ctx);

}  // namespace rules
}  // namespace net

#endif  // BTWH_NET_MQTT_RULES_H
