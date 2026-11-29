# Development environment

Everything needed to build, flash and verify this project on a machine that has never seen it.
For what the device *does*, read [`GETTING_STARTED.zh-CN.md`](GETTING_STARTED.zh-CN.md); for how
the code is organised, [`ARCHITECTURE.md`](ARCHITECTURE.md).

---

## 1. Host side (tests, generators, Home Assistant tooling)

```bash
python -m pip install -r requirements-dev.txt
python run_tests.py          # 279 pass, 1 skipped as platform-specific
```

`bleak` is a hard dependency even for the tests that never touch Bluetooth: `python/bosch_api.py`
imports it at module level, so a missing `bleak` fails the whole suite at import time - including
`test_firmware_contract.py`, which only reads files.

The generators are checked in CI, and you can run the same check locally:

```bash
python firmware/bridge/tools/gen_ha.py --check      # also gen_mqtt.py, gen_vectors.py
```

They read `spec/mqtt.json` and rewrite the C++ headers under `firmware/bridge/src/net/`. **Never
hand-edit a generated file** - CI fails on the diff, and the next regeneration silently reverts it.

---

## 2. Firmware

```bash
python firmware/bridge/tools/gateway_cli.py --build --clean   # compile (~15 min cold)
python firmware/bridge/tools/gateway_cli.py --flash           # compile, flash, open the console
python firmware/bridge/tools/gateway_cli.py                   # console only, no rebuild
```

`--clean` is not optional after a header change: arduino-cli caches per translation unit and a
stale object tree produces a mixed build that links and then misbehaves.

| Component | Version | Why it is pinned |
|---|---|---|
| arduino-cli | ≥ 1.0 | on `PATH`, or at `firmware/bridge/toolchain/` (not committed) |
| arduino-esp32 | **3.3.12** | the 2.x line cannot compile this tree; neither can this tree compile there |
| NimBLE-Arduino | **2.5.2** | 2.x changed the security callbacks, the notify shape and both timeout units |
| FQBN | `esp32:esp32:esp32s3:FlashSize=16M,PartitionScheme=default_8MB,PSRAM=opi` | `FlashSize=16M` alone falls back to the 4 MB `default` scheme |

**Which core is installed is decided by an arduino-cli config, not by the repository.**
`toolchain/` is gitignored (it holds a ~1 GB toolchain), so `gateway_cli.py` uses
`toolchain/arduino-cli.yaml` **if that file exists on this machine**, and otherwise falls back to
the `arduino-cli` on `PATH` with whatever data directory that one is configured for. Point
`BTWH_CONFIG` at a different config to switch stacks.

That indirection has a failure mode worth knowing: a machine can have two data directories, and
the config silently decides which one compiles. On this development machine `arduino-cli.yaml`
named the retired 2.0.17 stack until 2026-11-29, so a plain `--build` compiled a tree that
requires 3.x against 2.0.17 and reported `esp_task_wdt_deinit` missing plus a Preferences version
mismatch - errors that read like source problems and are not. The same file now names the 3.3.12
stack.

A second half of the same mismatch: `--libraries` follows `directories.user` in that config, not
the scratch workspace. When they disagree, the build links the wrong NimBLE against the core and
exits 5 without a message. `gateway_cli.py` now reads the user directory from the config it was
handed.

On a fresh machine, install the pinned versions into whatever data directory that arduino-cli
uses (`arduino-cli core install esp32:esp32@3.3.12`, `arduino-cli lib install
NimBLE-Arduino@2.5.2`) and ignore everything above.

The build workspace defaults to `~/esp` (override with `BTWH_WORK`) and deliberately lives
**outside** the repository: Windows `CreateProcess` has a path length limit and the toolchain
contains very long header names. `gateway_cli.py` materialises a sketch around `src/` there.

Full detail, including the FQBN schemes that silently do the wrong thing, is in
[`../firmware/bridge/README.md`](../firmware/bridge/README.md) §8.

---

## 3. Talking to the device

The console is at **115200** on the CH343 bridge. Do not hard-code a COM number: `gateway_cli.py`
finds the port by VID/PID (`1A86:55D3`), which survives replugs and machine changes.

The command list is in [`GETTING_STARTED.zh-CN.md`](GETTING_STARTED.zh-CN.md) §7. The ones used
while developing:

| Command | Use |
|---|---|
| `status` | one screen: phase, link, A0 counters, Wi-Fi, broker, OTA guard |
| `go` | reconnect with the stored pairing code (no re-pairing) |
| `selftest` | golden protocol vectors, on the board |
| `wififorget` | forget the network only, reopen the hotspot; keeps broker and pairing code |
| `portal` | open the settings page on demand (LAN page when online, hotspot when not) |
| `otahost <host>` | add one host to the OTA allowlist (`otahost off` clears it) |

**Serial reset trap.** The auto-download circuit wires DTR to GPIO0. A script that opens the port
and leaves DTR asserted holds the chip in `boot:0x0 (DOWNLOAD)`, which looks exactly like a dead
board: zero bytes on the console. Release both lines and pulse RTS instead:

```python
s = serial.Serial('COM3', 115200, timeout=0.3)
s.dtr = False; s.rts = False; time.sleep(0.2)
s.rts = True;  time.sleep(0.15)          # EN low
s.rts = False                            # boot the application
```

---

## 4. Verifying a change

| Question | Command |
|---|---|
| Is the logic and the contract still intact? | `python run_tests.py` |
| Do the generated files still match `spec/mqtt.json`? | `gen_ha.py --check` (and `gen_mqtt`, `gen_vectors`) |
| Does the firmware compile? | `gateway_cli.py --build --clean` |
| Is the protocol stack right on the chip? | console `selftest` |
| Is the deployed device healthy? | `python _soak/daily.py` (Home Assistant REST, no cable needed) |

CI runs eight jobs per push: four platform combinations of the regression suite, a run without a
BLE runtime, the directory-boundary check, the credential scan, and one firmware compile.

---

## 5. Where things are

| Path | Contents |
|---|---|
| `firmware/bridge/src/proto/` | frame codec, checksum, escaping. **No Arduino** - host-testable |
| `firmware/bridge/src/net/` | radio and sockets: Wi-Fi, MQTT, OTA, portal, boot guard, log ring |
| `firmware/bridge/src/app/` | session state machine, NVS config, retry ladder |
| `firmware/bridge/src/ble/` | NimBLE wrapper |
| `spec/mqtt.json` | the contract: topics, entities, units. Generated files come from it |
| `python/` | host-side tests, contract tests, Home Assistant helpers |
| `_soak/` | stability-run recorder and the daily check (outside the repository) |
