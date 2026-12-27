# Releasing

How a change becomes a version, and what has to be true before the number moves.

This exists because of one specific failure: **1.0.0 was published while the default build config
still named a retired toolchain.** CI was green — CI installs its own core — and nothing checked
the path a person actually runs. The rules below are the ones that would have caught it.

---

## 1. Versions

[Semantic Versioning](https://semver.org/), with the repository as the only place a version is
decided. `kFirmwareVersion` is the single source; `gen_ha.py` publishes it to Home Assistant, and
CI fails if the banner and the tag disagree.

| Change | Version | May it alter behaviour? |
|---|---|---|
| bug fix, no contract change | **patch** (1.0.x) | only the bug |
| backwards-compatible feature | **minor** (1.x.0) | yes, additively |
| breaking change to the MQTT contract | **major** (x.0.0) | yes, and `contract_version` in `spec/mqtt.json` must move with it |

`CHANGELOG.md` follows [Keep a Changelog](https://keepachangelog.com/): entries are written for
whoever runs the bridge, not transcribed from `git log`.

The MQTT contract is frozen at v1 (`spec/mqtt.json` `status: released`, 2026-12-27), so the
"breaking change" row above is no longer hypothetical: a breaking contract change moves
`contract_version` and publishes both forms for one major cycle.

**During a stability run, patches accumulate instead of shipping.** A patch that is worth a flash
is worth resetting the soak clock for; one that is not worth the reset is not worth the flash.

---

## 2. What "done" means

Five levels, and they are not interchangeable. A release needs level 4.

| Level | Evidence |
|---|---|
| 1. source changed | the diff |
| 2. compiles | `gateway_cli.py --build`, and CI's firmware job |
| 3. tests pass | `python run_tests.py` — all of it, every change |
| 4. runs on the board | serial log or HA state from the flashed image |
| 5. the user confirms | the person who wanted it says it works |

Level 3 is a full run, not a subset. The suite is a few seconds; the alternative is discovering a
contract break on a heater.

---

## 3. Before the number moves

```bash
python firmware/bridge/tools/gateway_cli.py --doctor   # core + NimBLE are the pinned pair
python run_tests.py                                    # every time, not just before releases
```

- [ ] `--doctor` prints `core 3.3.12 ok` and `NimBLE 2.5.2 ok`
- [ ] `run_tests.py` green, including the C++ suites (CI runs those; locally they skip without a
      compiler, so CI is the authority on them)
- [ ] CI green on the exact commit being tagged
- [ ] `CHANGELOG.md` has the section, written for a reader who owns the device
- [ ] `gen_ha.py --check` and the other generators are clean
- [ ] the tag is **annotated**, and its message says whether this release is **deployed** or
      **built only** — a tag that implies an install which never happened is worse than no tag
- [ ] pushing the tag starts `release-build.yml`; the images and `toolchain.txt` appear on the
      release, not in someone's build directory
- [ ] if it was flashed: which board, which slot, the boot banner, and the soak start time

A release is published when the artifact is attached to the tag. A version that only exists on a
local disk is not a release.

---

## 4. Commits

[Conventional Commits](https://www.conventionalcommits.org/): `type(scope): why`, where the body
explains the decision rather than restating the diff.

- **One reason per commit.** Tests, a rename and a version bump in one commit cannot be reviewed
  or reverted separately.
- **Sign off** (`git commit -s`): DCO — you have the right to submit the code.
- **Name the machine assistance** when it was substantial: `Co-authored-by:` in the trailer. Not
  for credit, for traceability — a reader should be able to tell which reasoning was verified
  against hardware and which was generated.
- **Report honestly what was and was not verified.** "Compiled" is not "ran".

## 5. Branches

- `main` accepts changes through **pull requests only**, with CI green. Even a solo maintainer:
  the PR is the record of what changed and why.
- **No force-push to `main`.** If a push fails, stop and reconcile; rewriting published history to
  get past a flaky network trades an audit trail for a convenience.
- Work happens on a branch; tags are cut from `main` after merge.
- A patch release is a branch off `main`, a PR back, a tag after merge.

## 6. When something is already wrong

Rollback of a boot partition is the boot guard's job (`docs/OTA.md` §11), not a person's. For
releases: mark the bad version in `CHANGELOG.md`, ship the smallest patch that fixes it, and say
in the tag what it fixes. Do not delete a tag that was ever attached to a device — someone is
running it.
