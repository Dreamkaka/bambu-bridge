import { num, obj, type Json } from './logic.ts';

type Report = Record<string, Json>;

export function amsEnvironment(record: Report) {
  const temp = num(record.temp);
  const humidity = num(record.humidity_raw);
  const level = num(record.humidity);
  return {
    temperature: temp !== null && temp >= 0 ? temp : null,
    humidity: humidity !== null && humidity >= 0 && humidity <= 100 ? humidity : null,
    level: level !== null && Number.isInteger(level) && level >= 1 && level <= 5 ? level : null,
  };
}

export function toolAddress(nozzle: Report) {
  const address = num(nozzle.addr_id);
  return address !== null && Number.isSafeInteger(address) && address >= 0 && address < 255 ? address : null;
}

export function rackToolLabel(address: number) {
  return `T${String(address + 1).padStart(2, '0')}`;
}

// Bambu Studio's DevNozzleSystem treats id=0x1n as a rack position and
// id=0x0n as an extruder position. addr_id stays with the nozzle when moved.
export function mountedTools(report: Report) {
  const device = obj(report.device);
  const nozzle = obj(device?.nozzle);
  const nozzles = Array.isArray(nozzle?.info) ? nozzle.info : [];
  const extruder = obj(device?.extruder);
  const extruders = Array.isArray(extruder?.info) ? extruder.info : [];
  const exist = num(nozzle?.exist);
  const hasExistBits = exist !== null && Number.isInteger(exist) && exist >= -0x80000000 && exist <= 0xffffffff;
  const installed = new Map<number, boolean>();
  for (const raw of extruders) {
    const item = obj(raw);
    const id = num(item?.id);
    const flags = num(item?.info);
    if (id !== null && flags !== null && Number.isInteger(flags) && flags >= 0) installed.set(id, (flags & 8) !== 0);
  }

  const mounted = new Set<number>();
  let addressedRack = false;
  for (const [index, raw] of nozzles.entries()) {
    const item = obj(raw);
    if (!item) continue;
    const id = num(item.id);
    if (id === null || !Number.isInteger(id) || id < 0 || id >= 0x20) continue;
    addressedRack ||= id >= 0x10 && toolAddress(item) !== null;
    if (id >= 0x10 || (hasExistBits && ((exist >>> id) & 1) === 0)) continue;
    if (installed.get(id) === false) continue;
    mounted.add(index);
  }
  // A reported rack shows where every nozzle is. Without that topology or
  // explicit extruder flags, absence of a mounted reading is not an empty clamp.
  const empty = mounted.size === 0 && ![...installed.values()].includes(true) &&
    (addressedRack || (installed.size > 0 && installed.size === extruders.length));
  return { mounted, empty };
}

// Bambu Studio FanControl uses the channel as identity. Printer profiles only
// override its label; they do not define which channels the printer reported.
const monitoredFans = [
  [1, '模型冷却风扇'],
  [2, '辅助冷却风扇'],
  [10, '辅助冷却风扇 2'],
  [3, '腔体排风扇'],
  [6, '腔体内循环风扇'],
  [15, '腔体风扇'],
] as const;

function fanProfile(model: string) {
  switch (model.trim().replace(/^Bambu Lab\s+/i, '').toUpperCase().replace(/-V2$/, '')) {
    case 'H3C': case 'N10': return 'H3C';
    case 'X2D': case 'N6': return 'X2D';
    case 'P2S': case 'N7': return 'P2S';
    case 'P3C': case 'N11': return 'P3C';
    default: return null;
  }
}

function fanLabels(profile: string | null, mode: number | null, subMode: number | null): Record<number, string> {
  if (profile === 'X2D') return {
    2: mode === 1 ? '左侧加热风扇' : mode === 0 ? '左侧辅助冷却风扇' : '左侧风扇',
    10: mode === 1 || (mode === 0 && subMode === 1) ? '右侧过滤风扇' : mode === 0 ? '右侧辅助冷却风扇' : '右侧风扇',
  };
  if (profile === 'H3C' || profile === 'P2S') return {
    2: mode === 1 ? (profile === 'H3C' ? '右侧加热风扇' : '右侧过滤风扇') : mode === 0 ? '右侧辅助冷却风扇' : '右侧风扇',
    10: '左侧辅助冷却风扇',
  };
  if (profile === 'P3C') return {
    2: '右侧辅助冷却风扇',
    10: '左侧辅助冷却风扇',
    3: mode === 1 ? '腔体过滤风扇' : mode === 0 ? '腔体排风扇' : '腔体风扇',
  };
  return {};
}

function reportWord(value: Json | undefined) {
  const n = num(value);
  return n !== null && Number.isInteger(n) && n >= 0 && n <= 0xffffffff ? n : null;
}

export function coolingFans(report: Report, productName = '', modelName = '') {
  const duct = obj(obj(report.device)?.airduct);
  const parts = duct?.parts;
  if (Array.isArray(parts)) {
    // DevFan: low nibble of id is the component type (0 = fan, 1 = door).
    // The monitor and machine profiles key by channel, not the separate func field.
    const values = new Map<number, number>();
    for (const raw of parts) {
      const part = obj(raw);
      const id = reportWord(part?.id);
      const state = reportWord(part?.state);
      if (id === null || (id & 0xf) !== 0 || state === null) continue;
      const percent = state & 0xff;
      if (percent <= 100) values.set((id >>> 4) & 0xff, percent);
    }
    const profile = fanProfile(productName) ?? fanProfile(modelName);
    const labels = fanLabels(profile, num(duct?.modeCur), num(duct?.subMode));
    return monitoredFans.flatMap(([channel, label]) => {
      const percent = values.get(channel);
      return percent === undefined ? [] : [{ label: labels[channel] ?? label, percent }];
    });
  }

  const packed = reportWord(report.fan_gear);
  const legacy = [
    { key: 'cooling_fan_speed', label: '模型冷却风扇' },
    { key: 'big_fan1_speed', label: '辅助冷却风扇', supported: report.support_aux_fan },
    { key: 'big_fan2_speed', label: '腔体风扇', supported: report.support_chamber_fan },
  ];
  return legacy.flatMap(({key, label, supported}, index) => {
    if (supported === false) return [];
    if (packed !== null) {
      const pwm = (packed >>> (index * 8)) & 0xff;
      if (index !== 0 && pwm === 0 && supported !== true && reportWord(report[key]) === null) return [];
      return [{ label, percent: Math.round(pwm * 100 / 255) }];
    }
    const grade = reportWord(report[key]);
    return grade === null || grade > 15 ? [] : [{ label, percent: Math.floor(grade / 1.5) * 10 }];
  });
}
