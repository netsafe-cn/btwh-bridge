# Supported devices

**One heater has been tested end to end.** Everything else on this page is an inference, and the
point of writing it down is that the failure mode of guessing is quiet: a bridge that finds the
device, pairs, logs in, and then publishes values that are wrong rather than absent. That costs an
evening to diagnose, because every step before the data looks correct.

| Device | Advertised module name | Status | Evidence |
|---|---|---|---|
| Bosch **Therm 4800i S** | `BTWH-001-…` | **Verified** | paired, logged in, A0 stream decoded and cross-checked against the panel, setpoint round-trip, 26 entities published to Home Assistant. Golden vectors in `spec/protocol_vectors.json` were captured from this unit |
| Other Bosch gas heaters carrying a `BTWH-` module | `BTWH-…` | **Untested** | the firmware will find and connect to them - it matches on the name prefix, not the model. Whether the frame layout, command set and appliance type are the same is **unknown** |
| Bosch appliances without a `BTWH-` module | — | **Not supported, not attempted** | the scan filter ignores anything that does not advertise `BTWH-`; the bridge never connects to it |

## What "untested" means in practice

Not "probably fine". Specifically: three things are assumed and none has been checked on a second
device.

1. **The frame obfuscation key.** Recovered from the vendor app (`docs/BLE_PROTOCOL.md` §3). One
   app, one key constant, no per-model table — which suggests a shared key but does not prove it.
2. **The A0 field layout.** Offsets were calibrated against this heater's frames. A different
   firmware revision could move a field, and the result would be plausible-looking numbers, not an
   error.
3. **The login exchange.** `A2/07` and `A2/08` are understood for this appliance family; a device
   with a different security policy would simply refuse, which at least fails loudly.

## Turning an untested row into a verified one

You do not need to send hardware. One capture answers all three questions above.

```text
1. Serial console:  raw on          (or: python python/collector.py --minutes 1)
2. Copy 3-5 consecutive A0 frames, as hex.
3. First nine plaintext bytes are 7b 7b 21 00 …  - XOR the captured bytes with them to get the
   key. 1ag3.-fs7 means the same protocol; anything else means a different one (worth reporting).
4. Note the appliance type if your panel shows a model number, and the module's advertised name.
5. Open an issue with the template and paste the frames.
```

If the key matches and the login succeeds but the numbers are wrong, that is the interesting case:
the offsets differ, and one comparison against your panel is enough to map them.

## Devices this project does not intend to support

Anything that is not a Bosch gas water heater with a `BTWH-` module. The protocol here is specific
to one appliance family, it was recovered for repair of devices their owners already have, and
extending it to other product lines would mean starting the reverse engineering again.
