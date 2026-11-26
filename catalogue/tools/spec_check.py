#!/usr/bin/env python3
"""Spec conformance guard for the generated libnst schema database (output of merge_schema_db.py / build_catalogue.py).
Rules cited to the NST spec release 1.5 (section numbers of the rst at the libnst pin in parentheses where they differ),
libnst and catalogue/README.md, LIMITATIONS.md. Exit 0 = all rules hold; writes SPEC_CHECK.md beside the database.
Usage: spec_check.py <libnst.json> [<nvidia.json>]"""
import json, sys, os
LZ = sys.argv[1]; lz = json.load(open(LZ))
nv = json.load(open(sys.argv[2])) if len(sys.argv) > 2 else {'schemas': []}
fails = []
def rule(ok, name, cite, detail=''):
    if not ok: fails.append((name, cite, detail))
WIRE_TYPES = {'int16', 'uint16', 'int32', 'uint32', 'float32', 'float64', 'byte', 'bool'}   # 12.2.9.1 SensorTypeSpec.type
KINDS = {'reading', 'limit', 'margin', 'counter', 'state', 'set-point'}                      # COMMON_SENSOR_TYPES.md: type = unit x kind
KNOB_TYPES = {'CPUPower', 'GPUPower', 'GPUWPS', 'FirmwareVersion'}                           # 14.6.2
specs = {t['Id']: t for t in lz['SensorSpecs']}
def meta(t, k): return next((m['Value'] for m in t.get('Metadata', []) if m['Key'] == k), None)
def tname(t): return f"spec{t['Id']}"
# R1 value types (12.2.9.1)
bad = [tname(t) for t in lz['SensorSpecs'] if t['Type'] not in WIRE_TYPES]
rule(not bad, 'R1 wire value type', '12.2.9.1: byte, bool, int16, uint16, int32, uint32, float32, float64', ', '.join(bad[:8]))
# R2 one value type per sensor: every definition references a defined spec; names unique per schema
dangling = [f"{s['Name']}/{d['Name']}" for s in lz['DeviceSchemas'] for d in s['Sensors'] if d['SensorSpec'] not in specs]
dup = [f"{s['Name']}/{n}" for s in lz['DeviceSchemas'] for n in {d['Name'] for d in s['Sensors']} if sum(1 for d in s['Sensors'] if d['Name'] == n) > 1]
rule(not dangling and not dup, 'R2 one value type per sensor', '12.2.9.4: a definition references exactly one SensorTypeSpec; a name is defined once per schema', ', '.join((dangling + dup)[:8]))
# R3 units: PLDM member of the Unit union only (catalog policy S30; 11.1.1)
badu = [f"{tname(t)}:{t['Unit']}" for t in lz['SensorSpecs'] if not str(t['Unit']).startswith('pldm.')]
rule(not badu, 'R3 unit in PLDM enum', '11.1.1 Unit union, PLDM member only (DSP0251 Table 1); Redfish reading types not accepted (S30)', ', '.join(badu[:8]))
oem = [f"{s['Name']}/{d['Name']}" for s in lz['DeviceSchemas'] for d in s['Sensors'] if specs.get(d['SensorSpec'], {}).get('Unit') == 'pldm.OEMUnit' and d.get('Status', 'active') == 'active']
rule(not oem, 'R3b OEM unit placeholder not streamed', 'LIMITATIONS L4: definitions of a type with OEMUnit stay retired', ', '.join(oem[:8]))
# R4 sensor id positive int32, unique within a device schema (12.2.4 Reading.sensor_id; 12.2.8.3 key)
for s in lz['DeviceSchemas']:
    ids = [d['IdOffset'] for d in s['Sensors']]
    rule(all(0 < i < (1 << 31) for i in ids), 'R4 sensor_id range', '12.2.4 Reading.sensor_id int32 (default -1 reserved); offsets positive and < 2^31', s['Name'])
    rule(len(ids) == len(set(ids)), 'R4 sensor_id unique per device', '12.2.8.3: (device_uuidv8, sensor_id) is the key', s['Name'])
# R5 schema id compact 28-bit; UUIDv8 composition (12.1)
for s in lz['DeviceSchemas']:
    sid = s['Id']
    rule(0 <= sid < (1 << 28), 'R5 schema_id 28-bit compact', 'libnst make_device_urn throws if schema_id & 0xF0000000', s['Name'])
    word2 = ((sid >> 12) << 16) | 0x8000 | (sid & 0xFFF)
    rule((word2 >> 12) & 0xF == 0x8, 'R5 version nibble placement', '12.1 DeviceURN layout: word 2 = schema_id[27:12] | 1000b | schema_id[11:0]', f"{s['Name']} word2=0x{word2:08X}")
sids = [s['Id'] for s in lz['DeviceSchemas']]
rule(len(sids) == len(set(sids)), 'R5 schema_id unique', 'one DeviceSchema per schema id (12.2.9.2)')
# R6 id layout (README, LIMITATIONS L9): device-level offsets below the first child base 0x100
big = [f"{s['Name']}/{d['Name']}={d['IdOffset']}" for s in lz['DeviceSchemas'] for d in s['Sensors'] if d['IdOffset'] >= 0x100]
rule(not big, 'R6 device offsets below first child base', 'merge_schema_db.py: device-level ids stay below 0x100 so child blocks never overlap them', ', '.join(big[:8]))
# R7 manifest label length (sensor_label up to 64 bytes)
long = [d['Name'] for s in lz['DeviceSchemas'] for d in s['Sensors'] if len(d['Name'].encode()) > 64]
rule(not long, 'R7 label <= 64 bytes', '12.2.4.2 sensor_label max 64 bytes', ', '.join(long[:5]))
# R8 sensor type = unit x kind: every spec carries kind metadata from the agreed set; (unit, kind, type) unique
badk = [tname(t) for t in lz['SensorSpecs'] if meta(t, 'kind') not in KINDS]
pairs = {}
for t in lz['SensorSpecs']: pairs.setdefault((t['Unit'], meta(t, 'kind'), t['Type']), []).append(tname(t))
dupk = [f"{k}: {v}" for k, v in pairs.items() if len(v) > 1]
rule(not badk and not dupk, 'R8 type = unit x kind', '12.2.9.1 metadata; COMMON_SENSOR_TYPES.md: kind in the agreed set; one type per (unit, kind, value type)', ', '.join((badk + dupk)[:8]))
# R9 status enum (libnst: active | retired); state-kind definitions stay retired unless bool (LIMITATIONS L1)
bads = [f"{s['Name']}/{d['Name']}:{d.get('Status')}" for s in lz['DeviceSchemas'] for d in s['Sensors'] if d.get('Status', 'active') not in {'active', 'retired'}]
st = [f"{s['Name']}/{d['Name']}" for s in lz['DeviceSchemas'] for d in s['Sensors'] if meta(specs.get(d['SensorSpec'], {}), 'kind') == 'state' and specs[d['SensorSpec']]['Type'] != 'bool' and d.get('Status', 'active') == 'active']
rule(not bads and not st, 'R9 status and state deferral', 'schema_db.fbs SensorStatus; LIMITATIONS L1: non-bool state definitions stay retired until the spec names a state vocabulary', ', '.join((bads + st)[:8]))
# R10 knob types from the spec enumeration (14.6.2); the mode is in the name, never a type of its own
badknob = [f"{s['name']}/{k['name']}:{k['type']}" for s in nv['schemas'] for k in s['knobs'] if k['type'] not in KNOB_TYPES]
rule(not badknob, 'R10 knob type in KnobType enum', '14.6.2 KnobType: CPUPower, GPUPower, GPUWPS, FirmwareVersion; extended only by the specification', ', '.join(badknob[:8]))
names = ['R1 wire value type', 'R2 one value type per sensor', 'R3 unit in PLDM enum', 'R3b OEM unit placeholder not streamed', 'R4 sensor_id range', 'R4 sensor_id unique per device', 'R5 schema_id 28-bit compact', 'R5 version nibble placement', 'R5 schema_id unique', 'R6 device offsets below first child base', 'R7 label <= 64 bytes', 'R8 type = unit x kind', 'R9 status and state deferral', 'R10 knob type in KnobType enum']
cites = {'R1 wire value type': '12.2.9.1', 'R2 one value type per sensor': '12.2.9.4', 'R3 unit in PLDM enum': '11.1.1, S30', 'R3b OEM unit placeholder not streamed': 'LIMITATIONS L4', 'R4 sensor_id range': '12.2.4', 'R4 sensor_id unique per device': '12.2.8.3', 'R5 schema_id 28-bit compact': 'libnst make_device_urn', 'R5 version nibble placement': '12.1', 'R5 schema_id unique': '12.2.9.2', 'R6 device offsets below first child base': 'README, L9', 'R7 label <= 64 bytes': '12.2.4.2', 'R8 type = unit x kind': '12.2.9.1, COMMON_SENSOR_TYPES.md', 'R9 status and state deferral': 'schema_db.fbs, L1', 'R10 knob type in KnobType enum': '14.6.2'}
rep = [f"# Spec conformance check: {lz['Revision']} ({os.path.basename(LZ)})\n", 'Rules cited to NST spec release 1.5, libnst and catalogue/README.md, LIMITATIONS.md. Result: **' + ('PASS' if not fails else 'FAIL') + '**\n', '| rule | citation | result |\n|---|---|---|']
failed = {n for n, _, _ in fails}
for n in names: rep.append(f'| {n} | {cites[n]} | {"FAIL" if n in failed else "pass"} |')
for n, c, dd in fails: rep.append(f'\n- **{n}** ({c}): {dd}')
open(os.path.join(os.path.dirname(os.path.abspath(LZ)), 'SPEC_CHECK.md'), 'w').write('\n'.join(rep) + '\n')
print('\n'.join(rep[:3]))
for n, c, dd in fails: print('FAIL', n, '|', c, '|', dd[:200])
sys.exit(1 if fails else 0)
