# Acetec EvoAir A100S G3 — Modbus TCP register map & reader

Read-only tooling for the EvoAir / Acetec HRV unit over **Modbus TCP**. Part of
[evoaira100sg3tomqtt](../README.md): the daemon at the top level publishes the unit's live values to MQTT; this
directory is the register map and a reader.

- Device: `192.168.0.125` (on the LAN as `evoair.local`), port `502`, **unit/slave id `1`**, **holding registers** (FC 03).
- MAC `80-1f-12-76-a8-d2`, cloud namespace `acetec` (evocloud equipment 288).

## Address mapping (verified live 2026-07-21)

```
web "Property ID"  ==  Modbus 0-based protocol address  ==  what modbus-serial uses
mbpoll -r <ref>    ==  property_id + 1        (mbpoll uses 1-based references)
```

e.g. `Fan.LimitSpeed` is property id **105** → `readHoldingRegisters(105, 1)` → `mbpoll -r 106`.
Confirmed against the old note (`mbpoll -r 114` == property 113 == 46) and live reads that
match the saved page snapshot exactly (105=100, 113=46, 200=Auto, 210=20°C, 211=21°C).

## Files

| file | what |
|---|---|
| `advanced.html` | saved "Advanced settings" web page — the source of truth for the map |
| `datalog.html` | saved cloud data-log page — **cloud timeseries only, ignored** for the map |
| `registers-parser.js` | parses `advanced.html` → `registers.json` + `registers.csv` |
| `registers.csv` | the register map (spreadsheet-friendly) |
| `registers.json` | the register map (used by the reader) |
| `evoair-read.js` | **read-only** Modbus client driven by the map |

## Register count: 211 (not 219)

The browser shows *"Showing 1 to 219 of 219 entries"* because DataTables counts every
`<tbody>` row, which includes the **8 group-header rows** (Fan, Temperature, Sensors,
Functions, Locks, Alarm settings, System settings, Various). **211 real registers + 8
headers = 219.** No registers are missing; the map has all 211.

## CSV columns

`group, property_id, modbus_addr, mbpoll_ref, name, label, unit, datatype, writable,
scale, min, max, default, value_snapshot, enum, description`

- `modbus_addr` = 0-based address to use in code (== `property_id`).
- `mbpoll_ref`  = `property_id + 1` (for `mbpoll -r`).
- `scale` = `raw / scale == human value`. `min`/`max`/`default`/`value_snapshot` are in
  human units; the raw Modbus register holds `human * scale`. See **Scaling** below.
- `enum` = `value=label|value=label…` for dropdown registers.
- `value_snapshot` = the value shown on the page when it was saved (not live).

## Reader usage (read-only — never writes)

```
node evoair-read.js Fan.LimitSpeed          # one register by name
node evoair-read.js 'Fan.*'                 # glob by name prefix (quote it)
node evoair-read.js --group Temperature     # every register in a group
node evoair-read.js --id 105 --id 200       # by property id
node evoair-read.js --all                   # every register (211)
node evoair-read.js --list [filter]         # print the map only, no device access
node evoair-read.js --group Fan --json      # JSON output
```
Options: `--host 192.168.0.125 --port 502 --unit 1 --timeout 1500`.

Reads are issued **one register at a time** on purpose: the map is sparse, and a block read
spanning an unimplemented address makes the gateway fail the whole block with
*Illegal data address*.

## Registers not readable over Modbus (31 of 211)

180 of the 211 registers read cleanly. The other **31 return Modbus exception 2 —
"Illegal data address"**. They exist in the web property database (so they appear in the
CSV/JSON) but are not exposed over the Modbus interface on this unit/firmware. `evoair-read.js`
reports each one individually and keeps going; there is nothing to fix.

They fall into four categories, all of which you'd expect to be blocked:

**Security / write-only actions** (not readable by design)
- `1030  Various.Auth.Pin1`
- `1031  Various.Auth.Pin2` — access PINs.
- `5300  System_settings.Restore.Fan`
- `5301  System_settings.Restore.Temperature`
- `5302  System_settings.Restore.Sensors`
- `5303  System_settings.Restore.Functions`
- `5304  System_settings.Restore.Locks`
- `5305  System_settings.Restore.Alarm_settings` — these are "restore to defaults"
  *triggers* (write-only actions), not stored values, so there is nothing to read.

**Network configuration** (18 registers, `5200–5217`) — managed by the controller's own
IP stack, not surfaced on the Modbus map:
- `5200  System_settings.Network.Enable`
- `5201  System_settings.Network.Get_ip_from`
- `5202–5205  System_settings.Network.Static.ip_addr.{a,b,c,d}`
- `5206–5209  System_settings.Network.Static.netmask.{a,b,c,d}`
- `5210–5213  System_settings.Network.Static.gw_addr.{a,b,c,d}`
- `5214–5217  System_settings.Network.Static.dns_addr.{a,b,c,d}`
  (each IPv4 address is split into four octet registers `.a/.b/.c/.d`.)

**Hardware-variant-dependent** — only meaningful if that motor type is fitted:
- `106  Fan.Ppr` — pulses per revolution.
- `475  Functions.Type.Motor`
- `476  Functions.Type.SMC.Max_RPM`
- `477  Functions.Type.SMC.Irun`
- `478  Functions.Type.SMC.Direction` — stepper/SMC motor parameters.

All 31 return the same exception (2, Illegal data address); the rest read fine.

## Scaling

Some registers store their value as an integer **×10** of what the UI shows. There is no
metadata on the page that declares this, so it was inferred by **comparing live Modbus reads
against the values rendered in `advanced.html`** (`raw == UI × 10`). The parser records the
result in the `scale` field, and `evoair-read.js` divides by it, so reads already show the
human value.

Four registers are ×10 (everything else is `scale 1`):

| id | name | UI shows | raw Modbus | scale |
|---|---|---|---|---|
| 205 | `Temperature.NZ_Cold` | 2 | 20 | ×10 |
| 241 | `Temperature.Heat.AfterHeatEVB.EVB_Hyst` | 0.5 | 5 | ×10 |
| 314 | `Sensors.Pressure.Sensor.K_Factor` | 40 | 400 | ×10 |
| 315 | `Sensors.Pressure.Regl.P_Band` | 10 | 100 | ×10 |

`EVB_Hyst` is the giveaway: its HTML value is fractional (`0.5`), which is impossible for a
16-bit integer register unless it is scaled — the parser detects that case automatically from
the decimal. The other three read as plain integers in the UI, so they are pinned via a small
documented override list (`SCALE_OVERRIDES`) in `registers-parser.js`. Caveat: the 31 unreadable
registers can't be checked this way, so their scale defaults to 1.

## Other caveats

- **Signed values**: registers whose declared `min` is negative are decoded as signed 16-bit
  (e.g. the FRT setpoints and `PreHeat_TempAct` read `-2`, `-15`; raw `65534`, `65521`).
- **Timestamps / counters** like `Various.Service.Last` are device-specific encodings, not
  plain scaled integers — treat their raw values with care.
- Writing is intentionally not implemented yet.
