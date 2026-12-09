# evoaira100sg3tomqtt

EvoAir A100S G3 to MQTT. Reads the live values of an Acetec EvoAir A100S G3 ventilation unit (heat recovery,
with its own Modbus TCP interface) every interval, and publishes them to an MQTT broker as one JSON object: the
operating mode, the supply, exhaust and outdoor air temperatures, the supply and exhaust fan capacities, and whether
its ECO and winter functions are enabled. And, every few hours, its alarms, which it reports only to Acetec's cloud
(evocloud): it logs in there, reads the alarm list, and publishes it (see [The cloud's alarms](#the-clouds-alarms));
and, in the same login, its timers (see [The cloud's timers](#the-clouds-timers)).
And it takes requests over MQTT - its mode, ECO and winter set by name, the unit's registers read and written directly,
its values afresh, a cloud check now - which its command line tool, `evoair` (on its own, or in `huustool`), uses (see [Requests](#requests)).

One of a small family of single-binary *tomqtt daemons (gqgmctomqtt, rtsptomqtt, p1metertomqtt, ...) that share a
common structure and config convention.

| | |
|---|---|
| this directory | the daemon (`evoaira100sg3tomqtt.c`, its config, service and Makefile), and its tool (`evoair.js`) |
| [`modbus/`](modbus/) | the unit's Modbus research: its settings register map (211 registers, from the web interface's *Advanced settings* page), a read-only Node reader driven by the map, and the saved pages they came from (formerly the `acetec-evoair-modbus` repo, its history kept) |

## What it does

Every `interval` seconds, on the clock (60: at :00 each minute), it connects to the unit, reads its live values one
register at a time, disconnects, and publishes them to `<mqtt-topic>/state` (`evoair/state`; `evoair` until
2026-11-28 19:04). Retained (from 2026-11-30): a newcomer has the latest at once. A value whose read fails is
`null`; if the unit can't be reached (or three reads in a row fail) nothing is published that time. A line is logged
when the unit stops answering, and when it answers again; with `debug=true`, each message.

By itself it writes nothing to the unit, and it never sets or acknowledges anything in the cloud; a write to the unit is
only ever a request's (`modbus-write`, below). `<mqtt-topic>/status` is `online` while it runs, `offline` once it's gone
(its will) or stopped.

## The registers

The unit's properties are numbered in its web interface (property id); the property id is the 0-based Modbus
holding register (FC 03), slave/unit id 1 (see [`modbus/README.md`](modbus/README.md)). Its settings are mapped in
[`modbus/registers.csv`](modbus/registers.csv); its live values are its `Measure.*` properties, 1100–1208, listed with
their units and labels in the saved cloud data-log page, [`modbus/datalog.html`](modbus/datalog.html). The ones published,
and two of its settings:

| member | register | property | value |
|---|---|---|---|
| `mode` | 1100 | `Measure.op_mode.current` (Driftläge) | label (see below) |
| `mode_extra` | 1101 | `Measure.op_mode.second` (Driftläge Extra) | label (see below) |
| `temperature_supply` | 1110 | `Measure.temp.tl` (Tilluft) | °C, signed, register ×10 |
| `temperature_exhaust` | 1111 | `Measure.temp.fl` (Frånluft) | °C, signed, register ×10 |
| `temperature_outdoor` | 1112 | `Measure.temp.ul` (Uteluft) | °C, signed, register ×10 |
| `capacity_supply` | 1150 | `Measure.fan.tl_perc` | % |
| `capacity_exhaust` | 1160 | `Measure.fan.fl_perc` | % |
| `eco_mode_enabled` | 400 | `Functions.ECO.Mode` (ECO Mode) | `true` / `false` (a setting) |
| `winter_mode_enabled` | 455 | `Functions.WinterOperation.Mode` (Winter Mode) | `true` / `false` (a setting) |
| `cooling_boost_enabled` | 430 | `Functions.Cooling.Boost` (Cooling Boost) | `true` / `false` (a setting) |
| `cooling_recovery_enabled` | 435 | `Functions.Cooling.Recovery` (Cooling Recovery) | `true` / `false` (a setting) |
| `free_cooling_enabled` | 440 | `Functions.FreeCooling.OutdoorAir` (Free Cooling) | `true` / `false` (a setting) |
| `defrosting_enabled` | 450 | `Functions.Defrosting.Mode` (Defrosting) | `true` / `false` (a setting) |
| `timer_enabled` | 1016 | `Various.Mode.Timer` (Timer) | `true` / `false`: run by its timers (a setting; on, `mode` is theirs: `Timer Economy`, …) |

`eco_mode_enabled` and `winter_mode_enabled` are configuration, not state: profiles that drive what the unit does
(ECO with its ECO Temperature, 401; winter with its start temperature and fan offsets, 456-459), not a statement that
it's doing it now - `mode_extra` says that, e.g. `Winter Mode`. Turning winter mode on (2026-11-28) showed nowhere in
the cloud's status. What exactly they do isn't clear from Acetec's documentation: one for the installers.

`mode`: Standby, Stop, Economy, Comfort, Forced, Overpressure Time, Forced Time, External Fire, External Stop,
External Economy, External Comfort, External Forced, External 1, External 2, Timer Off, Timer Economy, Timer Comfort,
Timer Forced, Timer External 1, Timer External 2, Timer Economy AirQ, Timer Comfort AirQ, Timer Forced AirQ (0..22).

`mode_extra`: Off, Defrost, Keep Warm, Freeze Protection, Cool Recovery, Free Cooling, ReserveRun, Moisture reduction,
Winter Mode, De-icing, VVX Check, Startup, Presence (0..12).

A value the unit reports outside these lists is published as its number.

Reads are one register at a time on purpose: the unit fails a block read that spans an address it doesn't implement
(Modbus exception 2, *Illegal data address*).

## The cloud's alarms

The unit's alarms (its alarm settings number them, `Alarm_settings.*`, ids 1-23, each with a class A/B/C and a delay)
aren't in any Modbus register known: the unit reports them to Acetec's cloud, which lists them on the equipment's
*Alarms* page. So every `evocloud-interval` (10800: 3 h, on the clock from 00:00 UTC; and once at start), after that
minute's read, the daemon:

1. gets `<evocloud-url>/login/` for its form's `csrfmiddlewaretoken`, and posts it with `evocloud-email` and
   `evocloud-password` (a 302 away from the login page is in);
2. gets `<evocloud-url>/equipment/alarms/<evocloud-equipment>/` and reads its table: a row an alarm, with its number,
   level (`A-Larm`, `B-Larm`, ...), name, time and either the time it was acknowledged or a link to acknowledge it.
   With none listed the page has no table, and its *Alarms* tab no count (`Alarms <span class="label ...">N</span>`
   while any are): no table with no count is "none"; no table with a count is an error, so a changed page isn't
   taken for "none";
3. gets `<evocloud-url>/equipment/timers/<evocloud-equipment>/` and reads its timers (see
   [The cloud's timers](#the-clouds-timers));
4. gets `<evocloud-url>/logout/`.

Only those pages: never one of the page's links (its *Acknowledge*), never the cloud's control API. Cookies are held in
memory for the one check. evocloud.acetec.se sends its certificate without the intermediate that issued it (Certum DV
TLS G2 R39 CA; browsers fetch it themselves), so the daemon carries that one, trusted along with the system's roots
(`/etc/ssl/certs`) - verification stays on.

Published, retained (QoS 1), to `evocloud-topic` (`<mqtt-topic>/alarms`): every kind of alarm, `active` or not, so each
one clears on its own - a name the cloud lists that isn't among the kinds is added (remembered until a restart). `active`
counts the alarms; `listed`, the cloud's rows - an alarm raised again is listed again, each time, acknowledged or not.

```
evoair/alarms {"ts":1795888500,"ok":true,"active":1,"listed":1,"alarms":[{"id":1,"name":"Communication Disp.","active":false},
  ...,{"id":6,"name":"Fan Exhaust Air","active":true,"level":"B-Larm","time":"2026-11-28 21:14:18","acknowledged":null},
  ...,{"id":23,"name":"Communication Stepp.","active":false}]}
```

`time` and `acknowledged` are as the cloud shows them (the unit's clock: about 2.5 h fast in 2026-11). A check that
fails publishes `{"ts":...,"ok":false,"error":"login refused (HTTP 200)"}` instead. A line is logged when the alarms
change, when a check fails, and when one succeeds again. Off without a login (`evocloud-email`, `evocloud-password`)
or with `evocloud-interval` 0; at least 600 seconds apart.

## The cloud's timers

The unit's week (its timers: at a time, on a day or days, go to a mode - while it's run by them, `timer_enabled`,
Various.Mode.Timer, 1016) isn't in any Modbus register known either: the cloud keeps it, on the equipment's *Timers*
page. Each check reads that page too, in the same login: its table under the `Day(s)` heading, a row a timer - its
number, day(s), time, mode, and whether it's active (`Active`), then its edit link (never followed). A page without the
table but with its *New timer* button is "none"; one without either is an error.

Published, retained (QoS 1), to `evocloud-timers-topic` (`<mqtt-topic>/timers`), each as the cloud shows it - `days`
a day (`Saturday`), or `Weekdays`, `Weekends`, `All days`; `mode` `Economy`, `Comfort`, `Forced`, `Off`, ...:

```
evoair/timers {"ts":1796839968,"ok":true,"count":2,"timers":[{"number":1,"days":"Saturday","time":"14:35","mode":"Forced",
  "active":true},{"number":2,"days":"Saturday","time":"14:40","mode":"Economy","active":true}]}
```

They run on the unit's clock (set to the local time: `clock-interval`). A check that can't read them publishes
`{"ts":...,"ok":false,"error":"..."}` - the alarms' error, if the login failed; on its own, the alarms are still
published. A line is logged when the timers change, when they can't be read (the alarms read), and when they can be
again.

## Requests

`<mqtt-topic>/request` takes `{"id":"…","op":"…",…}`, answered on `<mqtt-topic>/response` with
`{"id","op","ok":true,"result":{…}}` or `{"id","op","ok":false,"error":"…"}` - the house's huustool protocol
(`include/request_linux.h`). They're served between the readings, on the daemon's own connection to the unit (it copes
badly with more than one client), within 0.1 s of arriving.

| op | takes | |
|---|---|---|
| `ping` | | name, host, uptime, and how the unit's Modbus and the cloud checks are doing (`link`) |
| `describe` | | the ops, their arguments, which write |
| `refresh` | | read the values now, publish them, and return them |
| `mode` | `mode`: `Stop`, `Economy`, `Comfort` or `Forced` (the panel's), or timed: `Overpressure Time`, `Forced Time` (for their timers, Functions.Over_Pressure_Timer_Time, 460: 15 min; Functions.Forced_Timer_Time, 461: 120 min; then back) | the operating mode chosen (Various.Mode.Current, 1010), read back, then the values read and published afresh: `{"register","value","readback","mode","state"}` (or `state_error`). Logged |
| `eco` | `on`: `true` or `false` | the ECO function (Functions.ECO.Mode, 400), likewise: `{…,"on","state"}`. Logged |
| `winter` | `on`: `true` or `false` | the winter function (Functions.WinterOperation.Mode, 455), likewise. Logged |
| `timer` | `on`: `true` or `false` | run by its timers or not (Various.Mode.Timer, 1016), likewise. Logged |
| `clock` | - | set the unit's clock to the local time now (as it is at the start and every `clock-interval`). Logged |
| `modbus-read` | `register` (+ `count`, up to 256), or `registers` (a list); `input: true` for FC 04 | each register one at a time: `{"register","value","signed"}`, or its `error` (an unimplemented one: `Illegal data address`). After a timeout it reconnects, so a late answer isn't taken for the next one's |
| `modbus-write` | `register`, `value` (-32768..65535) | a holding register (FC 06), read back: `{"register","value","readback"}`. Logged |
| `cloud-check` | | check the cloud's alarms and timers now, and publish them: `{"ok","active","listed","timers"}` (or `error`; `timers_error`) |

`requests=read` refuses the writes, `requests=none` takes no requests at all; `all` by default. A broker login, if
it has one: `mqtt-username`, `mqtt-password`.

## The tool: `evoair`

`evoair.js` - `huustool evoair <command>`, or on its own, `./evoair.js <command>` (after `npm install`):

    evoair [status]                         the daemon, the unit's Modbus, the cloud checks, the unit, any alarm
    evoair state                            its values, its timers and its alarms
    evoair alarms [--all]                   the alarms the cloud lists (--all: every kind)
    evoair timers                           the timers the cloud lists (day(s), time, mode; active or not)
    evoair mode [mode]                      the operating mode, or set it: stop, economy, comfort, forced
    evoair eco [on|off]                     the ECO function, or set it (econ too)
    evoair winter [on|off]                  the winter function, or set it
    evoair timer [on|off]                   its timers: run by them, or not
    evoair modbus-list [filter]             the register map (modbus/registers.json), no device access
    evoair modbus-read <register…>          by address, name, Fan.*, group:Fan (--input: FC 04)
    evoair modbus-write <register> <value>  a number in the map's units, or an enum's label (On, Off); checked against the
                                            map's range and labels (--force: anyway)
    evoair cloud-check                      have the daemon check the cloud now
    evoair ping | describe | refresh | request <op> key=value… | watch

A command that asks for one op is named as the op is, so help and describe agree (typed as two words, `modbus read`,
it's found too).

`make install` links it into `/usr/local/lib/huustool/`, where `huustool` finds it.

## Build

Single C source (`evoaira100sg3tomqtt.c`) with headers in `include/`; libmosquitto, libmodbus, libcurl and cJSON.

    make install-dev        # the build dependencies (libmosquitto-dev, libmodbus-dev, libcurl4-openssl-dev, libcjson-dev)
    make                    # native build
    make armhf              # cross-compile for 32-bit ARM (armhf)
    make format             # clang-format the source
    make test               # build and run against the local .cfg, with debug
    make clean

## Install

**Host-specific config convention:** the Makefile installs `evoaira100sg3tomqtt.<hostname>.cfg` if it exists,
otherwise falls back to the generic `evoaira100sg3tomqtt.cfg`. A host's config holds the evocloud login, so it isn't
committed (`evoaira100sg3tomqtt.*.cfg` is git-ignored), and it's installed 600.

    make install            # binary -> /usr/local/bin/evoaira100sg3tomqtt
                            # config -> /etc/default/evoaira100sg3tomqtt (600)
                            # unit   -> evoaira100sg3tomqtt.service (enabled, started)
                            # tool   -> /usr/local/lib/huustool/evoair.js (a link)
    make restart

## Configuration

Every setting is a config-file `key=value` **and** an equivalent `--key value` command-line flag.
`--config <file>` selects the file (default `evoaira100sg3tomqtt.cfg`).

| key | default | meaning |
|---|---|---|
| `mqtt-server` | `mqtt://localhost` | broker URL |
| `mqtt-client` | `evoaira100sg3tomqtt` | client id (prefix) |
| `mqtt-topic` | `evoair` | the topics' base: `<mqtt-topic>/state`, `/alarms`, `/status`, `/request`, `/response` |
| `mqtt-username` | (none) | the broker's login, if it has one |
| `mqtt-password` | (none) | its password (in the startup line only as `(set)`) |
| `requests` | `all` | `all`, `read` (the writes refused), `none` (no requests) |
| `evoair-host` | `evoair.local` | the unit: a name (resolved each time, so an mDNS name that follows it works) or an IP |
| `evoair-port` | `502` | its Modbus TCP port |
| `evoair-unit` | `1` | its Modbus unit (slave) id |
| `evoair-timeout` | `5000` | ms for a connect or a read; a read that fails is tried once more on a fresh connection (the unit can take ~4 s to answer) |
| `interval` | `60` | seconds between reads |
| `evocloud-url` | `https://evocloud.acetec.se/evocloud` | Acetec's cloud |
| `evocloud-equipment` | `288` | the unit's equipment id there (in its pages' URLs) |
| `evocloud-email` | (none) | the cloud login; without it, no alarm checks |
| `evocloud-password` | (none) | its password (in the startup line only as `(set)`) |
| `evocloud-interval` | `10800` | seconds between alarm checks (0: none; at least 600) |
| `evocloud-topic` | `<mqtt-topic>/alarms` | topic for the alarms (retained) |
| `evocloud-timers-topic` | `<mqtt-topic>/timers` | topic for the timers (retained) |
| `debug` | `false` | each message, and each failed read |

## Output (MQTT)

```
$ mosquitto_sub -v -t 'evoair/#'
evoair/status online
evoair/state {"ts":1795888500,"mode":"Economy","mode_extra":"Off","temperature_supply":13.9,"temperature_exhaust":11.6,
  "temperature_outdoor":1.7,"capacity_supply":27,"capacity_exhaust":25,"eco_mode_enabled":true,"winter_mode_enabled":true}
```

and the alarms and the timers, above.

## License

CC BY-NC-SA 4.0 — see [LICENSE](LICENSE).

## The unit's clock

Its timers run on its own clock, which drifts (2 h 40 min fast, found 2026-12-05) and has no summer time. The bridge sets it at the
start and every `clock-interval` (default 86400 s; 0: not) to the local time - the host's zone, or `clock-zone` (e.g.
`Europe/Stockholm`) - as seconds since 1970: the unit shows, and runs its timers on, the epoch as given, with no zone of its own
(`System_settings.SetTime.GMT`, 5120, changed nothing seen). The register (`System_settings.SetTime.Epoch`, 5121-5122, low word
first) is set only: it reads 0, so the time set is logged, and `ping` has when (`link.clock`).
