# OTA, releases and flash layout

Status: **design only** (2026-11-12). Nothing here is implemented; no firmware source was
changed for this document. Every section states what is measured, what is inferred, and what
still needs the board.

Related: ADR-011 (the OTA transport), ADR-013 (this document's decision), `spec/mqtt.json`
(`ota`, `update/latest`, `update/url`, `update/state`), `docs/MQTT.md` §4.

---

## 1. The constraints, in order of hardness

| # | Fact | Source | Confidence |
|---|---|---|---|
| 1 | The module has **16 MB flash**, despite the N8R8 part number | `esptool flash_id`: manufacturer `0x46`, device `0x4018` | **measured** |
| 2 | `platformio.ini` still says `flash_size = 8MB` | `firmware/bridge/platformio.ini:28` | fact, and it contradicts #1 |
| 3 | `firmware/bridge/README.md:221` says the target FQBN is `FlashSize=16M,PartitionScheme=default_8MB` | README table | fact, and it contradicts #2 |
| 4 | The flasher has **no TLS stack**; `parseOtaUrl` refuses `https://` | `net/mqtt_rules.cpp`, ADR-011 | fact |
| 5 | The release build must carry **plain semver** | `spec/mqtt.json` note; `CHANGELOG` | convention, **not enforced anywhere** |
| 6 | The app partition is **34.7 % full**, not 88 % | measured on the board, see below | **measured (2026-11-12)** |
| 7 | **PSRAM is 8 MB and works** once enabled | boot banner before/after adding `PSRAM=opi`: `0 bytes` → `8386279 bytes` | **measured (2026-11-12)** |

### Measured layout (2026-11-12, board `28:84:85:59:70:18`)

Read straight off the board, not inferred from a build:

```text
nvs        data nvs      0x009000  0x005000
otadata    data ota      0x00E000  0x002000
app0       app  ota_0    0x010000  0x330000   (3.19 MB)
app1       app  ota_1    0x340000  0x330000   (3.19 MB)
spiffs     data spiffs   0x670000  0x180000   (1.50 MB)
coredump   data coredump 0x7F0000  0x010000
```

`otadata` slot 1 carries `seq=2, state=VALID`, so **app1 @ 0x340000 is the running slot**. Its
image is **1,160,769 bytes (1.107 MB)** followed by 0xFF, i.e. **34.7 %** of the 3.19 MB slot,
with **2,130 KiB free**.

That settles fact 6: 88 % is what 1.107 MB becomes in the 1.31 MB app slot of the *default*
scheme — 88.6 %, to be exact. So the "88 % ceiling" was never the current state; it is the
number a build reports when `FlashSize` is passed without a matching `PartitionScheme`. The
board has been running `default_8MB` all along, and has over 2 MB of headroom.

Two consequences, and they point in opposite directions:

- **The capacity emergency is not real.** Nothing is about to fail to fit, so repartitioning
  is no longer urgent and must not be sold as one.
- **8 MB of the 16 MB is still unused**, and `PSRAM=0` is a configuration gap, not a hardware
  verdict — `platformio.ini` never enables it, and the `esp32-s3-devkitc-1` board definition
  defaults it off. Both are worth fixing on their own merits, not as rescue work.

The remaining puzzle is *why* some earlier build reported 88 %: a `pio run -t size` or an
FQBN without `PartitionScheme` would do it. It changes nothing below, because the layout is
now read from the board rather than from a build log.

---

## 2. Recommendation

Split this work. Do **not** ship TLS and the flash-layout change in one step.

| Phase | Content | Why this order |
|---|---|---|
| **1a** | Plain semver in release builds; manifest publish pipeline | These block every release regardless of transport, and neither needs TLS or a repartition. |
| **1b** | Correct flash size + explicit 16 MB partition table | **Optional, and no longer urgent** — the board is at 34.7 % of a 3.19 MB slot (§1). Worth doing to stop wasting 8 MB and to give TLS room, not to avert a capacity failure. Costs one USB reflash. |
| **2** | `https://` image URLs, with a SHA-256 in the manifest | Only needed to pull directly from a public host. On a LAN, an http mirror is one command. |

Phase 2 is designed below in full, because the contract change it needs (`update/sha256`)
should be decided before the first release publishes a manifest that lacks it.

---

## 3. Why https is not automatically the right answer here

The trust boundary today is the broker plus the LAN (ADR-011). `http://` on that LAN is
consistent with it. https adds a certificate chain, and this board has three problems with
that chain:

| Problem | Detail |
|---|---|
| **No trustworthy clock** | The S3 has no RTC battery and the firmware never runs SNTP. Certificate `notBefore`/`notAfter` validation fails on a freshly booted board. Any "verify the chain" design first has to solve time. |
| **CDN certificates rotate** | A pinned root or fingerprint for `objects.githubusercontent.com` is a maintenance item that breaks releases silently. |
| **Heap** | mbedTLS handshake plus the secure client costs roughly 35–50 KB of heap while `install()` is blocking `loop()`. The 8 MB PSRAM is **not enabled** (`ESP.getPsramSize()` reports 0), so this comes out of internal SRAM. |

Options, with the honest trade-off:

| Option | Encrypted | Authenticates the image | New moving parts | Verdict |
|---|---|---|---|---|
| **A. Keep http, publish an http mirror** | no | implicitly, by LAN access | an operator step per release | Simplest. Acceptable while the image host is a machine you own. |
| **B. https + `setInsecure()` + SHA-256 from the manifest** | yes | **yes**, via the hash | one extra retained topic, hash in the flasher | **Recommended for phase 2.** Encryption without a clock; the hash closes the substitution hole that skipping validation opens. |
| C. https + pinned root CA + SNTP | yes | yes | time sync at boot, CA rotation | Strongest on paper, worst to operate. Not worth it for one household. |
| D. Self-hosted https with a pinned self-signed cert | yes | yes | a server to keep alive | Only if the image host must be public and untrusted. |

Option B is the one that fits: the manifest already travels over the authenticated broker, so
the hash inherits the broker's trust. An attacker who can rewrite the image must also rewrite
the retained `update/sha256`, which means the broker is already compromised.

Note the interaction with ADR-011's rule that the *action* must be live-only: the hash is
**state**, so it is retained exactly like `update/latest` and `update/url`. Do not put it on
the `ota` command topic.

---

## 4. Contract change

One additive topic. Nothing existing changes shape, so a bridge that predates it keeps working.

| Topic | Retain | Payload | Direction | Notes |
|---|---|---|---|---|
| `btwh/{id}/update/sha256` | **yes** | 64 lowercase hex chars, no prefix | consumer → bridge | Optional. Absent means "no hash", and the flasher behaves as it does today. |

Rules that belong in `spec/mqtt.json` and in `test_mqtt_contract.py`:

- `update/sha256` is retained; `ota` stays live-only (already pinned).
- A manifest is only complete when `latest` **and** `url` are present. `sha256` is optional;
  if present but malformed, the flasher must refuse the install rather than ignore it —
  silently dropping a security field is the failure mode to design out.
- `update/state` does not carry the hash: Home Assistant has no field for it, and the state
  topic exists to drive an entity, not to mirror the manifest.

---

## 5. Version rules

`parseManifestVersion` today validates only "printable ASCII, non-empty, fits the buffer". It
deliberately accepts `2.8.1-rc1` because the bench uses suffixes. Keep that leniency on the
board; enforce strictness where releases are made.

| Context | Rule | Enforced by |
|---|---|---|
| Release tag | `vMAJOR.MINOR.PATCH`, nothing else | CI regex on the tag |
| `kFirmwareVersion` in a release build | plain `MAJOR.MINOR.PATCH` | CI check that the literal in `mqtt_client.h` equals the tag |
| Bench / development build | `MAJOR.MINOR.PATCH-dev.N` or `-rc.N`, never published | convention, plus the CI check above refusing a tag whose literal carries a suffix |
| Manifest published to the broker | plain semver, matching the tag | pipeline step that builds the manifest |

The one thing to verify before MINOR reaches 10: Home Assistant decides "update available" by
comparing `installed_version` and `latest_version`. `spec/mqtt.json` claims HA compares them as
**strings**, which would make `1.10.0` look older than `1.9.0`. HA's MQTT update entity
actually parses versions with its own version type, so the claim is probably stale — but it is
unverified here, and a stale sentence in a contract file is worse than no sentence. Do one
bench test with `installed=1.9.0, latest=1.10.0` before that release, then correct the note.

---

## 6. Release pipeline

The goal is one command from a tag to a bridge that shows "update available", with no hand
editing of versions.

```
tag v1.0.0
  └─ CI: build → assert version literal == tag → sha256 firmware.bin
      └─ GitHub release: firmware.bin + manifest.json
          └─ operator (or HA automation): publish the release manifest to the broker
              └─ bridge: update/state → HA update entity "on"
                  └─ Install → live 'install' on ota → flash → reboot → 1.0.0
```

`manifest.json` is a release artefact, not a new contract:

```json
{
  "version": "1.0.0",
  "url": "https://github.com/<owner>/<repo>/releases/download/v1.0.0/firmware.bin",
  "sha256": "…64 hex…",
  "size": 1216512
}
```

The last hop stays manual on purpose. CI holds no credential for the household broker, and
the broker is not reachable from a public runner. One line does it:

```bash
python python/tools/mqtt_watch.py --manifest 1.0.2,<url>,<sha256> --device <id>
```

This extends `--manifest` from `version,url` to `version,url[,sha256]`; the two-argument form
must keep working so existing scripts and `docs/MQTT.md` stay true.

---

## 7. Flash layout

### What runs today

`PartitionScheme=default_8MB` in the FQBN. The table is **generated by the core into the build
workspace** (`~/esp/build/partitions.csv`), not committed: it follows the scheme, so a checked-in
copy could only ever disagree with the build.

```csv
# Name,   Type, SubType, Offset,  Size,     Flags
nvs,      data, nvs,     0x9000,  0x5000,
otadata,  data, ota,     0xe000,  0x2000,
app0,     app,  ota_0,   0x10000, 0x330000,
app1,     app,  ota_1,   0x340000,0x330000,
spiffs,   data, spiffs,  0x670000,0x180000,
coredump, data, coredump,0x7F0000,0x10000,
```

| Region | Size | Note |
|---|---|---|
| app0 / app1 | 0x330000 = **3.19 MB** each | image is 1.41 MB, so **42 %** of the slot. Crossing the slot is fatal - the flash would succeed and boot nothing (`check_image.py` refuses it) |
| spiffs | 1.5 MB | unmounted; nothing uses it |
| upper half of the flash | ~8 MB | **not described by this scheme at all.** The part is 16 MB; `default_8MB` only maps the first 8 |

### A proposal, not in effect

Written when the app slot looked tight. Sizes are chosen so that no future feature makes us redo
this, at the cost of one USB reflash when it is adopted.

```csv
# name,    type, subType,  offset,    size,      flags
nvs,       data, nvs,      0x9000,    0x5000,
otadata,   data, ota,      0xe000,    0x2000,
app0,      app,  ota_0,    0x10000,   0x400000,
app1,      app,  ota_1,    0x410000,  0x400000,
spiffs,    data, spiffs,   0x810000,  0x200000,
coredump,  data, coredump, 0xA10000,  0x10000,
```

| Region | Size | Note |
|---|---|---|
| app0 / app1 | 4 MB each | the current 1.41 MB image would sit at **35 %**. Room for TLS, a second protocol profile, and growth, twice over. |
| spiffs | 2 MB | unused today (`spiffs` at 1.5 MB is already on the board and empty); kept so a future panel or config store does not need another repartition |
| unallocated | ~5.9 MB | deliberately left free |

Adopting it means handing the CSV to arduino-cli (`--build-property
build.partitions=partitions_16mb.csv`) or adding a custom scheme to `boards.txt`; there is no
PlatformIO build here.

**The one-way door**: changing the partition table cannot be delivered by OTA. The running
image's `otadata` and app offsets no longer describe the new layout, so the first board must
be reflashed over USB once (`esptool erase_flash` then a normal upload). Plan it for a bench
session, not for a remote user. Every OTA after that is unaffected.

That door is the whole cost of §7, and §1 moved the benefit: this is now an optimisation for
a board at 42 %, not a fix for a full one. Do it when the board is already on the bench for
something else; do not spend a dedicated session on it before v1 freezes.

**PSRAM is no longer a phase-1 question.** It was measured on 2026-11-12: the module really
does carry the 8 MB of an "R8" part, and `PSRAM=opi` brings the banner from `PSRAM=0 bytes`
to `8386279 bytes`. The earlier `0` was the missing build flag, not missing silicon, so
`gateway_cli.py` defaults to it. Enabling it did change the boot path (`qio_opi`), which is why
it was flashed as its own run and verified in the banner before anything else depended on it.

It is a default, not a requirement. Nothing under `src/` allocates from PSRAM — the only
reference is the boot line that prints its size — so `--psram none` compiles for a board sold
without an R part. That board would otherwise rely on `CONFIG_SPIRAM_IGNORE_NOTFOUND`, which
the prebuilt `dio_opi` SDK does set (`sdkconfig.h:315`), so it boots with a warning instead of
a loop; the switch just removes the warning and the guesswork.

One related trap, worth recording because it bit this board: a bare `FlashSize=8M` selects the
4 MB `default` scheme, **not** `default_8MB`. That produces the 1.31 MB app slot behind the old
"88 %" reading, and — worse — an `arduino-cli upload` that writes app0 while `otadata` still
boots app1, so the flash succeeds and the running firmware never changes. Always name
`PartitionScheme`.

---

## 8. What phase 2 changes in the flasher

What the flasher already enforces today - allowlist, `otahost`, and the application-level
rollback - is in §11.

Design only; no code was written.

| File | Change | Risk |
|---|---|---|
| `net/mqtt_rules.cpp` | `parseOtaUrl` accepts `https://`, default port 443, returns the scheme | one parser, one test suite; keep the http path byte-identical |
| `net/ota.cpp` | `install(host, port, path, tls, expectedSha)`; `WiFiClientSecure` + `setInsecure()` when `tls`; streaming SHA-256 over the same chunks | heap during handshake; budget may need 120 s → 180 s |
| `net/mqtt_client.cpp` | subscribe `update/sha256`, cache it, refuse `install` when it is malformed | malformed hash must fail closed |
| `spec/mqtt.json` | the new topic above | additive, contract_version stays 1 |
| `test_mqtt_contract.py` | pin retained-ness and the "malformed hash fails closed" rule | — |

Hash verification happens **before** `Update.end(true)`: a chunk that does not match is a
failed install, and `Update.abort()` leaves the running firmware in charge — the same
guarantee ADR-011 already makes for a short image.

---

## 9. Acceptance criteria

Phase 1 is done when all of these hold:

1. `pio run -t size` reports the app slot as 4 MB and usage under 50 %.
2. `esptool.py read_flash 0x8000 0x1000 part.bin` shows two 4 MB app slots.
3. A build from tag `v1.0.2` carries `kFirmwareVersion == "1.0.2"`; CI fails if it does not.
4. The release publishes `firmware.bin` + `manifest.json`, and the recorded `sha256` matches
   the uploaded asset.
5. `mqtt_watch.py --manifest 1.0.2,<url>` still works (two-argument form), and the HA update
   entity turns **on**.
6. Install from the HA entity flashes the release image and the banner reports `2.9.0`.

Phase 2 adds:

7. An `https://` URL is accepted and flashed; an `http://` URL still works.
8. A deliberately corrupted image is refused by the hash check, and the board keeps running
   the previous version.
9. Peak heap during a TLS install is recorded and leaves headroom above the watchdog margin.

---

## 10. Open questions

| Question | Blocks | How to close |
|---|---|---|
| ~~Is the current build really at 88 % in a 1.31 MB slot?~~ **Answered 2026-11-12: no — 34.7 % of 3.19 MB.** | — | closed by reading the partition table and the app image off the board (§1) |
| ~~Does this module really carry PSRAM?~~ **Answered 2026-11-12: yes, 8 MB Octal.** | — | closed: `PSRAM=opi` → banner `8386279 bytes` |
| Does HA compare versions as strings (the spec's claim) or parse them? | the 2.10.0 release | one bench test; then fix the note either way |
| Is a public image host needed at all, or is a LAN mirror enough? | phase 2 go/no-go | answer depends on whether releases are shared with anyone outside the household |

---

## 11. What the flasher enforces today (measured 2026-11-28)

This is the shipped behaviour, not a design. Everything below came out of an end-to-end rehearsal:
1.41 MB served over the LAN, fetched, written, validated, and the board switched slots twice in
one evening.

### What it verifies about the image (1.1.0)

The allowlist answers *where* an image may come from. It does not answer *which* image arrived -
a release host can serve the wrong file, and the URL itself arrives over a broker whose only
credential is a password. So the command takes an optional digest:

```
btwh/<id>/ota  →  http://host:8000/app.bin sha256=3f9a…   (64 hex characters)
```

The image is hashed as it streams in; a mismatch calls `Update.abort()` before the slot is marked
bootable, so the running firmware stays in charge and the next boot goes to the partition that is
known to work. Without a digest the install proceeds and the log says `installing without a content
hash` - a deliberate allowance for older publishers, not a quiet default.

A malformed digest is **refused**, not ignored: 63 characters, a stray non-hex byte or a different
option name all fail closed. A verification step that silently does not apply is worse than none,
because it looks like it happened.

<<<<<<< Updated upstream
=======
### A mirror on the Home Assistant box (works when nobody is home)

The flasher only speaks plain HTTP, so the one always-on machine on the LAN is the natural mirror.
Measured 2026-11-29 on this installation: Home Assistant answered on **port 80**, not 8123, and
served `/config/www` at `/local/`. Confirm both before writing the command - and use an address the
bridge can actually resolve (an IP, or a name its DNS knows; mDNS names are not resolved by the
flasher).

```bash
# once, on the machine that runs Home Assistant (Samba share "config" works too)
mkdir -p /config/www/btwh
cp app.bin /config/www/btwh/

# once, on the bridge's console - persisted in NVS, survives reboots
otahost <HA-host>
```

Then the update is one MQTT publish, from anywhere that can reach the broker:

```
btwh/<id>/ota →
  https://github.com/<owner>/<repo>/releases/download/v1.3.0/app.bin
  http://<HA-host>/local/btwh/app.bin
  sha256=f1f992f2...
```

The first source is refused on this firmware (TLS disabled, see below) and the second installs it:
measured, the board went from uptime 3203 to 27 with the version unchanged, which is what an
in-place reinstall looks like.

**Test the negative case too.** Move the file away and repeat: the install must fail and the uptime
must keep climbing. Without that check, "it rebooted" is not evidence that the mirror was used -
a reboot also happens for reasons nobody wants.

### Several mirrors, tried in order (1.3.0)

A single hard-coded release URL assumes two things that are not true from a home network in
China: that the host is reachable, and that it is fast. The command now takes up to three URLs:

```
btwh/<id>/ota → http://homeassistant.local:8123/local/app.bin \
                http://bucket.oss-cn-hangzhou.aliyuncs.com/btwh/app.bin \
                https://github.com/<owner>/<repo>/releases/download/v1.3.0/app.bin \
                sha256=<64 hex>
```

Tried left to right, stopping at the first that verifies. Order is the caller's preference; the
release host conventionally goes last because it is always correct but not always reachable.

Why trying several is safe: the digest applies to every source. A mirror serving a different image
is refused by the hash, not trusted because it answered. Without that property, fallback would be
a way to get the wrong firmware installed.

This is the pattern the comparable projects use - Tasmota's device fetches from a plain-HTTP host
(`ota.tasmota.com`) with `OtaUrl` pointing anywhere, while GitHub stays the source of truth. The
release pipeline here already attaches checksums; mirrors only change where the bytes come from.

>>>>>>> Stashed changes
### HTTPS: not yet, and why (open P0)

1.2.0 accepted `https://`; 1.2.1 made the command buffer big enough to carry it. The first real
https command panicked the board:

```
[MQTT] ota: https://github.com:443/netsafe-cn/btwh-bridge/releases/download/v1.2.1/app.bin (with sha256)
Guru Meditation Error: Core  1 panic'ed (Unhandled debug exception).
Backtrace: 0x4037d3aa:0x3fcea2d0 0x40376506:0x3fcea310 ... 0x420364f4:0x3fcec140
rst:0xc (RTC_SW_CPU_RST)
```

It restarts, the running image is untouched (the panic happens before anything is written), and the
boot guard is not even involved. But a remote command that can put the device into a panic loop is
not acceptable when nobody is at home to power-cycle it, so 1.2.2 refuses https with a log line
and the parser keeps the scheme so the refusal can name the cause.

What is known: the fault is inside the TLS client path, immediately after the command is accepted;
free heap at the time was ~144 KB with a 102 KB largest block. What is not known: whether the
handler passes a malformed client to `HTTPClient`, whether mbedTLS allocates a buffer larger than
the largest free block, or whether the redirect path re-enters a client that is already closed.
The next step is a bench session with `CONFIG_MBEDTLS_DEBUG` and a heap trace, not another blind
attempt - every attempt costs a reboot on a device that is supposed to be running.

Until then: remote update means a plain-HTTP mirror. The extra allowlist entry is persisted in
NVS, so one `otahost <ip>` survives reboots and a server on the LAN is enough.

### Reaching the release without anybody present (1.2.0)

The artifacts live on a host that serves nothing but https, and until 1.2.0 the flasher spoke only
plain http - so a release could be built and published and still be unreachable from the device,
which is not a theoretical problem when the owner leaves the house for a week.

The command now takes `https://` and the flasher uses a TLS client, following the redirect GitHub
answers with a signed asset URL. Certificate validation is deliberately skipped: nobody is
available to refresh a pinned root when it expires, and the digest in the same command is what
makes the image trustworthy. TLS here is reachability; the hash is authenticity.

```
btwh/<id>/ota → https://github.com/<owner>/<repo>/releases/download/v1.2.0/app.bin sha256=<64 hex>
```

That one line is the whole remote-update story: a tag builds the release, and the device fetches
it from anywhere on the internet with no LAN mirror, no serial console and no laptop in the house.

### Where it will download from

Four release hosts are compiled in. Anything else is refused **before a socket is opened**:

```
[OTA] x refused host '192.0.2.10': not a release host
```

`otahost <host>` adds one extra entry and `otahost off` clears it, persisted in NVS. It exists
because a URL arriving over an anonymous broker must not be able to point the flasher anywhere -
and because the machine rehearsing the update is not on GitHub. It is set from the serial console,
which already means physical access, so the trust argument for the allowlist is unchanged.

### What happens if the image is bad

The bootloader does **not** implement rollback here. Measured by reading `otadata` straight after
a swap:

```
sector 1: ota_seq=2  state=VALID      <- no PENDING_VERIFY phase at all
```

`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` in `esp32s3-libs/3.3.12/sdkconfig` configures the
prebuilt *libraries*, not the bootloader that is flashed. So `esp_ota_mark_app_valid_cancel_rollback()`
is decorative on this core, and an image that writes cleanly, boots, and then never reaches the
broker would have stayed on the device until somebody found a USB cable.

`net/boot_guard.cpp` supplies that missing net in the application:

| Step | What happens |
|---|---|
| `install()` succeeds | guard armed, naming the slot it wrote |
| each boot of that slot | attempt counter incremented |
| no MQTT CONNACK within 120 s | the board restarts, which counts the next attempt |
| fourth boot (`attempts > 3`) | `esp_ota_set_boot_partition(<other slot>)` and restart |
| CONNACK arrives | disarmed; the image is declared good |

Two deliberate choices:

- **Health is a CONNACK**, which cannot tell "this image is broken" from "the broker is down".
  Bounded instead of clever: three attempts, about six minutes, on a device that is idle anyway.
- **The switch-back checks for the image magic byte first.** A board whose second slot was never
  written would otherwise have the bootloader pointed at an empty partition - trading a booting
  device for a silent one.

Verified the hard way: armed, then the broker was pointed at a blackhole address so health could never
arrive. Three timeouts, then `switching back to app0`, and the board ran the other slot.

### What this does not cover

- Two slots holding the same broken build (two OTA pushes in a row) - the second switch is a
  no-op. Nothing to fall back to.
- A power cut inside the 120 s window counts as a failed attempt. Three of those and a good image
  rolls back; the counter is deliberately simple rather than trying to classify reset reasons.
