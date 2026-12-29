#!/usr/bin/env python3
"""Generate nst/definitions.hpp from the merged catalog: the libnst schema database JSON (sensors) and the NVIDIA
catalog JSON (knobs). One namespace per device schema (tal::nst::<schema name>), a `tal::Definition` constant per
ACTIVE sensor, a `SchemaInfo` per schema, a `knobs` namespace with a `tal::KnobDefinition` constant per knob, plus
`rows[]` / `knob_rows[]` tables for tests and tools. Every Definition carries the catalog revision as its fourth
member (tal::Definition::revision), so the module can tell a producer built from another catalog at first sight.
Also `dbus_units[]`: the D-Bus properties whose unit is not a wire unit (common/dbus_units.json of this repository,
not a catalog source), each with the wire unit it converts to and the factor.

usage: gen_definitions.py <libnst.json> <nvidia.json> <out definitions.hpp> [--baseline-ledger <allocations.json>]
       gen_definitions.py --check

Identifier rule: a sensor or schema name must yield a valid C++ identifier (lower-case letters, digits, underscore,
not starting with a digit); the generator exits with an error naming both sources when two names collide, a name is a
C++ keyword, or it is one the generator emits itself (schema_id, info, knobs, catalogue_revision, iana_id).
"""
import json
import pathlib
import re
import sys

CPP_KEYWORDS = {
    'alignas', 'alignof', 'and', 'and_eq', 'asm', 'auto', 'bitand', 'bitor', 'bool', 'break', 'case', 'catch', 'char',
    'char8_t', 'char16_t', 'char32_t', 'class', 'compl', 'concept', 'const', 'consteval', 'constexpr', 'constinit',
    'const_cast', 'continue', 'co_await', 'co_return', 'co_yield', 'decltype', 'default', 'delete', 'do', 'double',
    'dynamic_cast', 'else', 'enum', 'explicit', 'export', 'extern', 'false', 'float', 'for', 'friend', 'goto', 'if',
    'inline', 'int', 'long', 'mutable', 'namespace', 'new', 'noexcept', 'not', 'not_eq', 'nullptr', 'operator', 'or',
    'or_eq', 'private', 'protected', 'public', 'register', 'reinterpret_cast', 'requires', 'return', 'short', 'signed',
    'sizeof', 'static', 'static_assert', 'static_cast', 'struct', 'switch', 'template', 'this', 'thread_local', 'throw',
    'true', 'try', 'typedef', 'typeid', 'typename', 'union', 'unsigned', 'using', 'virtual', 'void', 'volatile',
    'wchar_t', 'while', 'xor', 'xor_eq'}
PLDM_NUMBER = {'None': 0, 'Unspecified': 1, 'DegreesC': 2, 'DegreesF': 3, 'Kelvins': 4, 'Volts': 5, 'Amps': 6, 'Watts': 7,
               'Joules': 8, 'Coulombs': 9, 'VA': 10, 'Nits': 11, 'Lumens': 12, 'Lux': 13, 'Candelas': 14, 'KPa': 15,
               'PSI': 16, 'Newtons': 17, 'CFM': 18, 'RPM': 19, 'Hertz': 20, 'Seconds': 21, 'Minutes': 22, 'Hours': 23,
               'Days': 24, 'Weeks': 25, 'Mils': 26, 'Inches': 27, 'Feet': 28, 'CubicInches': 29, 'CubicFeet': 30,
               'Meters': 31, 'CubicCentimeters': 32, 'CubicMeters': 33, 'Liters': 34, 'FluidOunces': 35, 'Radians': 36,
               'Steradians': 37, 'Revolutions': 38, 'Cycles': 39, 'Gravities': 40, 'Ounces': 41, 'Pounds': 42,
               'FootPounds': 43, 'OunceInches': 44, 'Gauss': 45, 'Gilberts': 46, 'Henries': 47, 'Farads': 48, 'Ohms': 49,
               'Siemens': 50, 'Moles': 51, 'Becquerels': 52, 'PPM': 53, 'Decibels': 54, 'DbA': 55, 'DbC': 56, 'Grays': 57,
               'Sieverts': 58, 'ColorTemperatureDegreesK': 59, 'Bits': 60, 'Bytes': 61, 'Words': 62, 'DoubleWords': 63,
               'QuadWords': 64, 'Percentage': 65, 'Pascals': 66, 'Counts': 67, 'Grams': 68, 'NewtonMeters': 69, 'Hits': 70,
               'Misses': 71, 'Retries': 72, 'OverrunsOverflows': 73, 'Underruns': 74, 'Collisions': 75, 'Packets': 76,
               'Messages': 77, 'Characters': 78, 'Errors': 79, 'CorrectedErrors': 80, 'UncorrectableErrors': 81,
               'SquareMils': 82, 'SquareInches': 83, 'SquareFeet': 84, 'SquareCentimeters': 85, 'SquareMeters': 86,
               'OEMUnit': 255}
KNOB_ENUM = {'CPUPower': 'KnobType::CPUPower', 'GPUPower': 'KnobType::GPUPower'}  # library pin: types 1 and 2 only
# A D-Bus property unit that is not a wire unit: the wire unit (PLDM name) it converts to, and the factor.
CONVERSIONS = {'megahertz': ('Hertz', 1e6), 'kilohertz': ('Hertz', 1e3), 'nanoseconds': ('Seconds', 1e-9)}
DBUS_UNITS = pathlib.Path(__file__).resolve().parents[2] / 'common' / 'dbus_units.json'


def ident(name):
    """Catalog name to C++ identifier.

    >>> ident('die_temperature')
    'die_temperature'
    >>> ident('9volt')
    '_9volt'
    """
    n = re.sub(r'[^A-Za-z0-9_]', '_', name)
    return '_' + n if re.match(r'^[0-9]', n) else n


def check_ident(scope, name, taken, reserved=()):
    n = ident(name)
    if not re.match(r'^[A-Za-z_][A-Za-z0-9_]*$', n):
        sys.exit(f'{scope}: name "{name}" does not yield a C++ identifier; rename it')
    if n in CPP_KEYWORDS:
        sys.exit(f'{scope}: name "{name}" is a C++ keyword; rename it')
    if n in reserved:
        sys.exit(f'{scope}: name "{name}" collides with the {n} constant the generator emits; rename it')
    if n in taken:
        sys.exit(f'{scope}: names "{taken[n]}" and "{name}" both become the C++ identifier {n}; rename one')
    taken[n] = name
    return n


def q(v):
    """Quote a catalog string as a C++ literal; control characters are escaped so a multi-line description cannot
    break the literal.

    >>> q('a"b\\\\c')
    '"a\\\\"b\\\\\\\\c"'
    >>> q('line one\\nline two\\t\\x01a')
    '"line one\\\\nline two\\\\t\\\\001a"'
    """
    out = []
    for ch in str(v):
        if ch == '\\':
            out.append('\\\\')
        elif ch == '"':
            out.append('\\"')
        elif ch == '\n':
            out.append('\\n')
        elif ch == '\t':
            out.append('\\t')
        elif ord(ch) < 0x20 or ord(ch) == 0x7f:
            out.append(f'\\{ord(ch):03o}')  # octal: three digits, so a following hex digit cannot extend it
        else:
            out.append(ch)
    return '"' + ''.join(out) + '"'


def comment(text):
    """A catalog string inside a C++ comment: a comment terminator or a line break cannot end the comment early.

    >>> comment('a */ b')
    'a * / b'
    >>> comment('two\\nlines')
    'two lines'
    """
    return ' '.join(str(text).replace('*/', '* /').split())


def dbus_unit_rows(entries):
    """The rows of the generated dbus_units table: (interface, property, unit, PLDM unit number, factor).

    >>> dbus_unit_rows([{'interface': 'a.B', 'property': 'SpeedMhz', 'unit': 'megahertz', 'stated_in': 'x'}])
    [('a.B', 'SpeedMhz', 'megahertz', 20, 1000000.0)]
    >>> dbus_unit_rows([{'interface': 'a.B', 'property': 'Uptime', 'unit': 'nanoseconds', 'stated_in': 'x'}])
    [('a.B', 'Uptime', 'nanoseconds', 21, 1e-09)]
    >>> dbus_unit_rows([{'interface': 'a.B', 'property': 'P', 'unit': 'furlongs'}])
    Traceback (most recent call last):
    ...
    ValueError: common/dbus_units.json: a.B P: unit 'furlongs' is not one of megahertz, kilohertz, nanoseconds
    >>> dbus_unit_rows([{'interface': 'a.B', 'property': 'P', 'unit': 'megahertz'}] * 2)
    Traceback (most recent call last):
    ...
    ValueError: common/dbus_units.json: a.B P is listed twice
    >>> dbus_unit_rows([{'interface': 'a.B', 'unit': 'megahertz'}])
    Traceback (most recent call last):
    ...
    ValueError: common/dbus_units.json: an entry needs interface, property and unit
    """
    rows, seen = [], set()
    for e in entries:
        if not all(isinstance(e.get(k), str) and e.get(k) for k in ('interface', 'property', 'unit')):
            raise ValueError('common/dbus_units.json: an entry needs interface, property and unit')
        key = (e['interface'], e['property'])
        if e['unit'] not in CONVERSIONS:
            raise ValueError(f"common/dbus_units.json: {key[0]} {key[1]}: unit {e['unit']!r} is not one of "
                             f"{', '.join(CONVERSIONS)}")
        if key in seen:
            raise ValueError(f'common/dbus_units.json: {key[0]} {key[1]} is listed twice')
        seen.add(key)
        to_unit, factor = CONVERSIONS[e['unit']]
        rows.append((key[0], key[1], e['unit'], PLDM_NUMBER[to_unit], float(factor)))
    return rows


if sys.argv[1:] == ['--check']:
    import doctest
    r = doctest.testmod()
    print(f'self-check: {r.attempted} examples, {r.failed} failed')
    sys.exit(1 if r.failed else 0)

lz_path, nv_path, out = sys.argv[1:4]
baseline = None
if '--baseline-ledger' in sys.argv:
    baseline = json.load(open(sys.argv[sys.argv.index('--baseline-ledger') + 1]))
lz = json.load(open(lz_path)); nv = json.load(open(nv_path))
specs = {t['Id']: t for t in lz['SensorSpecs']}
nvs = {s['schema_id']: s for s in nv['schemas']}
schemas = sorted(lz['DeviceSchemas'], key=lambda s: s['Id'])

lines = [
    '// SPDX-License-Identifier: Apache-2.0',
    '// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.',
    '',
    '// GENERATED at build time by catalogue/tools/build_catalogue.py from the',
    f'// catalogue sources (catalogue/src), revision {lz["Revision"]}. Not committed;',
    '// edit the sources and rebuild (see catalogue/README.md).',
    '',
    '#pragma once',
    '',
    '#include <nst/types.hpp>',
    '',
    '#include <array>',
    '#include <cstdint>',
    '',
    'namespace tal::nst',
    '{',
    f'inline constexpr const char* catalogue_revision = {q(lz["Revision"])};',
    f'inline constexpr uint32_t iana_id = {lz["IanaId"]};',
    '',
]
ns_taken = {}
for schema in schemas:
    ns = check_ident('tal::nst', schema['Name'], ns_taken, reserved=('catalogue_revision', 'iana_id', 'rows', 'knob_rows', 'schema_infos'))
    taken = {}
    idents = {s['Name']: check_ident(f'tal::nst::{ns}', s['Name'], taken, reserved=('schema_id', 'info', 'knobs')) for s in schema['Sensors']}
    active = [s for s in schema['Sensors'] if s.get('Status', 'active') == 'active']
    lines.append(f'/** {comment(schema.get("Description", schema["Name"]))} (device type "{comment(schema.get("Type", ""))}", schema id {schema["Id"]}). */')
    lines.append(f'namespace {ns}')
    lines.append('{')
    lines.append(f'inline constexpr uint32_t schema_id = {schema["Id"]};')
    lines.append(f'inline constexpr SchemaInfo info{{schema_id, {q(schema["Name"])}, {q(schema.get("Type", ""))}}};')
    for s in sorted(active, key=lambda s: s['IdOffset']):
        desc = comment(s.get('Description', ''))
        # {schema_id, offset, "name", catalogue_revision}: the revision lets the module check a producer built from another
        # catalog once, at the first sight of a value (contract v3 C.6).
        lines.append(f'inline constexpr Definition {idents[s["Name"]]}{{schema_id, {s["IdOffset"]}, {q(s["Name"])}, catalogue_revision}}; // {desc}')
    knobs = nvs.get(schema['Id'], {}).get('knobs', [])
    if knobs:
        ktaken = {}
        lines.append('/** Knobs of this device type (catalogue knobs[]; only `type` reaches libnst). */')
        lines.append('namespace knobs')
        lines.append('{')
        for k in knobs:
            kid = check_ident(f'tal::nst::{ns}::knobs', k['name'], ktaken)
            enum = KNOB_ENUM.get(k['type'])
            if enum is None:
                sys.exit(f'tal::nst::{ns}::knobs::{kid}: knob type {k["type"]} is not in the libnst pin (types 1 and 2); keep the row with announce=false or wait for the library')
            lines.append(f'inline constexpr KnobDefinition {kid}{{schema_id, {q(k["name"])}, {enum}, {"true" if k["announce"] else "false"}, {q(k["description"])}}};')
        lines.append('} // namespace knobs')
    lines.append(f'}} // namespace {ns}')
    lines.append('')
try:
    units = dbus_unit_rows(json.load(open(DBUS_UNITS))['dbus_units'])
except ValueError as ex:
    sys.exit(str(ex))
lines.append('/** D-Bus properties whose unit is not a wire unit (common/dbus_units.json): the module converts a value')
lines.append(' *  that rides on a record of such a property to the unit of its catalog row. */')
lines.append(f'inline constexpr std::array<DbusUnit, {len(units)}> dbus_units{{{{')
for interface, prop, unit, pldm, factor in units:
    lines.append(f'    {{{q(interface)}, {q(prop)}, {q(unit)}, {pldm}, {factor!r}}},')
lines.append('}};')
lines.append('')
lines.append('/** One entry per catalogue row (active or not); producers use the named constants above. */')
lines.append('inline constexpr DefinitionRow rows[] = {')
for schema in schemas:
    for s in sorted(schema['Sensors'], key=lambda s: s['IdOffset']):
        t = specs[s['SensorSpec']]
        unit = PLDM_NUMBER.get(t['Unit'].split('.', 1)[1], 0) if t['Unit'].startswith('pldm.') else 0
        act = 'true' if s.get('Status', 'active') == 'active' else 'false'
        lines.append(f'    {{Definition{{{schema["Id"]}, {s["IdOffset"]}, {q(s["Name"])}, catalogue_revision}}, {q(t["Type"])}, {unit}, {act}}},')
lines.append('};')
lines.append('')
lines.append('/** Every knob definition of every schema. */')
lines.append('inline constexpr const KnobDefinition* const knob_rows[] = {')
for schema in schemas:
    ns = ident(schema['Name'])
    for k in nvs.get(schema['Id'], {}).get('knobs', []):
        lines.append(f'    &{ns}::knobs::{ident(k["name"])},')
lines.append('};')
lines.append('')
lines.append('// Every schema\'s SchemaInfo, for the module\'s lookup by schema id (device detail on the wire manifest).')
lines.append('inline constexpr const SchemaInfo* const schema_infos[] = {')
for schema in schemas:
    lines.append(f'    &{ident(schema["Name"])}::info,')
lines.append('};')
lines.append('/** The catalogue schema with this id, or nullptr. */')
lines.append('inline constexpr const SchemaInfo* schemaInfo(uint32_t schemaId)')
lines.append('{')
lines.append('    for (const SchemaInfo* s : schema_infos)')
lines.append('    {')
lines.append('        if (s->schemaId == schemaId)')
lines.append('        {')
lines.append('            return s;')
lines.append('        }')
lines.append('    }')
lines.append('    return nullptr;')
lines.append('}')
lines.append('')
lines.append('} // namespace tal::nst')
lines.append('')
open(out, 'w').write('\n'.join(lines))
if baseline is not None:
    for schema in schemas:
        known = baseline.get(schema['Name'], {}).get('sensors', {})
        for s in sorted(schema['Sensors'], key=lambda s: s['IdOffset']):
            if s['Name'] not in known:
                status = '' if s.get('Status', 'active') == 'active' else f' ({s["Status"]}, no constant)'
                print(f'new constant: tal::nst::{ident(schema["Name"])}::{ident(s["Name"])} offset {s["IdOffset"]}{status}')
print(f'{out}: {sum(1 for s in schemas for d in s["Sensors"] if d.get("Status", "active") == "active")} definitions, '
      f'{sum(len(nvs.get(s["Id"], {}).get("knobs", [])) for s in schemas)} knobs in {len(schemas)} schemas, revision {lz["Revision"]}')
