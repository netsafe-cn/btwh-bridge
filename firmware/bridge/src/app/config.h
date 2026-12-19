// Persistent configuration: which heater, which host MAC, which panel code.
//
// Layer rule (ADR-008): app/ may use NVS. Nothing here touches the radio or the frame bytes.
// The panel code is stored in NVS in the clear. That is a deliberate trade-off: the board sits
// next to the heater inside the home, and a code that is lost on reboot means the unit cannot
// come back after a power cut. It is not a bank credential and it is not committed anywhere.
#pragma once

// Classic guard as well as #pragma once: arduino-cli compiles a copy of src/ under
// <build>/sketch/, so one header can be reached through two paths. #pragma once keys
// on the file, not the name, and would let both copies through.
#ifndef BTWH_APP_CONFIG_H
#define BTWH_APP_CONFIG_H

// For the masked-code helper at the bottom of this file. Explicit rather than relying on the
// sketch's prelude: arduino-cli injects <Arduino.h> into the .ino, not into every header, and
// this one is also compiled by the host self test.
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include <stdint.h>

namespace app {

struct Config {
  char heater[18];   // heater BLE address, e.g. 4C:EB:D6:xx:xx:xx
  char login[18];    // host MAC on the heater whitelist (any value the panel accepts)
  char pin[8];       // six digits, or empty
  // Row id from spec/profiles.json. Empty means "the row this image was built for", which is
  // what every board did before this field existed. Being able to name another row is what
  // keeps one image usable on a second model without a rebuild.
  char profile[24];

  // Provisioning fields. Written by the portal (or the wifi console command), read at boot:
  // no ssid means "never provisioned", which is what turns the hotspot on.
  char ssid[33];     // 32 chars is the 802.11 maximum
  char wifiPass[65]; // 64 chars, the WPA2 maximum
  char broker[129];  // host[:port]; empty = discovery only, no external broker
  char mqttUser[33]; // broker account, empty = anonymous
  char mqttPass[65]; // broker password, empty = no password (user may still be sent)
  // Off by default and shipped that way. Port 23 unauthenticated on a LAN is a reconnaissance
  // surface: the log carries the SSID, the LAN address and the panel-code tail, and telnet is
  // plaintext, so a neighbour reads it off the air without connecting. Turn it on per unit when
  // a fault needs the last 60 lines and no cable can reach the board.
  bool telnet;
  // One extra OTA source, empty by default. The flasher's built-in allowlist only names the
  // release hosts, so a rehearsal from a machine on the LAN - or a mirror that is reachable when
  // GitHub is not - needs a second entry. It is set from the serial console, which already means
  // physical access, so it does not widen what a network attacker can reach.
  char otaHost[40];
  // Why the last session attempt failed, and how many in a row had failed when it did. Persisted
  // because the first question after a reboot is "what was wrong before this", and the ring only
  // holds the last minute of a device that may have been failing for hours.
  char lastFail[24];
  // The one self-heal reboot has been spent; a successful session clears it. "Once per boot"
  // was not a bound at all: the reboot starts a new boot, so a heater that refuses login had the
  // bridge rebooting every ~4.5 minutes (measured 2026-12-19 13:38..13:46: 3 failures, reboot).
  bool healDone;

  // Reads NVS; fills in placeholders when a key is absent.
  void load();

  // Writes the pairing keys (heater / login / pin).
  void save() const;

  // Writes the network keys (ssid / wifiPass / broker). Separate because the portal saves
  // them together but the console edits them one at a time.
  void saveNetwork() const;

  // Erases both halves: BOOT held for 5 s does this. The heater keeps its own pairing record,
  // so the user must still clear pairing on the panel - documented in the portal.
  void wipe();

  bool pinValid() const;
  uint32_t pinValue() const;
};

// A six-digit panel code is both the BLE PIN and the app password. Log lines end up pasted into
// bug reports, so only the tail is ever printed - enough to tell one code from another during a
// bench session, useless to anyone reading a screenshot. Shared rather than duplicated: the copy
// in main.cpp had already been added in four places and this file was the fifth, still printing
// the whole code.
inline const char* maskedCode(const char* code) {
  static char buf[10];
  const size_t n = code ? strlen(code) : 0;
  if (n == 0) return "(none)";
  snprintf(buf, sizeof(buf), "****%s", n >= 2 ? code + n - 2 : code);
  return buf;
}

}  // namespace app

#endif  // BTWH_APP_CONFIG_H
