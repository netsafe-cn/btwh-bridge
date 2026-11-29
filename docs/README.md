# Documentation index

Five documents are reference, one is a contract, one is a dated record. This page says which is
which, so nobody has to infer it from filenames.

## Start here

| You are | Read |
|---|---|
| Installing and running the bridge | [`GETTING_STARTED.zh-CN.md`](GETTING_STARTED.zh-CN.md) |
| Building or debugging the firmware | [`SUPPORTED.md`](SUPPORTED.md) | Which heaters were tested, which are assumptions, and what one capture from your device would answer | anyone with a different model |
| [`DEVELOPMENT.md`](DEVELOPMENT.md) |
| Reading or changing the code | [`ARCHITECTURE.md`](ARCHITECTURE.md) |

## Reference (authoritative - if code and doc disagree, the doc wins and the code is wrong)

| Document | Covers | Audience |
|---|---|---|
| [`BLE_PROTOCOL.md`](BLE_PROTOCOL.md) | The reverse-engineered protocol: framing, escaping, login exchange, A0 layout, fault codes. Field offsets are calibrated against real hardware | anyone reimplementing the client |
| [`MQTT.md`](MQTT.md) | Topics, retained rules, availability, the discovery payloads | anyone integrating with the bridge |
| [`API.md`](API.md) | The host-side Python interface contract. Additive changes only | anyone using `python/bosch_api.py` |
| [`OTA.md`](OTA.md) | Update path, release-host allowlist, `otahost`, the boot guard, flash layout, release pipeline. §11 is what ships today, measured | anyone releasing firmware |
| [`ARCHITECTURE.md`](ARCHITECTURE.md) | Layer boundaries and why they exist, ADRs, plus a dated log of what changed and what proved it | anyone touching the source |
| [`DEVELOPMENT.md`](DEVELOPMENT.md) | Toolchain versions, build/flash commands, the serial reset trap, what command verifies what | anyone with a fresh machine |
| [`REVIEW.md`](REVIEW.md) | The three kinds of review, the four questions a change answers, and what a one-maintainer review can and cannot enforce | anyone opening a PR |
| [`RELEASING.md`](RELEASING.md) | Version rules, what "done" means, the pre-tag checklist, commit and branch discipline | anyone cutting a release |

## Records (dated, not maintained)

| Document | Status |
|---|---|
| [`reviews/`](reviews/) | One record per periodic review, kept unedited; later corrections are made by the next review saying so |
| [`MIGRATION_CORE3.md`](MIGRATION_CORE3.md) | Written during the arduino-esp32 2.0.17 → 3.3.12 migration. Useful as a map of what the 2.x API changed; not a description of the current tree |
| [`ARCHITECTURE.md`](ARCHITECTURE.md) history table | One row per change of substance, each naming the evidence that justified it |
| [`../MEMORY.md`](../MEMORY.md) | Measured hardware facts and traps ("this bit us"), kept as an index rather than prose. Superseded items get marked, not silently deleted |
| [`../CHANGELOG.md`](../CHANGELOG.md) | Releases, Keep a Changelog format. The only place a version number is explained |

Diagrams live in [`diagrams/`](diagrams/) (SVG, light and dark, referenced from the README) and
board documents in [`hardware/`](hardware/).

## What is deliberately not in this repository

Working notes kept on the development machine instead of here: the APK analysis, the protocol
exploration log, code-review worksheets, the project memory file and - most importantly - any
"current status" or handover document.

The reason is the same in every case: they go stale in days, and a stale document that looks
authoritative is worse than no document. Current state lives in the CHANGELOG, the open issues and
the device itself. Anything that must survive belongs in one of the tables above.
