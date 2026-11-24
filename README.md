# evoaira100sg3tomqtt

EvoAir A100S G3 to MQTT. Reads the live values of an Acetec EvoAir A100S G3 ventilation unit (heat recovery,
with its own Modbus TCP interface) every interval, and publishes them to an MQTT broker as one JSON object: the
operating mode, the supply, exhaust and outdoor air temperatures, and the supply and exhaust fan capacities.

One of a small family of single-binary *tomqtt daemons (gqgmctomqtt, rtsptomqtt, p1metertomqtt, ...) that share a
common structure and config convention.

| | |
|---|---|
| this directory | the daemon (`evoaira100sg3tomqtt.c`, its config, service and Makefile) |
| [`modbus/`](modbus/) | the unit's Modbus research: its settings register map (211 registers, from the web interface's *Advanced settings* page), a read-only Node reader driven by the map, and the saved pages they came from (formerly the `acetec-evoair-modbus` repo, its history kept) |

## What it does

Every `interval` seconds, on the clock (60: at :00 each minute), it connects to the unit, reads its live values one
register at a time, disconnects, and publishes them to `mqtt-topic`. Not retained. A value whose read fails is
`null`; if the unit can't be reached (or three reads in a row fail) nothing is published that time. A line is logged
when the unit stops answering, and when it answers again; with `debug=true`, each message.

Read-only: nothing is ever written to the unit.

## The registers

The unit's properties are numbered in its web interface (property id); the property id is the 0-based Modbus
holding register (FC 03), slave/unit id 1 (see [`modbus/README.md`](modbus/README.md)). Its settings are mapped in
[`modbus/registers.csv`](modbus/registers.csv); its live values are its `Measure.*` properties, 1100–1208, listed with
their units and labels in the saved cloud data-log page, [`modbus/datalog.html`](modbus/datalog.html). The ones published:

| member | register | property | value |
|---|---|---|---|
| `mode` | 1100 | `Measure.op_mode.current` (Driftläge) | label (see below) |
| `mode_extra` | 1101 | `Measure.op_mode.second` (Driftläge Extra) | label (see below) |
| `temperature_supply` | 1110 | `Measure.temp.tl` (Tilluft) | °C, signed, register ×10 |
| `temperature_exhaust` | 1111 | `Measure.temp.fl` (Frånluft) | °C, signed, register ×10 |
| `temperature_outdoor` | 1112 | `Measure.temp.ul` (Uteluft) | °C, signed, register ×10 |
| `capacity_supply` | 1150 | `Measure.fan.tl_perc` | % |
| `capacity_exhaust` | 1160 | `Measure.fan.fl_perc` | % |

`mode`: Standby, Stop, Economy, Comfort, Forced, Overpressure Time, Forced Time, External Fire, External Stop,
External Economy, External Comfort, External Forced, External 1, External 2, Timer Off, Timer Economy, Timer Comfort,
Timer Forced, Timer External 1, Timer External 2, Timer Economy AirQ, Timer Comfort AirQ, Timer Forced AirQ (0..22).

`mode_extra`: Off, Defrost, Keep Warm, Freeze Protection, Cool Recovery, Free Cooling, ReserveRun, Moisture reduction,
Winter Mode, De-icing, VVX Check, Startup, Presence (0..12).

A value the unit reports outside these lists is published as its number.

Reads are one register at a time on purpose: the unit fails a block read that spans an address it doesn't implement
(Modbus exception 2, *Illegal data address*).

## Build

Single C source (`evoaira100sg3tomqtt.c`) with headers in `include/`; libmosquitto and libmodbus.

    make install-dev        # the build dependencies (libmosquitto-dev, libmodbus-dev)
    make                    # native build
    make armhf              # cross-compile for 32-bit ARM (armhf)
    make format             # clang-format the source
    make test               # build and run against the local .cfg, with debug
    make clean

## Install

**Host-specific config convention:** the Makefile installs `evoaira100sg3tomqtt.<hostname>.cfg` if it exists,
otherwise falls back to the generic `evoaira100sg3tomqtt.cfg`.

    make install            # binary -> /usr/local/bin/evoaira100sg3tomqtt
                            # config -> /etc/default/evoaira100sg3tomqtt
                            # unit   -> evoaira100sg3tomqtt.service (enabled, started)
    make restart

## Configuration

Every setting is a config-file `key=value` **and** an equivalent `--key value` command-line flag.
`--config <file>` selects the file (default `evoaira100sg3tomqtt.cfg`).

| key | default | meaning |
|---|---|---|
| `mqtt-server` | `mqtt://localhost` | broker URL |
| `mqtt-client` | `evoaira100sg3tomqtt` | client id (prefix) |
| `mqtt-topic` | `sensors/evoair` | topic to publish to |
| `evoair-host` | `evoair.local` | the unit: a name (resolved each time, so an mDNS name that follows it works) or an IP |
| `evoair-port` | `502` | its Modbus TCP port |
| `evoair-unit` | `1` | its Modbus unit (slave) id |
| `interval` | `60` | seconds between reads |
| `debug` | `false` | each message, and each failed read |

## Output (MQTT)

```
$ mosquitto_sub -v -t 'sensors/evoair'
sensors/evoair {"ts":1795543230,"mode":"Forced","mode_extra":"Off","temperature_supply":5.2,"temperature_exhaust":12.4,
  "temperature_outdoor":-2.0,"capacity_supply":90,"capacity_exhaust":83}
```

## License

CC BY-NC-SA 4.0 — see [LICENSE](LICENSE).
