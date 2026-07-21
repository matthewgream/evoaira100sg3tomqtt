#!/usr/bin/env node
/*
 * evoair-read.js  —  read-only Modbus TCP client for the EvoAir A100S G3 (Acetec).
 *
 * Uses the register map extracted by parse-registers.js (registers.json).
 * READS ONLY — never writes. Reads are done one register at a time because the
 * address map is sparse: a block read spanning an unimplemented address makes the
 * gateway return "Illegal data address" and fail the whole block.
 *
 * Mapping (verified live 2026-07-21):
 *   web property_id == Modbus 0-based holding-register address == mbpoll ref - 1
 *   slave/unit id = 1, holding registers (FC 03).
 *
 * Usage:
 *   node evoair-read.js <name...>          read one or more registers by property name
 *   node evoair-read.js Fan.LimitSpeed     e.g. a single register
 *   node evoair-read.js 'Fan.*'            glob by name prefix (quote it)
 *   node evoair-read.js --group Fan        read every register in a group
 *   node evoair-read.js --id 105 --id 210  read by property id
 *   node evoair-read.js --all              read every register (211 of them)
 *   node evoair-read.js --list [filter]    print the map only, no device access
 *
 * Options:
 *   --host <ip>    default 192.168.0.125
 *   --port <n>     default 502
 *   --unit <n>     default 1
 *   --json         emit JSON instead of a table
 *   --timeout <ms> per-read timeout, default 1500
 */
const fs = require('fs');
const path = require('path');
const ModbusRTU = require('modbus-serial');

const MAP = JSON.parse(fs.readFileSync(path.join(__dirname, 'registers.json'), 'utf8'));
const REGS = MAP.registers;

// ---------- arg parsing ----------
const argv = process.argv.slice(2);
const opt = { host: '192.168.0.125', port: 502, unit: 1, timeout: 1500, json: false };
const names = [], ids = [], groups = [];
let mode = null; // 'all' | 'list'
let listFilter = '';
for (let i = 0; i < argv.length; i++) {
  const a = argv[i];
  if (a === '--host') opt.host = argv[++i];
  else if (a === '--port') opt.port = +argv[++i];
  else if (a === '--unit') opt.unit = +argv[++i];
  else if (a === '--timeout') opt.timeout = +argv[++i];
  else if (a === '--json') opt.json = true;
  else if (a === '--all') mode = 'all';
  else if (a === '--list') { mode = 'list'; if (argv[i + 1] && !argv[i + 1].startsWith('--')) listFilter = argv[++i]; }
  else if (a === '--group') groups.push(argv[++i]);
  else if (a === '--id') ids.push(+argv[++i]);
  else if (a === '-h' || a === '--help') { printHelp(); process.exit(0); }
  else names.push(a); // bare token = a name or name-glob
}

// ---------- select registers ----------
function globToRe(g) {
  return new RegExp('^' + g.replace(/[.+^${}()|[\]\\]/g, '\\$&').replace(/\*/g, '.*') + '$', 'i');
}
function select() {
  if (mode === 'all') return REGS.slice();
  const out = [];
  const seen = new Set();
  const add = (r) => { if (r && !seen.has(r.property_id)) { seen.add(r.property_id); out.push(r); } };
  for (const g of groups) {
    const re = globToRe(g);
    REGS.filter(r => re.test(r.group)).forEach(add);
  }
  for (const id of ids) add(REGS.find(r => r.property_id === id));
  for (const n of names) {
    if (n.includes('*')) { const re = globToRe(n); REGS.filter(r => re.test(r.name)).forEach(add); }
    else {
      const r = REGS.find(r => r.name.toLowerCase() === n.toLowerCase())
             || REGS.find(r => r.name.toLowerCase().includes(n.toLowerCase()));
      add(r);
    }
  }
  return out;
}

// ---------- value decoding ----------
function decode(reg, raw) {
  // signed 16-bit if the register's declared range allows negatives
  let val = raw;
  const minNeg = reg.min !== '' && Number(reg.min) < 0;
  if (minNeg && raw > 0x7fff) val = raw - 0x10000;
  // apply scaling (raw / scale == human value); enums are never scaled
  const scale = reg.scale && reg.datatype !== 'enum' ? reg.scale : 1;
  if (scale !== 1) val = val / scale;
  let label = null;
  if (reg.datatype === 'enum' && Array.isArray(reg.enum)) {
    const hit = reg.enum.find(o => Number(o.value) === val);
    if (hit) label = hit.label;
  }
  return { val, label, scale };
}
function fmt(reg, dec) {
  if (dec.label !== null) return `${dec.label} (${dec.val})`;
  return reg.unit ? `${dec.val} ${reg.unit}` : `${dec.val}`;
}

// ---------- printing ----------
function printHelp() {
  console.log(fs.readFileSync(__filename, 'utf8').split('\n').slice(1, 34).join('\n').replace(/^\/\*|\*\/$/g, ''));
}
function printList(rows) {
  const filtered = listFilter
    ? rows.filter(r => (r.name + ' ' + r.label + ' ' + r.group).toLowerCase().includes(listFilter.toLowerCase()))
    : rows;
  if (opt.json) { console.log(JSON.stringify(filtered, null, 2)); return; }
  let g = null;
  for (const r of filtered) {
    if (r.group !== g) { g = r.group; console.log(`\n== ${g} ==`); }
    const meta = r.datatype === 'enum'
      ? r.enum.map(o => `${o.value}=${o.label}`).join(',')
      : [r.min !== '' ? `min ${r.min}` : '', r.max !== '' ? `max ${r.max}` : '', r.default !== '' ? `def ${r.default}` : ''].filter(Boolean).join(', ');
    console.log(`  ${String(r.property_id).padStart(4)}  ${r.name.padEnd(34)} ${(r.unit || '').padEnd(4)} ${r.label}${meta ? '  [' + meta + ']' : ''}`);
  }
  console.log(`\n${filtered.length} registers${listFilter ? ` matching "${listFilter}"` : ''}.`);
}

// ---------- main ----------
async function main() {
  const rows = select();

  if (mode === 'list') { printList(REGS); return; }
  if (!rows.length) {
    console.error('No registers selected. Try --all, --group <G>, --id <n>, a name, or --list.');
    process.exit(2);
  }

  const client = new ModbusRTU();
  client.setTimeout(opt.timeout);
  await client.connectTCP(opt.host, { port: opt.port });
  client.setID(opt.unit);

  const results = [];
  for (const reg of rows) {
    const rec = { group: reg.group, property_id: reg.property_id, name: reg.name, label: reg.label, unit: reg.unit };
    try {
      const resp = await client.readHoldingRegisters(reg.property_id, 1); // 0-based addr == property_id
      const raw = resp.data[0];
      const dec = decode(reg, raw);
      rec.raw = raw; rec.scale = dec.scale; rec.value = dec.val; rec.enum = dec.label; rec.display = fmt(reg, dec); rec.ok = true;
    } catch (e) {
      rec.ok = false; rec.error = (e && e.message) || String(e);
    }
    results.push(rec);
  }
  client.close(() => {});

  if (opt.json) { console.log(JSON.stringify(results, null, 2)); return; }

  let g = null;
  for (const r of results) {
    if (r.group !== g) { g = r.group; console.log(`\n== ${g} ==`); }
    if (r.ok) console.log(`  ${String(r.property_id).padStart(4)}  ${r.name.padEnd(34)} = ${r.display}`);
    else      console.log(`  ${String(r.property_id).padStart(4)}  ${r.name.padEnd(34)} = ERROR: ${r.error}`);
  }
  const ok = results.filter(r => r.ok).length;
  console.log(`\n${ok}/${results.length} read OK from ${opt.host}:${opt.port} unit ${opt.unit}.`);
}

main().catch(e => { console.error('Fatal:', e.message || e); process.exit(1); });
