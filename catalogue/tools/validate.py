#!/usr/bin/env python3
"""Validate the generated libnst schema database and the NVIDIA catalog file.

usage: validate.py <libnst.json> [<nvidia.json>]

Structural: the libnst file against the vendored zapp-manifest.schema.json (needs the python jsonschema module;
skipped with a note when absent, flatc then enforces schema_db.fbs). Semantic (always): unique spec ids, unique
schema ids, unique offsets and names per schema, every sensor references a defined spec, offsets positive int32,
schema ids 28-bit; knob types from the spec enumeration, knob names unique per schema.
"""
import json
import pathlib
import sys

HERE = pathlib.Path(__file__).resolve().parent
KNOB_TYPES = {'CPUPower', 'GPUPower', 'GPUWPS', 'FirmwareVersion'}


def main():
    lz = json.load(open(sys.argv[1]))
    nv = json.load(open(sys.argv[2])) if len(sys.argv) > 2 else None
    errs = []
    try:
        import jsonschema
        jsonschema.validate(lz, json.load(open(HERE / 'libzapp' / 'zapp-manifest.schema.json')))
        mode = 'JSON Schema (python jsonschema) + semantic checks'
    except ImportError:
        mode = 'semantic checks only (python jsonschema not installed; flatc enforces the structure)'
    except Exception as ex:
        errs.append(f'libnst JSON schema: {str(ex).splitlines()[0]}'); mode = 'JSON Schema + semantic checks'
    ids = [t['Id'] for t in lz['SensorSpecs']]
    if len(ids) != len(set(ids)):
        errs.append('SensorSpecs.Id values must be unique')
    sids = [s['Id'] for s in lz['DeviceSchemas']]
    if len(sids) != len(set(sids)):
        errs.append('DeviceSchemas.Id values must be unique')
    for s in lz['DeviceSchemas']:
        if not 0 <= s['Id'] < (1 << 28):
            errs.append(f"schema {s['Id']}: id must fit 28 bits")
        offs = [d['IdOffset'] for d in s['Sensors']]; names = [d['Name'] for d in s['Sensors']]
        if len(offs) != len(set(offs)):
            errs.append(f"schema {s['Id']}: IdOffset values must be unique")
        if len(names) != len(set(names)):
            errs.append(f"schema {s['Id']}: sensor names must be unique")
        for d in s['Sensors']:
            if d['SensorSpec'] not in ids:
                errs.append(f"schema {s['Id']} sensor {d['Name']}: unknown SensorSpec {d['SensorSpec']}")
            if not 0 < d['IdOffset'] < (1 << 31):
                errs.append(f"schema {s['Id']} sensor {d['Name']}: IdOffset must be a positive int32")
    if nv:
        for s in nv['schemas']:
            kn = [k['name'] for k in s['knobs']]
            if len(kn) != len(set(kn)):
                errs.append(f"schema {s['schema_id']}: knob names must be unique")
            for k in s['knobs']:
                if k['type'] not in KNOB_TYPES:
                    errs.append(f"schema {s['schema_id']} knob {k['name']}: type {k['type']!r} not in {sorted(KNOB_TYPES)}")
    print(f'validate.py mode: {mode}')
    if errs:
        print('\n'.join('FAIL ' + e for e in errs)); return 1
    print(f"OK   {sys.argv[1]}: iana {lz['IanaId']}, revision {lz['Revision']}, {len(lz['SensorSpecs'])} sensor types, "
          f"{len(lz['DeviceSchemas'])} device schemas, {sum(len(s['Sensors']) for s in lz['DeviceSchemas'])} sensor definitions"
          + (f", {sum(len(s['knobs']) for s in nv['schemas'])} knobs" if nv else ''))
    return 0


if __name__ == '__main__':
    sys.exit(main())
