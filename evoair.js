#!/usr/bin/env node

// -----------------------------------------------------------------------------------------------------------------------------------------
// evoair: the EvoAir A100S G3 ventilation unit, through evoaira100sg3tomqtt - a huustool tool, and on its own: ./evoair.js <command>.
//
//   evoair [status]                        the bridge, the unit's Modbus, the cloud's alarm checks, the unit
//   evoair state                           its values (evoair/state), timers (evoair/timers) and alarms (evoair/alarms)
//   evoair alarms [--all]                  the alarms the cloud lists (--all: every kind, active or not)
//   evoair timers                          the timers the cloud lists (a day or days, a time, a mode; active or not)
//   evoair mode [mode]                     its operating mode: as it is, or set (Stop, Economy, Comfort, Forced, Overpressure Time, Forced Time)
//   evoair eco [on|off]                    its ECO function: as it is, or on or off (econ too)
//   evoair winter [on|off]                 its winter function: as it is, or on or off
//   evoair timer [on|off]                  its timers: run by them or not, as it is, or on or off
//   evoair modbus-list [filter]            the register map (modbus/registers.json: the unit's settings) - no device access
//   evoair modbus-read <register…>         registers by address, name, name.* or group:<group>, through the bridge (--input: FC 04)
//   evoair modbus-write <register> <value> a holding register: a number (in the map's units), or an enum's label (On, Off, …)
//   evoair cloud-check                     have the bridge check the cloud's alarms and timers now
//
// Each command that asks the bridge has its op's name (describe lists them). The unit is read and written only by the bridge, on its
// one connection (the unit copes badly with more than one), between its readings. mode, eco and winter are the bridge's own: it writes
// the setting, reads it back, and publishes the values afresh. A modbus-write is checked against the map (its range, its labels) -
// --force writes it anyway, or a register the map doesn't have.
// -----------------------------------------------------------------------------------------------------------------------------------------

'use strict';

const fs = require('fs');
const path = require('path');

const PREFIX = 'evoair';

// the live values the bridge reads (the unit's Measure.* block, not in the map), by address; the modes' labels as the bridge has them
const labels = (names) => names.map((label, value) => ({ value, label }));
const MODES = labels([
    'Standby',
    'Stop',
    'Economy',
    'Comfort',
    'Forced',
    'Overpressure Time',
    'Forced Time',
    'External Fire',
    'External Stop',
    'External Economy',
    'External Comfort',
    'External Forced',
    'External 1',
    'External 2',
    'Timer Off',
    'Timer Economy',
    'Timer Comfort',
    'Timer Forced',
    'Timer External 1',
    'Timer External 2',
    'Timer Economy AirQ',
    'Timer Comfort AirQ',
    'Timer Forced AirQ',
]);
const MODES_EXTRA = labels(['Off', 'Defrost', 'Keep Warm', 'Freeze Protection', 'Cool Recovery', 'Free Cooling', 'ReserveRun', 'Moisture reduction', 'Winter Mode', 'De-icing', 'VVX Check', 'Startup', 'Presence']);
const MEASURES = {
    1100: { name: 'Measure.op_mode.current', label: 'Operating mode', datatype: 'enum', enum: MODES },
    1101: { name: 'Measure.op_mode.second', label: 'Operating mode, extra', datatype: 'enum', enum: MODES_EXTRA },
    1110: { name: 'Measure.temp.tl', label: 'Supply air', unit: '°C', scale: 10, signed: true },
    1111: { name: 'Measure.temp.fl', label: 'Exhaust air', unit: '°C', scale: 10, signed: true },
    1112: { name: 'Measure.temp.ul', label: 'Outdoor air', unit: '°C', scale: 10, signed: true },
    1150: { name: 'Measure.fan.tl_perc', label: 'Supply fan control', unit: '%' },
    1160: { name: 'Measure.fan.fl_perc', label: 'Exhaust fan control', unit: '%' },
};

let MAP = null;
function map() {
    if (MAP) return MAP;
    let registers = [];
    try {
        registers = JSON.parse(fs.readFileSync(path.join(__dirname, 'modbus', 'registers.json'), 'utf8')).registers;
    } catch {}
    MAP = new Map();
    for (const r of registers)
        MAP.set(r.modbus_addr, {
            address: r.modbus_addr,
            name: r.name,
            group: r.group,
            label: r.label,
            unit: r.unit || '',
            datatype: r.datatype,
            scale: Number(r.scale) || 1,
            min: r.min === '' ? null : Number(r.min),
            max: r.max === '' ? null : Number(r.max),
            enum: (r.enum || []).map((e) => ({ value: Number(e.value), label: e.label })),
            description: r.description || '',
        });
    for (const [address, m] of Object.entries(MEASURES)) if (!MAP.has(Number(address))) MAP.set(Number(address), { address: Number(address), group: 'Measure', unit: '', scale: 1, enum: [], ...m });
    return MAP;
}

// "400", "0x190", "Functions.ECO.Mode", "Fan.*", "group:Fan" -> the registers' addresses
function resolve(spec) {
    const registers = [...map().values()];
    if (/^\d+$/.test(spec) || /^0x[0-9a-f]+$/i.test(spec)) return [Number(spec)];
    let found;
    if (spec.startsWith('group:')) found = registers.filter((r) => r.group?.toLowerCase() === spec.slice(6).toLowerCase());
    else if (spec.endsWith('*')) found = registers.filter((r) => r.name?.toLowerCase().startsWith(spec.slice(0, -1).toLowerCase()));
    else found = registers.filter((r) => r.name?.toLowerCase() === spec.toLowerCase());
    if (!found.length) throw new Error(`no register '${spec}' in the map (modbus-list ${spec.replace(/\*$/, '')})`);
    return found.map((r) => r.address).sort((a, b) => a - b);
}

// a raw value as the map has it: scaled, signed where it's signed, an enum's label
function present(register, raw) {
    if (!register) return String(raw);
    let value = register.signed && raw > 32767 ? raw - 65536 : raw;
    if (register.scale !== 1) value = value / register.scale;
    const label = register.enum?.find((e) => e.value === raw)?.label;
    return label ? `${label} (${raw})` : `${value}${register.unit ? ' ' + register.unit : ''}`;
}

// -----------------------------------------------------------------------------------------------------------------------------------------

function timerText(t) {
    return `${t.days} ${t.time} ${t.mode}${t.active ? '' : ' (not active)'}`;
}

function alarmText(a) {
    return `${a.level || ''} ${a.name}${a.time ? ` at ${a.time}` : ''}${a.acknowledged ? ` (acknowledged ${a.acknowledged})` : a.active ? ', not acknowledged' : ''}`.trim();
}

async function status(ctx) {
    const [{ checks, ping }, topics] = await Promise.all([ctx.bridgeStatus(module.exports), ctx.snapshot([`${PREFIX}/state`, `${PREFIX}/alarms`, `${PREFIX}/timers`])]);
    const state = topics.get(`${PREFIX}/state`),
        alarms = topics.get(`${PREFIX}/alarms`),
        timers = topics.get(`${PREFIX}/timers`);
    const modbus = ping?.link?.modbus;
    if (modbus) {
        if (modbus.ok) checks.push({ what: 'modbus', level: 'ok', text: `${modbus.device}: read ${ctx.fmt.since(modbus.last)}` });
        else if (modbus.failing_since) checks.push({ what: 'modbus', level: 'bad', text: `${modbus.device}: failing since ${ctx.fmt.since(modbus.failing_since)}: ${modbus.error}` });
        else checks.push({ what: 'modbus', level: 'warn', text: `${modbus.device}: not read yet` });
    } else checks.push(ctx.freshness('modbus', state, 60, { describe: () => 'evoair/state' }));
    const cloud = ping?.link?.cloud;
    if (cloud && !cloud.enabled) checks.push({ what: 'cloud', level: 'warn', text: 'not checked (no login in the bridge)' });
    else if (!alarms) checks.push({ what: 'cloud', level: 'off', text: 'no evoair/alarms' });
    else if (alarms.value.ok === false) checks.push({ what: 'cloud', level: 'bad', text: `check failed ${ctx.fmt.since(alarms.ts)}: ${alarms.value.error}` });
    else
        checks.push(
            ctx.freshness('cloud', alarms, cloud?.interval || 10800, {
                late: 2.5,
                describe: (v) => {
                    const n = (v.alarms || []).filter((a) => a.active).length;
                    return `${n ? `${n} alarm${n > 1 ? 's' : ''} active` : 'no alarms'}${cloud?.next ? `, next ${ctx.fmt.clock(cloud.next)}` : ''}`;
                },
            })
        );
    if (cloud?.enabled !== false) {
        if (!timers) checks.push({ what: 'timers', level: 'off', text: 'no evoair/timers' });
        else if (timers.value.ok === false) checks.push({ what: 'timers', level: 'warn', text: `can't be read (${ctx.fmt.since(timers.ts)}): ${timers.value.error}` });
        else {
            const list = timers.value.timers || [],
                active = list.filter((t) => t.active).length;
            checks.push({ what: 'timers', level: 'ok', text: `${list.length ? `${list.length} (${active} active)` : 'none'}, read ${ctx.fmt.since(timers.ts)}` });
        }
    }
    const s = state?.value;
    if (s && typeof s === 'object') {
        const reserve = s.mode_extra === 'ReserveRun' || (s.capacity_supply === 0 && s.mode !== 'Stop' && s.mode !== 'Standby');
        checks.push({
            what: 'unit',
            level: reserve ? 'warn' : 'ok',
            text: `${s.mode}${s.mode_extra && s.mode_extra !== 'Off' ? ` (${s.mode_extra})` : ''}, fans ${s.capacity_supply}/${s.capacity_exhaust} %, supply ${s.temperature_supply} °C, outdoor ${s.temperature_outdoor} °C`,
        });
    } else checks.push({ what: 'unit', level: 'off', text: 'no evoair/state retained' });
    for (const a of (alarms?.value?.alarms || []).filter((x) => x.active)) checks.push({ what: 'alarm', level: 'bad', text: alarmText(a) });
    return checks;
}

function showState(ctx, { state, alarms, timers }) {
    const { C, fmt } = ctx;
    if (state) {
        ctx.print(`${C.bold}evoair/state${C.reset}  ${C.dim}${fmt.since(state.ts)}${C.reset}`);
        ctx.print(`  mode         ${state.mode}${state.mode_extra && state.mode_extra !== 'Off' ? ` (${state.mode_extra})` : ''}`);
        ctx.print(`  supply       ${state.temperature_supply} °C, fan ${state.capacity_supply} %`);
        ctx.print(`  exhaust      ${state.temperature_exhaust} °C, fan ${state.capacity_exhaust} %`);
        ctx.print(`  outdoor      ${state.temperature_outdoor} °C`);
        ctx.print(`  settings     ECO ${state.eco_mode_enabled ? 'on' : 'off'}, winter ${state.winter_mode_enabled ? 'on' : 'off'}`);
    } else ctx.print(`${C.dim}no evoair/state retained${C.reset}`);
    if (timers) {
        ctx.print(`${C.bold}evoair/timers${C.reset}  ${C.dim}${fmt.since(timers.ts)}${C.reset}${state?.timer_enabled != null ? `  run by them: ${state.timer_enabled ? 'on' : 'off'}` : ''}`);
        if (timers.ok === false) ctx.print(`  ${ctx.level('warn', `can't be read: ${timers.error}`)}`);
        else if (!(timers.timers || []).length) ctx.print('  none');
        else for (const t of timers.timers) ctx.print(`  #${t.number}  ${timerText(t)}`);
    }
    if (alarms) {
        ctx.print(`${C.bold}evoair/alarms${C.reset}  ${C.dim}${fmt.since(alarms.ts)}${C.reset}`);
        if (alarms.ok === false) ctx.print(`  ${ctx.level('bad', `the check failed: ${alarms.error}`)}`);
        else {
            const active = (alarms.alarms || []).filter((a) => a.active);
            if (!active.length) ctx.print('  none');
            for (const a of active) ctx.print(`  ${ctx.level('bad', alarmText(a))}`);
        }
    }
}

async function readRegisters(ctx, specs, flags) {
    if (!specs.length) throw new Error('modbus-read: which registers? (an address, a name, Fan.*, group:Fan)');
    const addresses = [...new Set(specs.flatMap(resolve))];
    if (addresses.length > 256) throw new Error(`modbus-read: ${addresses.length} registers - 256 at a time`);
    const result = await ctx.request(PREFIX, 'modbus-read', { registers: addresses, ...(flags.input ? { input: true } : {}) }, { timeout: 10000 + addresses.length * 2000 });
    return result;
}

// a write's read back: the same, different, or not read
function readback(ctx, register, result) {
    if (result.readback_error) return ctx.level('warn', `can't read it back: ${result.readback_error}`);
    return result.readback === result.value ? ctx.level('ok', 'read back the same') : ctx.level('bad', `read back ${present(register, result.readback)}`);
}

// the settings by name (the bridge's mode, eco, winter): without a value, as evoair/state has it; with one, set by the bridge, which reads
// it back and publishes the values afresh
const SETTING_TIMEOUT = 30000; // the write, its read back, then the values (the unit's slow to answer at times)
const SETTABLE_MODES = ['Stop', 'Economy', 'Comfort', 'Forced', 'Overpressure Time', 'Forced Time'];
const ON_OFF = { on: true, off: false, true: true, false: false, 1: true, 0: false };
const modeText = (s) => `${s.mode}${s.mode_extra && s.mode_extra !== 'Off' ? ` (${s.mode_extra})` : ''}`;

function setting(op, { help, usage, aliases, value, describe }) {
    return {
        help,
        usage,
        aliases,
        write: (words) => words.length > 0,
        run: async (ctx, words) => {
            if (!words.length) return { state: (await ctx.retained(`${PREFIX}/state`)) ?? null };
            return ctx.request(PREFIX, op, value(words.join(' ')), { timeout: SETTING_TIMEOUT });
        },
        show: (ctx, r) => {
            const { C, fmt } = ctx;
            if (r.register === undefined) {
                if (!r.state) return ctx.print(`${op}: no evoair/state retained`);
                return ctx.print(`${op}: ${describe(r.state)}  ${C.dim}(evoair/state, ${fmt.since(r.state.ts)})${C.reset}`);
            }
            const register = map().get(r.register);
            ctx.print(`${op}: set ${r.mode ?? (r.on ? 'on' : 'off')} - ${r.register} ${register?.name || ''}, ${readback(ctx, register, r)}`);
            if (r.state) ctx.print(`  the unit now: ${modeText(r.state)}, ECO ${r.state.eco_mode_enabled ? 'on' : 'off'}, winter ${r.state.winter_mode_enabled ? 'on' : 'off'}, fans ${r.state.capacity_supply}/${r.state.capacity_exhaust} %`);
            else if (r.state_error) ctx.print(`  ${ctx.level('warn', `the values not read afresh: ${r.state_error}`)}`);
        },
    };
}

function onOff(op) {
    return (text) => {
        const on = ON_OFF[text.toLowerCase()];
        if (on === undefined) throw new Error(`${op}: on or off (not '${text}')`);
        return { on };
    };
}

function showRegisters(ctx, result) {
    const registers = map();
    ctx.table(
        [{ title: 'register', align: 'right' }, { title: 'name' }, { title: 'value' }, { title: 'raw', align: 'right' }, { title: '' }],
        (result.values || []).map((v) => {
            const r = registers.get(v.register);
            return [String(v.register), r?.name || '', v.error ? ctx.level('bad', v.error) : present(r, v.value), v.error ? '' : String(v.value), r?.label || ''];
        })
    );
    if (result.incomplete) ctx.print(ctx.level('warn', `incomplete: ${result.reason}`));
}

module.exports = {
    name: 'evoair',
    title: 'EvoAir A100S G3 ventilation',
    order: 50,
    bridge: { prefix: PREFIX, name: 'evoaira100sg3tomqtt', host: 'workshop', requests: true },
    topics: [`${PREFIX}/#`],
    status,
    commands: {
        'state': {
            help: 'its values, its timers and its alarms',
            run: async (ctx) => {
                const t = await ctx.snapshot([`${PREFIX}/state`, `${PREFIX}/alarms`, `${PREFIX}/timers`]);
                return { state: t.get(`${PREFIX}/state`)?.value ?? null, alarms: t.get(`${PREFIX}/alarms`)?.value ?? null, timers: t.get(`${PREFIX}/timers`)?.value ?? null };
            },
            show: showState,
        },
        'alarms': {
            help: 'the alarms the cloud lists (--all: every kind)',
            usage: '[--all]',
            run: async (ctx) => (await ctx.retained(`${PREFIX}/alarms`)) ?? null,
            show: (ctx, alarms, _, flags) => {
                if (!alarms) return ctx.print('no evoair/alarms retained');
                if (alarms.ok === false) return ctx.print(ctx.level('bad', `the check ${ctx.fmt.since(alarms.ts)} failed: ${alarms.error}`));
                const rows = (alarms.alarms || [])
                    .filter((a) => flags.all || a.active)
                    .map((a) => [String(a.id || ''), a.active ? ctx.level('bad', 'active') : ctx.level('ok', 'clear'), a.name, a.level || '', a.time || '', a.acknowledged || (a.active ? 'no' : '')]);
                ctx.print(`${ctx.C.dim}checked ${ctx.fmt.since(alarms.ts)}${ctx.C.reset}`);
                if (!rows.length) return ctx.print('none active');
                ctx.table([{ title: 'id', align: 'right' }, { title: '' }, { title: 'alarm' }, { title: 'level' }, { title: 'time (the unit)' }, { title: 'acknowledged' }], rows);
            },
        },
        'timers': {
            help: 'the timers the cloud lists (a day or days, a time, a mode)',
            run: async (ctx) => (await ctx.retained(`${PREFIX}/timers`)) ?? null,
            show: (ctx, timers) => {
                if (!timers) return ctx.print('no evoair/timers retained');
                if (timers.ok === false) return ctx.print(ctx.level('bad', `the check ${ctx.fmt.since(timers.ts)} couldn't read them: ${timers.error}`));
                ctx.print(`${ctx.C.dim}read ${ctx.fmt.since(timers.ts)}${ctx.C.reset}`);
                if (!(timers.timers || []).length) return ctx.print('none');
                ctx.table(
                    [{ title: '#', align: 'right' }, { title: 'day(s)' }, { title: 'time' }, { title: 'mode' }, { title: '' }],
                    timers.timers.map((t) => [String(t.number), t.days, t.time, t.mode, t.active ? ctx.level('ok', 'active') : ctx.level('off', 'not active')])
                );
            },
        },
        'mode': setting('mode', {
            help: 'its operating mode: as it is, or set it',
            usage: '[stop|economy|comfort|forced]',
            value: (text) => {
                const mode = SETTABLE_MODES.find((m) => m.toLowerCase() === text.toLowerCase());
                if (!mode) throw new Error(`mode: one of ${SETTABLE_MODES.join(', ')} (not '${text}'; modbus-write Various.Mode.Current for the others)`);
                return { mode };
            },
            describe: modeText,
        }),
        'eco': setting('eco', { help: 'its ECO function: as it is, or on or off', usage: '[on|off]', aliases: ['econ'], value: onOff('eco'), describe: (s) => (s.eco_mode_enabled == null ? '-' : s.eco_mode_enabled ? 'on' : 'off') }),
        'winter': setting('winter', { help: 'its winter function: as it is, or on or off', usage: '[on|off]', value: onOff('winter'), describe: (s) => (s.winter_mode_enabled == null ? '-' : s.winter_mode_enabled ? 'on' : 'off') }),
        'timer': setting('timer', { help: 'its timers: run by them or not, as it is, or on or off', usage: '[on|off]', value: onOff('timer'), describe: (s) => (s.timer_enabled == null ? '-' : s.timer_enabled ? 'on' : 'off') }),
        'modbus-list': {
            help: 'the register map (no device access)',
            usage: '[filter]',
            run: async (_, [filter]) => [...map().values()].filter((r) => !filter || `${r.address} ${r.name} ${r.label} ${r.group}`.toLowerCase().includes(filter.toLowerCase())).sort((a, b) => a.address - b.address),
            show: (ctx, registers) =>
                ctx.table(
                    [{ title: 'register', align: 'right' }, { title: 'name' }, { title: 'label' }, { title: 'values' }],
                    registers.map((r) => [
                        String(r.address),
                        r.name,
                        r.label,
                        r.enum.length ? r.enum.map((e) => `${e.value}=${e.label}`).join(' ') : `${r.min ?? ''}${r.min != null || r.max != null ? '..' : ''}${r.max ?? ''}${r.unit ? ' ' + r.unit : ''}${r.scale !== 1 ? ` (x${r.scale})` : ''}`,
                    ])
                ),
        },
        'modbus-read': { help: 'read registers through the bridge (--input: FC 04)', usage: '<register…> [--input]', run: readRegisters, show: showRegisters },
        'modbus-write': {
            help: 'write a holding register (FC 06), and read it back',
            usage: '<register> <value> [--force]',
            write: true,
            run: async (ctx, [spec, text], flags) => {
                if (spec === undefined || text === undefined) throw new Error('modbus-write <register> <value>');
                const addresses = resolve(spec);
                if (addresses.length !== 1) throw new Error(`modbus-write: '${spec}' is ${addresses.length} registers - one at a time`);
                const address = addresses[0],
                    r = map().get(address);
                let raw;
                const label = r?.enum?.find((e) => e.label.toLowerCase() === String(text).toLowerCase());
                if (label) raw = label.value;
                else {
                    const value = Number(text);
                    if (!Number.isFinite(value)) throw new Error(`modbus-write: '${text}' isn't a number${r?.enum?.length ? ` or one of ${r.enum.map((e) => e.label).join(', ')}` : ''}`);
                    if (r && !flags.force) {
                        if (r.min != null && value < r.min) throw new Error(`modbus-write: ${r.name}: at least ${r.min} (--force to write it anyway)`);
                        if (r.max != null && value > r.max) throw new Error(`modbus-write: ${r.name}: at most ${r.max} (--force to write it anyway)`);
                        if (r.enum?.length && !r.enum.some((e) => e.value === value)) throw new Error(`modbus-write: ${r.name}: one of ${r.enum.map((e) => `${e.value}=${e.label}`).join(', ')} (--force to write it anyway)`);
                    }
                    raw = Math.round(value * (r?.scale || 1));
                }
                if (!r && !flags.force) throw new Error(`modbus-write: register ${address} isn't in the map (--force to write it anyway)`);
                const result = await ctx.request(PREFIX, 'modbus-write', { register: address, value: raw }, { timeout: 15000 });
                return { ...result, name: r?.name };
            },
            show: (ctx, result) => {
                const r = map().get(result.register);
                ctx.print(`${result.register} ${result.name || ''} = ${present(r, result.value)}: written, ${readback(ctx, r, result)}`);
            },
        },
        'cloud-check': {
            help: 'have the bridge check the cloud now, and publish what it finds',
            run: (ctx) => ctx.request(PREFIX, 'cloud-check', {}, { timeout: 90000 }),
            show: (ctx, r) => {
                if (!r.ok) return ctx.print(ctx.level('bad', `the check failed: ${r.error}`));
                const listed = r.listed > r.active ? ` (the cloud lists ${r.listed}: raised again)` : '';
                ctx.print(`checked: ${r.active ? `${r.active} alarm${r.active > 1 ? 's' : ''} active${listed}` : 'no alarms'}`);
                if (r.timers != null) ctx.print(`timers: ${r.timers || 'none'}`);
                else if (r.timers_error) ctx.print(ctx.level('warn', `timers: can't be read: ${r.timers_error}`));
            },
        },
    },
};

if (require.main === module) require('./include/huustool-lib.js').standalone(module.exports);
