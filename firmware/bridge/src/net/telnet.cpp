#include "net/telnet.h"

#include <Arduino.h>
#include <WiFi.h>

#include "log/log.h"
#include "net/station.h"

namespace net {
namespace telnet {
namespace {

constexpr uint16_t kPort        = 23;
constexpr uint32_t kCoalesceMs  = 1500;   // one push per 1.5 s at most; the ring is 4 KB
constexpr size_t   kSendBufSize = 4224;   // ring + NUL + slack

WiFiServer gServer(kPort);
WiFiClient gClient;
bool       gEnabled   = false;   // ship-closed; see config.h
bool       gStarted   = false;
uint32_t   gLastSeq   = 0;
uint32_t   gLastPush  = 0;
uint32_t   gSendSeq   = 0;
size_t     gSendOff   = 0;
char       gPeer[24]  = {0};
char       gSendBuf[kSendBufSize];

void attach(WiFiClient c) {
  gClient = c;
  const String ip = c.remoteIP().toString();
  snprintf(gPeer, sizeof(gPeer), "%s", ip.c_str());
  gLastSeq  = 0;          // force the first dump on the next poll
  gSendSeq  = 0;
  gSendOff  = 0;
  gLastPush = 0;
  logging::write(logging::Level::Info, "TELNET", "client %s attached (read-only)", gPeer);
}

void detach() {
  if (gClient) gClient.stop();
  gClient = WiFiClient();
  if (gPeer[0]) logging::write(logging::Level::Info, "TELNET", "client %s gone", gPeer);
  gPeer[0] = 0;
}

}  // namespace

void setEnabled(bool on) { gEnabled = on; }
bool enabled() { return gEnabled; }

void poll() {
  if (!gEnabled) {
    // Turning it off must also close what is open: leaving a socket bound after the flag flips
    // would keep the surface alive until reboot.
    if (gStarted) { detach(); gServer.end(); gStarted = false; }
    return;
  }
  if (!stationUp()) {
    if (gStarted) { detach(); gServer.end(); gStarted = false; }
    return;
  }
  if (!gStarted) {
    gServer.begin();
    gServer.setNoDelay(true);
    gStarted = true;
    logging::write(logging::Level::Info, "TELNET", "listening on :%u", (unsigned)kPort);
  }

  if (!gClient || !gClient.connected()) {
    WiFiClient c = gServer.available();
    if (c) attach(c);
    return;
  }

  // Read and discard: the client is a viewer. Draining matters anyway, because an unread
  // receive buffer is what makes a stuck client block the accept path.
  while (gClient.available()) gClient.read();

  const uint32_t seq = logging::sequence();
  if (seq != gSendSeq) { gSendSeq = seq; gSendOff = 0; }   // new content: stream it from the top
  if (seq == gLastSeq) return;
  const uint32_t now = millis();
  if (gLastPush != 0 && (now - gLastPush) < kCoalesceMs) return;

  const size_t n = logging::dump(gSendBuf, sizeof(gSendBuf));
  if (n == 0) return;
  if (gSendOff >= n) { gSendOff = 0; gLastSeq = seq; return; }   // ring shrank under us

  // availableForWrite() is the only honest answer about whether a write will block. On a slow
  // or stalled client it returns 0, and the right move is to skip this tick rather than stall
  // the loop - the ring keeps the history, so the next poll catches up.
  // availableForWrite() reports 0 on this core even with room in the socket, which made the
  // bridge accept the connection and then never speak: measured 2026-11-28, client attached,
  // 75 s, zero bytes. Fall back to one MSS and let a short write block - the reader is a person
  // staring at a terminal, not a machine that needs the loop kept free.
  int can = gClient.availableForWrite();
  if (can <= 0) can = 1460;

  // A 4 KB ring is three keepsakes of 1460 bytes. Measured 2026-12-19: the old code kept
  // gLastSeq until a single write covered the whole dump, so a dump bigger than one write was
  // re-sent from byte 0 on every poll and the reader never saw anything but the oldest 1460
  // bytes - telnet looked like it had gone silent while the ring was fine.
  size_t send = n - gSendOff;
  if (send > (size_t)can) send = (size_t)can;
  gClient.write((const uint8_t*)gSendBuf + gSendOff, send);
  gSendOff += send;
  gLastPush = now;
  if (gSendOff >= n) { gSendOff = 0; gLastSeq = seq; }
}

bool active() { return gClient && gClient.connected(); }

const char* peer() { return gPeer; }

}  // namespace telnet
}  // namespace net
