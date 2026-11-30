#!/usr/bin/env python3
"""Emit the static part of the NST Redfish SensorManifest (spec 1.5 section 15.3) from the libnst schema database
JSON: SensorTypes and, per schema id, DeviceSchema plus that schema's sensor rows in the specification's key names.

usage: emit_static_manifest.py <libnst.json> <out sensor-manifest.static.json>

bmcweb reads this file (installed beside the compiled database) and composes the Devices block from the
com.nvidia.Telemetry.Nst.Device objects the producers publish: for each device, its SchemaId selects the
schema here and its SensorIds select rows of "Sensors" (keyed by sensor id). No process serves this file.
"""
import json
import sys

lz = json.load(open(sys.argv[1]))
units = {}
for t in lz['SensorSpecs']:
    unit = t['Unit'].split('.', 1)[1] if '.' in t['Unit'] else t['Unit']
    units[str(t['Id'])] = {'Unit': unit, 'Type': t['Type'], 'DataType': t['Type'], 'Description': t.get('Description', ''),
                           'Metadata': {m['Key']: m['Value'] for m in t.get('Metadata', [])}}
schemas = {}
for s in lz['DeviceSchemas']:
    schemas[str(s['Id'])] = {
        'DeviceSchema': {'Name': s['Name'], 'Version': s.get('Version', ''), 'Type': s.get('Type', ''),
                         'Manufacturer': s.get('Manufacturer', ''), 'Model': s.get('Model', ''), 'HWRevision': s.get('HWRevision', '')},
        'Sensors': {str(d['IdOffset']): {'Name': d['Name'], 'SensorTypeId': str(d['SensorSpec']), 'Periodms': d.get('PeriodMs', 0),
                                         'Description': d.get('Description', ''), 'Status': d.get('Status', 'active')}
                    for d in s['Sensors']}}
json.dump({'Revision': lz['Revision'], 'IanaId': lz['IanaId'], 'SensorTypes': units, 'Schemas': schemas}, open(sys.argv[2], 'w'), indent=1)
print(f"static manifest: {len(units)} sensor types, {len(schemas)} schemas -> {sys.argv[2]}")
