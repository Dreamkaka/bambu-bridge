import {
  flatten,
  ipv4Little,
  mergeJson,
  present,
  printPhaseLabel,
  pushSample,
  seriesPoints,
  type Sample,
} from './logic.ts';
import { amsEnvironment, coolingFans, mountedTools, rackToolLabel, toolAddress } from './overview-hardware.ts';

function assert(cond: unknown, message: string): asserts cond {
  if (!cond) throw new Error(message);
}

const merged = mergeJson(
  { nozzle_temper: 20, ams: { tray_now: '1', ams: [{ id: '0' }] } },
  { nozzle_temper: 21, ams: { tray_now: '2' } },
);
assert(
  merged && typeof merged === 'object' && !Array.isArray(merged) &&
    merged.nozzle_temper === 21 &&
    merged.ams && typeof merged.ams === 'object' && !Array.isArray(merged.ams) &&
    merged.ams.tray_now === '2' && Array.isArray(merged.ams.ams),
  'merge keeps omitted arrays and overwrites scalars',
);

const leaves = flatten({ nozzle_temper: 1, upload: { oss_url: 'http://secret', progress: 2 } });
const hidden = leaves.find((leaf) => leaf.path === 'upload.oss_url');
assert(hidden?.hidden === true && hidden.value === null, 'secret values are hidden');
assert(!JSON.stringify(leaves).includes('secret'), 'secret text is not retained');
assert(leaves.some((leaf) => leaf.path === 'upload.progress' && leaf.value === 2), 'sibling fields stay');

assert(ipv4Little(167880896) === '192.168.1.10', 'little-endian ipv4');
assert(present('gcode_state', 'RUNNING', false).includes('打印中'), 'running state');
assert(present('mc_print_stage', '1', false).includes('自动调平'), 'stage 1');
assert(present('ams.tray_now', '255', false).includes('无料'), 'empty tray');
assert(present('upload.oss_url', 'http://secret', true) === '已隐藏', 'hidden present');

const preheating = { gcode_state: 'RUNNING', mc_print_stage: 2, stg_cur: 2, layer_num: 0 };
assert(printPhaseLabel(preheating) === '热床预热', 'RUNNING can include actual preheating');
const printing = { ...preheating, stg_cur: 0, layer_num: 1 };
assert(printPhaseLabel(printing) === '正在打印', 'current stage zero overrides retained preheat code');
assert(printPhaseLabel({ ...printing, stg_cur: 4 }) === '正在换料', 'a live mid-print step still shows with layer progress');
assert(printPhaseLabel({ ...preheating, gcode_state: 'PAUSE' }) === '已暂停', 'pause takes precedence over a cached step');
assert(printPhaseLabel({ ...preheating, gcode_state: 'FINISH' }) === '已完成', 'completed jobs do not show the old step');
assert(printPhaseLabel({ ...printing, stg_cur: 255 }) === '打印中', 'explicit no-current-step does not fall back to a stale preparation step');
assert(printPhaseLabel({ gcode_state: 'RUNNING', mc_print_stage: '2' }) === '热床预热', 'legacy prep still shows without current-stage telemetry');
assert(printPhaseLabel({ gcode_state: 'RUNNING', mc_print_stage: '2', mc_percent: 12 }) === '打印中', 'legacy progress takes precedence over retained preparation step');
assert(present('stg_cur', 0).includes('正在打印'), 'Data page interprets the current stage code');

const samples: Sample[] = [];
pushSample(samples, 10, 0);
assert(seriesPoints(samples) === null, 'one sample is not a trend');
pushSample(samples, 12, 6000);
const points = seriesPoints(samples);
assert(points?.length === 2 && points[1].y < points[0].y, 'two samples draw a rising line');

const env = amsEnvironment({ temp: '26.5', humidity: '4', humidity_raw: '45' });
assert(env.temperature === 26.5 && env.humidity === 45, 'AMS displays temperature and measured RH, not the grade as a percent');
const legacyEnv = amsEnvironment({ temp: -1, humidity: 3, humidity_raw: -1 });
assert(legacyEnv.temperature === null && legacyEnv.humidity === null && legacyEnv.level === 3, 'invalid AMS readings fall back to humidity grade');
assert(amsEnvironment({ humidity_raw: 0 }).humidity === 0, 'zero RH is a valid reading');

const picked = { id: 0, addr_id: 2 };
const racked = { id: 0x10, addr_id: 0 };
const holding = mountedTools({ device: {
  nozzle: { exist: (1 << 16) | 1, info: [racked, picked], src_id: 0x13, tar_id: 0x10 },
  extruder: { info: [{ id: 0, hnow: 0, info: 8 }] },
} });
const address = toolAddress(picked);
assert(holding.mounted.size === 1 && holding.mounted.has(1) && address !== null && rackToolLabel(address) === 'T03', 'mounted position and rack address are different identifiers');
const returned = mountedTools({ device: {
  nozzle: { info: [racked, { id: 0x12, addr_id: 2 }], tar_id: 0x12 },
  extruder: { info: [{ id: 0, hnow: 0, info: 0 }] },
} });
assert(returned.mounted.size === 0 && returned.empty, 'a rack target is not a mounted nozzle');
const blocked = mountedTools({ device: { nozzle: { info: [picked], exist: 0 }, extruder: { info: [{ id: 0, info: 8 }] } } });
assert(blocked.mounted.size === 0 && !blocked.empty, 'exist mask rejects a stale mounted position without falsely declaring the clamp empty');
assert(!mountedTools({ nozzle_temper: 20 }).empty, 'legacy temperature alone does not indicate an empty clamp');

// H3C capture: func is not the physical channel; notably raw id 240 is
// channel 15 even though func is 10. The test varies speeds for readability.
const h3cDuct = { modeCur: 0, parts: [
  { id: 16, func: 0, state: 0x150 }, { id: 32, func: 6, state: 50 },
  { id: 160, func: 5, state: 0 }, { id: 48, func: 2, state: 42 },
  { id: 240, func: 10, state: 0 }, { id: 97, func: 2, state: 99 },
] };
const fans = coolingFans({ cooling_fan_speed: '0', device: { airduct: h3cDuct } }, 'H3C');
assert(fans.map(({ label, percent }) => `${label} ${percent}%`).join(';') === '模型冷却风扇 80%;右侧辅助冷却风扇 50%;左侧辅助冷却风扇 0%;腔体排风扇 42%;腔体风扇 0%', 'H3C displays five reported monitor channels, including zero speeds but not doors');
assert(coolingFans({ device: { airduct: { ...h3cDuct, modeCur: 1 } } }, 'N10')[1].label === '右侧加热风扇', 'H3C right fan label follows the heating mode');

const sharedParts = h3cDuct.parts.filter(part => part.id !== 240);
const fanReport = (modeCur: number, subMode = 0) => ({ device: { airduct: { parts: sharedParts, modeCur, subMode } } });
const x2d = coolingFans(fanReport(0, 1), 'Custom printer name', 'N6-V2');
assert(x2d.map(fan => fan.label).join('|') === '模型冷却风扇|左侧辅助冷却风扇|右侧过滤风扇|腔体排风扇', 'X2D board ID resolves even with unfamiliar product label; submode changes right fan role without adding a channel');
assert(coolingFans(fanReport(1), 'Bambu Lab X2D')[1].label === '左侧加热风扇', 'X2D changes the left channel for heating');
assert(coolingFans(fanReport(1), 'P2S')[1].label === '右侧过滤风扇', 'P2S filters on the right in mode 1');
assert(coolingFans(fanReport(1), 'N11')[3].label === '腔体过滤风扇', 'P3C changes the exhaust channel to filtering in mode 1');
for (const model of ['H2C', 'H2D', 'unknown model']) {
  const generic = coolingFans(fanReport(1), model);
  assert(generic.map(fan => fan.label).join('|') === '模型冷却风扇|辅助冷却风扇|辅助冷却风扇 2|腔体排风扇', 'generic airduct decoding does not borrow another model’s sides or add fans');
}
const a1 = coolingFans({ fan_gear: 0x80, support_aux_fan: false, support_chamber_fan: false }, 'A1');
assert(a1.length === 1 && a1[0].percent === 50, 'legacy single-fan model displays measured PWM without extra rows');
assert(coolingFans({ fan_gear: 0x00ff80 }).map(fan => fan.percent).join() === '50,100', 'zero packed bytes without channel evidence do not create phantom legacy fans');
const singleFan = coolingFans({ cooling_fan_speed: '8', big_fan1_speed: '0', support_aux_fan: false });
assert(singleFan.length === 1 && singleFan[0].percent === 50, 'legacy fan grade is converted and unsupported fan is omitted');
assert(present('device.airduct.modeCur', 2).includes('排风') && present('device.airduct.parts[0].state', 2) === '2', 'airduct mode labels are not applied to fan states');

console.log('web checks ok');
