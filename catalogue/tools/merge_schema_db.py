#!/usr/bin/env python3
"""Merge the catalog sources into (1) the libnst schema database JSON (schema_db.fbs format) and
(2) the NVIDIA catalog file (knobs and everything libnst has no field for), allocating sensor ids from the
append-only ledger.

usage: merge_schema_db.py <src dir> <out libnst.json> <out nvidia.json> [--frozen-ledger]
       merge_schema_db.py --check

Sources (catalogue/src): sensor_types.json, devices/*.json, allocations.json (the ledger), revision.json.
Rule: every sensor row and sensor type goes to libnst in full; of a knob row only `type` is a libnst (wire)
value, `name`, `announce` and `description` stay NVIDIA-only until the spec gives knobs a schema (P-1).
Ledger: an existing (schema, sensor name) keeps its offset forever, a new name gets the next free offset, a name
whose type changed is an error (new meaning = new name). --frozen-ledger (build mode) never writes the ledger: a
name without an offset fails the build; developers run without the flag and commit allocations.json.
Manufacturer comes from revision.json (the catalog header, one value for the whole IANA 5703 database); Version ("1")
is a constant of this database, filled here so the wire DeviceDetail stays as before.
"""
import glob
import json
import os
import re
import sys

PLDM_UNITS = {0: 'None', 1: 'Unspecified', 2: 'DegreesC', 3: 'DegreesF', 4: 'Kelvins', 5: 'Volts', 6: 'Amps', 7: 'Watts',
              8: 'Joules', 9: 'Coulombs', 10: 'VA', 11: 'Nits', 12: 'Lumens', 13: 'Lux', 14: 'Candelas', 15: 'KPa',
              16: 'PSI', 17: 'Newtons', 18: 'CFM', 19: 'RPM', 20: 'Hertz', 21: 'Seconds', 22: 'Minutes', 23: 'Hours',
              24: 'Days', 25: 'Weeks', 26: 'Mils', 27: 'Inches', 28: 'Feet', 29: 'CubicInches', 30: 'CubicFeet',
              31: 'Meters', 32: 'CubicCentimeters', 33: 'CubicMeters', 34: 'Liters', 35: 'FluidOunces', 36: 'Radians',
              37: 'Steradians', 38: 'Revolutions', 39: 'Cycles', 40: 'Gravities', 41: 'Ounces', 42: 'Pounds',
              43: 'FootPounds', 44: 'OunceInches', 45: 'Gauss', 46: 'Gilberts', 47: 'Henries', 48: 'Farads', 49: 'Ohms',
              50: 'Siemens', 51: 'Moles', 52: 'Becquerels', 53: 'PPM', 54: 'Decibels', 55: 'DbA', 56: 'DbC', 57: 'Grays',
              58: 'Sieverts', 59: 'ColorTemperatureDegreesK', 60: 'Bits', 61: 'Bytes', 62: 'Words', 63: 'DoubleWords',
              64: 'QuadWords', 65: 'Percentage', 66: 'Pascals', 67: 'Counts', 68: 'Grams', 69: 'NewtonMeters', 70: 'Hits',
              71: 'Misses', 72: 'Retries', 73: 'OverrunsOverflows', 74: 'Underruns', 75: 'Collisions', 76: 'Packets',
              77: 'Messages', 78: 'Characters', 79: 'Errors', 80: 'CorrectedErrors', 81: 'UncorrectableErrors',
              82: 'SquareMils', 83: 'SquareInches', 84: 'SquareFeet', 85: 'SquareCentimeters', 86: 'SquareMeters',
              255: 'OEMUnit'}
KNOB_TYPES = ('CPUPower', 'GPUPower', 'GPUWPS', 'FirmwareVersion')  # spec 1.5 14.6.2
NAME = re.compile(r'^[a-z][a-z0-9_]*$')
SCHEMA_VERSION = '1'  # DeviceDetail.model_version on the wire; constant, ids are append-only so nothing to version
STATUSES = ('active', 'deferred', 'retired')  # README.md: status is written only for deferred or retired rows


def wire_status(status):
    """The libnst SensorStatus for a catalog row status; anything outside the documented vocabulary is refused.

    >>> wire_status('active'), wire_status('deferred'), wire_status('retired')
    ('active', 'retired', 'retired')
    >>> wire_status('actve')
    Traceback (most recent call last):
    ...
    ValueError: status 'actve' is not one of active, deferred, retired
    """
    if status not in STATUSES:
        raise ValueError(f'status {status!r} is not one of {", ".join(STATUSES)}')
    return 'active' if status == 'active' else 'retired'


LONG_DESCRIPTION = 'non_spec_long_description'
REDFISH_LOCATION = re.compile(r'/redfish/v1/[^#\s]+#(/[^/\s]+)+')


def long_description_error(row):
    """Check the documentation-only long description of a sensor or knob row; None when it is well formed.

    `non_spec_long_description` is not a field of the NST specification, hence the name. It says where Redfish
    publishes the same value, as one string: the resource path under /redfish/v1/ ({n} stands for the device
    instance), '#', and the JSON pointer of the property inside that resource. A value with several Redfish
    locations gives a list of such strings; a value Redfish does not show gives "none". It is for people: nothing
    here copies it into the generated files (build_catalogue.py checks that).

    >>> long_description_error({'non_spec_long_description': '/redfish/v1/Chassis/X_{n}/Sensors/Y_{n}#/Reading'})
    >>> long_description_error({'non_spec_long_description': '/redfish/v1/A/B#/Oem/Nvidia/C/SetPoint'})
    >>> long_description_error({'non_spec_long_description': 'none'})
    >>> long_description_error({'non_spec_long_description': ['/redfish/v1/A#/P', '/redfish/v1/B#/Q']})
    >>> long_description_error({})
    'non_spec_long_description is missing (a Redfish location, or "none")'
    >>> long_description_error({'non_spec_long_description': '/redfish/v1/A'})
    "non_spec_long_description '/redfish/v1/A' is not /redfish/v1/<resource>#/<property>"
    >>> long_description_error({'non_spec_long_description': 'Chassis/A#/Reading'})
    "non_spec_long_description 'Chassis/A#/Reading' is not /redfish/v1/<resource>#/<property>"
    >>> long_description_error({'non_spec_long_description': []})
    'non_spec_long_description is an empty list'
    """
    text = row.get(LONG_DESCRIPTION)
    if text is None:
        return f'{LONG_DESCRIPTION} is missing (a Redfish location, or "none")'
    if text == 'none':
        return None
    if isinstance(text, list) and not text:
        return f'{LONG_DESCRIPTION} is an empty list'
    for t in text if isinstance(text, list) else [text]:
        if not isinstance(t, str) or not REDFISH_LOCATION.fullmatch(t):
            return f'{LONG_DESCRIPTION} {t!r} is not /redfish/v1/<resource>#/<property>'
    return None


def period_ms(text):
    m = re.fullmatch(r'\s*(\d+)\s*(ms|s|m)\s*', text or '')
    if not m:
        raise ValueError(f'period {text!r} needs a number and a unit (ms, s, m)')
    n, unit = int(m.group(1)), m.group(2)
    return n if unit == 'ms' else n * 1000 if unit == 's' else n * 60000


def main():
    if sys.argv[1:] == ['--check']:
        import doctest
        r = doctest.testmod()
        print(f'self-check: {r.attempted} examples, {r.failed} failed')
        return 1 if r.failed else 0
    src, out_lz, out_nv = sys.argv[1:4]
    frozen = '--frozen-ledger' in sys.argv[4:]
    errors = []
    T = json.load(open(f'{src}/sensor_types.json'))['sensor_types']
    tid = {t['name']: i + 1 for i, t in enumerate(T)}
    specs = []
    for i, t in enumerate(T):
        unit = t['unit'].get('pldm') if isinstance(t['unit'], dict) else None
        if unit not in PLDM_UNITS:
            errors.append(f"sensor type {t['name']}: unit {t['unit']} has no PLDMSensorUnits name"); continue
        specs.append({'Id': i + 1, 'Unit': f'pldm.{PLDM_UNITS[unit]}', 'Type': t['type'], 'Description': t['description'],
                      'Metadata': [{'Key': 'kind', 'Value': t['kind']}]})
    header = json.load(open(f'{src}/revision.json'))
    rev, manufacturer = header['revision'], header['manufacturer']
    ledger_path = f'{src}/allocations.json'
    ledger = json.load(open(ledger_path)) if os.path.exists(ledger_path) else {}
    schemas, nv_schemas = [], []
    for f in sorted(glob.glob(f'{src}/devices/*.json')):
        d = json.load(open(f)); name = d['name']
        out = {'Id': int(d['class_id']), 'Name': name, 'Type': d['type'], 'Manufacturer': manufacturer,
               'Version': SCHEMA_VERSION, 'Description': d.get('description', ''), 'Sensors': []}
        L = ledger.setdefault(name, {'_next': 1, 'sensors': {}}); seen = set()
        for s in d['sensors']:
            if not NAME.match(s['name']):
                errors.append(f"{name}/{s['name']}: name must match ^[a-z][a-z0-9_]*$"); continue
            if s['type'] not in tid:
                errors.append(f"{name}/{s['name']}: unknown sensor type {s['type']}"); continue
            if s['name'] in seen:
                errors.append(f"{name}: duplicate sensor name {s['name']}"); continue
            seen.add(s['name'])
            rf = long_description_error(s)
            if rf:
                errors.append(f"{name}/{s['name']}: {rf}"); continue
            rec = L['sensors'].get(s['name'])
            if rec is None:
                if frozen:
                    errors.append(f"{name}/{s['name']}: no offset in the ledger; run catalogue/tools/merge_schema_db.py without --frozen-ledger and commit catalogue/src/allocations.json"); continue
                rec = {'offset': L['_next'], 'type': s['type']}; L['_next'] += 1; L['sensors'][s['name']] = rec
                if L['_next'] > 0x100:
                    errors.append(f"{name}: more than 255 sensor offsets in one schema (device-level ids stay below the first child base 0x100)")
            elif rec['type'] != s['type']:
                errors.append(f"{name}/{s['name']}: meaning changed ({rec['type']} -> {s['type']}); a new meaning needs a new name")
            try:
                pm = period_ms(s['period'])
            except ValueError as ex:
                errors.append(f"{name}/{s['name']}: {ex}"); continue
            try:
                status = wire_status(s.get('status', 'active'))
            except ValueError as ex:
                errors.append(f"{name}/{s['name']}: {ex}"); continue
            out['Sensors'].append({'IdOffset': rec['offset'], 'SensorSpec': tid[s['type']], 'Name': s['name'], 'PeriodMs': pm,
                                   'Description': s['description'], 'Status': status})
        knobs = []
        kseen = set()
        for k in d.get('knobs', []):
            if not NAME.match(k['name']) or k['name'] in kseen:
                errors.append(f"{name}: knob name {k['name']!r} invalid or duplicate"); continue
            kseen.add(k['name'])
            rf = long_description_error(k)
            if rf:
                errors.append(f"{name}/{k['name']}: {rf}"); continue
            if k['type'] not in KNOB_TYPES:
                errors.append(f"{name}/{k['name']}: knob type {k['type']!r} not in spec 1.5 KnobType {KNOB_TYPES}"); continue
            knobs.append({'name': k['name'], 'type': k['type'], 'announce': bool(k.get('announce', False)), 'description': k.get('description', '')})
        schemas.append(out)
        nv_schemas.append({'schema_id': int(d['class_id']), 'name': name, 'knobs': knobs,
                           'sensor_status': {s['name']: s.get('status', 'active') for s in d['sensors']}})
    if errors:
        print('\n'.join(errors), file=sys.stderr); return 1
    if not frozen:
        json.dump(ledger, open(ledger_path, 'w'), indent=1, sort_keys=True); open(ledger_path, 'a').write('\n')
    db = {'FormatVersion': 1, 'IanaId': 5703, 'Owner': 'NVIDIA BMC/HMC telemetry, merged from catalogue/src',
          'Revision': rev, 'SensorSpecs': specs, 'DeviceSchemas': schemas}
    json.dump(db, open(out_lz, 'w'), indent=1)
    json.dump({'revision': rev, 'iana_id': 5703, 'schemas': nv_schemas}, open(out_nv, 'w'), indent=1)
    print(f"merged {len(specs)} types, {len(schemas)} schemas, {sum(len(s['Sensors']) for s in schemas)} sensors, "
          f"{sum(len(s['knobs']) for s in nv_schemas)} knobs -> {out_lz}, {out_nv}")
    return 0


if __name__ == '__main__':
    sys.exit(main())
