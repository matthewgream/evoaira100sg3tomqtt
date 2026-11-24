#!/usr/bin/env node
/*
 * parse-registers.js
 * Extract the EvoAir (Acetec) Modbus register map from the saved
 * "Advanced settings" web page (advanced.html) into registers.json + registers.csv.
 *
 * Register-address mapping (verified via the old mbpoll note):
 *   web "Property ID"  ==  Modbus 0-based protocol address  ==  what modbus-serial uses.
 *   mbpoll -r <ref>    ==  property_id + 1   (mbpoll uses 1-based references).
 *   e.g. mbpoll -r 114 returned property id 113 on the web page.
 *
 * These are holding registers (function 03 / writable via 06/16), slave/unit id = 1.
 */
const fs = require('fs');
const path = require('path');
const cheerio = require('cheerio');

const IN = path.join(__dirname, 'advanced.html');
const OUT_JSON = path.join(__dirname, 'registers.json');
const OUT_CSV = path.join(__dirname, 'registers.csv');

// Registers whose Modbus raw value is 10x the value the web UI shows, but whose UI
// value is a plain integer so scaling can't be seen from the HTML alone. Found by
// comparing live Modbus reads against the values rendered in advanced.html
// (raw == UI*10). EVB_Hyst (241) is NOT listed here because its HTML value is
// fractional (0.5) and is detected generically below.
//   205 Temperature.NZ_Cold             UI 2  -> raw 20
//   314 Sensors.Pressure.Sensor.K_Factor UI 40 -> raw 400
//   315 Sensors.Pressure.Regl.P_Band    UI 10 -> raw 100
const SCALE_OVERRIDES = { 205: 10, 314: 10, 315: 10 };

// scale = raw / human. Generic rule: if any of value/min/max/default is fractional,
// the register is stored as an integer scaled by 10^(decimal places). Overrides win.
function scaleFor(pid, vals) {
  if (SCALE_OVERRIDES[pid]) return SCALE_OVERRIDES[pid];
  let dec = 0;
  for (const s of vals) {
    const m = String(s).match(/^-?\d+\.(\d+)$/);
    if (m) dec = Math.max(dec, m[1].length);
  }
  return dec ? Math.pow(10, dec) : 1;
}

const html = fs.readFileSync(IN, 'utf8');
const $ = cheerio.load(html);

const table = $('#settings_table');
if (!table.length) throw new Error('settings_table not found in advanced.html');

const rows = [];
let group = '';
const skips = [];

table.find('tbody > tr').each((i, tr) => {
  const $tr = $(tr);

  // Group header row: <h3><a id="Fan"></a>Fan</h3>
  const h3 = $tr.find('h3');
  if (h3.length) {
    group = h3.text().replace(/\s+/g, ' ').trim();
    return;
  }

  const tds = $tr.find('> td');
  if (tds.length < 4) { return; } // spacer / layout rows

  // Control cell (4th td) carries the input/select with name="Group.Field"
  const ctrlCell = $(tds.get(3));
  const input = ctrlCell.find('input[name], select[name]').first();

  const idText = $(tds.get(0)).find('span').first().text().trim();
  const label = $(tds.get(1)).find('span').first().text().trim();
  const unit = $(tds.get(2)).find('span').first().text().trim();

  // A real register row must expose a modbus property name.
  const mbName = input.attr('name');
  if (!mbName) {
    // Could be a read-only value shown as a bare <span> in the control cell.
    const roVal = ctrlCell.find('span').first().text().trim();
    if (idText && label && roVal !== '') {
      rows.push(makeRow({ group, idText, label, unit, mbName: '', tag: 'span',
        value: roVal, writable: false, title: $tr.attr('title'), min: '', max: '', def: '', options: [] }));
    } else {
      skips.push({ i, idText, label, reason: 'no name= and not a read-only value' });
    }
    return;
  }

  const tag = input.get(0).tagName.toLowerCase();
  let value = '', options = [], datatype;
  let min = '', max = '', def = '';

  if (tag === 'select') {
    datatype = 'enum';
    input.find('option').each((j, opt) => {
      const v = $(opt).attr('value');
      const t = $(opt).text().replace(/\s+/g, ' ').trim();
      if (v === '' && t === '') return; // placeholder empty option
      options.push({ value: v, label: t });
      if ($(opt).attr('selected') !== undefined) value = v;
    });
  } else {
    const type = (input.attr('type') || 'text').toLowerCase();
    datatype = type === 'number' ? 'number' : 'text';
    value = input.attr('value') ?? '';
    // title="Min: 30, Max: 100, Default: 100"
    const t = input.attr('title') || '';
    const mMin = t.match(/Min:\s*(-?[\d.]+)/i);
    const mMax = t.match(/Max:\s*(-?[\d.]+)/i);
    const mDef = t.match(/Default:\s*(-?[\d.]+)/i);
    if (mMin) min = mMin[1];
    if (mMax) max = mMax[1];
    if (mDef) def = mDef[1];
  }

  const writable = ctrlCell.find('.set_field_input').length > 0
    || $tr.find('.set_button').length > 0;

  rows.push(makeRow({ group, idText, label, unit, mbName, tag, datatype,
    value, writable, title: $tr.attr('title'), min, max, def, options }));
});

function makeRow({ group, idText, label, unit, mbName, tag, datatype, value, writable, title, min, max, def, options }) {
  const pid = idText === '' ? null : parseInt(idText, 10);
  const desc = (title && title !== 'None') ? title.replace(/\s+/g, ' ').trim() : '';
  const dt = datatype || (tag === 'select' ? 'enum' : 'number');
  // enums are code->label, never scaled
  const scale = dt === 'enum' ? 1 : scaleFor(pid, [value, min, max, def]);
  return {
    group,
    property_id: pid,                          // web property id
    modbus_addr: pid,                          // 0-based protocol address (modbus-serial)
    mbpoll_ref: pid === null ? null : pid + 1, // 1-based reference (mbpoll -r)
    name: mbName,                              // e.g. Fan.LimitSpeed
    label,                                     // human display name
    unit,
    datatype: dt,
    writable: !!writable,
    scale,                                     // raw / scale == human value (min/max/default are human)
    min, max, default: def,
    value_snapshot: value,                     // value at time page was saved (human units)
    enum: options,                             // [{value,label}]
    description: desc,
  };
}

// ---- reconciliation ----
const withId = rows.filter(r => r.property_id !== null);
const noId = rows.filter(r => r.property_id === null);
const names = rows.map(r => r.name).filter(Boolean);
const dupNames = names.filter((n, i) => names.indexOf(n) !== i);
const ids = withId.map(r => r.property_id);
const dupIds = ids.filter((n, i) => ids.indexOf(n) !== i);

// ---- write JSON ----
fs.writeFileSync(OUT_JSON, JSON.stringify({
  source: 'advanced.html',
  device: 'EvoAir A100S G3 (Acetec)',
  mac: '80-1f-12-76-a8-d2',
  modbus: { transport: 'tcp', port: 502, unit_id: 1, table: 'holding', addressing: '0-based == property_id' },
  count: rows.length,
  registers: rows,
}, null, 2));

// ---- write CSV ----
const cols = ['group','property_id','modbus_addr','mbpoll_ref','name','label','unit','datatype','writable','scale','min','max','default','value_snapshot','enum','description'];
const esc = (v) => {
  if (v === null || v === undefined) return '';
  let s = Array.isArray(v)
    ? v.map(o => `${o.value}=${o.label}`).join('|')
    : String(v);
  if (/[",\n]/.test(s)) s = '"' + s.replace(/"/g, '""') + '"';
  return s;
};
const csv = [cols.join(',')]
  .concat(rows.map(r => cols.map(c => esc(r[c])).join(',')))
  .join('\n');
fs.writeFileSync(OUT_CSV, csv + '\n');

// ---- report ----
console.log(`Parsed ${rows.length} register rows from advanced.html`);
console.log(`  with property_id : ${withId.length}`);
console.log(`  without id (blank): ${noId.length}`);
console.log(`  writable         : ${rows.filter(r => r.writable).length}`);
console.log(`  read-only        : ${rows.filter(r => !r.writable).length}`);
console.log(`  enum registers   : ${rows.filter(r => r.datatype === 'enum').length}`);
const scaledRows = rows.filter(r => r.scale !== 1);
console.log(`  scaled (scale!=1): ${scaledRows.length}` + (scaledRows.length ? '  ' + scaledRows.map(r => `${r.property_id}:${r.name}=x${r.scale}`).join(', ') : ''));
if (dupNames.length) console.log(`  DUPLICATE names  : ${[...new Set(dupNames)].join(', ')}`);
if (dupIds.length)   console.log(`  DUPLICATE ids    : ${[...new Set(dupIds)].join(', ')}`);
if (noId.length)     console.log(`  blank-id rows    :`, noId.map(r => r.name || r.label));
if (skips.length)    console.log(`  skipped rows     : ${skips.length}`, skips.slice(0, 10));
console.log(`\nWrote ${OUT_JSON}`);
console.log(`Wrote ${OUT_CSV}`);
console.log('\nProperty-id range:', Math.min(...ids), '-', Math.max(...ids));
console.log('Groups:', [...new Set(rows.map(r => r.group))].join(', '));
