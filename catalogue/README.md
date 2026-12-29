# NST catalog (NVIDIA device schemas) — sources, tools and generated outputs

The catalog is the single source of truth for what a NST sensor id means and which knobs a device type offers.
It lives here, with the module that loads it, so that a producer naming a definition the catalog does not define
fails to compile.

| what | where | how it is made |
|---|---|---|
| sources (hand-edited, reviewed) | `src/revision.json` (catalog revision and manufacturer), `src/sensor_types.json` (types in use), `src/devices/*.json` (one file per device type: header, `sensors[]`, `knobs[]`), `src/allocations.json` (the offset ledger, written by the merge tool, never by hand) | reviewed MRs |
| libnst schema database | `<build>/lib/gen/nst/nvidia-5703.schemadb.json` (schema_db.fbs format), compiled by flatc to `nvidia-5703.schemadb.bin`, installed to `/usr/share/nst/schemas`; the module loads it with `tal::nst::SchemaDatabase::Load` | `tools/build_catalogue.py`, run by meson |
| NVIDIA catalog | `<build>/lib/gen/nst/catalogue.nvidia.json`: knobs and whatever libnst has no field for | same run |
| definition constants | `<build>/lib/gen/nst/definitions.hpp` (`tal::nst::<schema>::<sensor>`, `::knobs::<knob>`, `schema_id`, `info`, `catalogue_revision`; every `Definition` carries `catalogue_revision` as its `revision` member; how the module checks it is in `lib/nst/README.md`, "Sensor and knob identity"), installed to `/usr/include/nst` | same run (`tools/gen_definitions.py`) |
| checks | `tools/validate.py` (libnst JSON Schema + cross references), `tools/spec_check.py` (specification rules R1..R10) | both run in the build |
| libnst format files | `tools/libzapp/schema_db.fbs`, `tools/libzapp/zapp-manifest.schema.json`, vendored with `PROVENANCE.md` | refreshed when the libnst pin moves |

**What goes where.** Every sensor row and every sensor type is handed to libnst in full (name, type, period,
status, description; the offset from the ledger). Of a knob row only `type` is a libnst value (the wire KnobType);
`name`, `announce` and `description` stay NVIDIA-only until the specification gives knobs a schema. The build enforces
this: the merge writes the libnst file from the sensor side and the NVIDIA file from the knob side.

**A device file** (`src/devices/<schema>.json`): header `name`, `class_id` (the schema id, a plain device-type
number unique inside IANA 5703), `type` (device type on the wire manifest), `description`; `sensors[]` rows
`{name, type, period, description[, status]}` where `type` names a row of `sensor_types.json`, `period` is the
cadence contract ("150ms", "30s"), `status` is written only for deferred or retired rows; `knobs[]` rows
`{name, type, announce, description}` where the mode (one-shot, persistent) is part of the name, `type` is a spec
KnobType and `announce` says whether the module puts the knob on the NST wire. The manufacturer of every schema is
the `manufacturer` value of `src/revision.json`, applied by the merge; it is not written per device file.

**Unit of a D-Bus property** (`common/dbus_units.json`, outside the catalog): a row states the unit of the wire, and
a producer hands a value over in the unit of its D-Bus property. Where the two differ (a GPU clock frequency is
megahertz on D-Bus, hertz on the wire), the property is listed once in `common/dbus_units.json`:
`{interface, property, unit, stated_in}`. The interface definitions state a unit only in their description text,
so it is written down there with the sentence it was taken from. `gen_definitions.py` knows what each unit
converts to (megahertz, kilohertz: to Hertz; nanoseconds: to Seconds) and emits the table `tal::nst::dbus_units`
(interface, property, unit,
wire unit, factor); the module multiplies a value that rides on a record of a listed property when the row is in
that wire unit. A catalog row does not name its D-Bus property: the record does. Nothing of this is in the schema
database or on the wire.

**Where Redfish publishes the same value.** Every sensor row and every knob row also carries
`non_spec_long_description`. The name says what it is: a field of this catalog, not of the NST specification. Its
value is the Redfish location of the same value as one string, `<resource>#<property>`: the resource path under
`/redfish/v1/` (`{n}` for the device instance), then the JSON pointer of the property in that resource, for example
`/redfish/v1/Chassis/HGX_GPU_{n}/Sensors/HGX_GPU_{n}_TEMP_0#/Reading`. A value with several Redfish locations gives
a list of such strings; a value Redfish does not show gives `"none"`. The merge refuses a row without it. It is
documentation for people who compare an NST value with Redfish, and for the scale-out, where each new row has to
say which Redfish value it corresponds to. It is not handed to libnst and not installed: the merge does not copy
it, and `tools/build_catalogue.py` fails when a generated file carries the field or names a Redfish path.
`REDFISH.md` is the table generated from it (`python3 catalogue/tools/redfish_map.py catalogue/src
catalogue/REDFISH.md`); the build checks that it is current.

**A sensor type** (`src/sensor_types.json`): `{name, unit: {pldm: <DSP0251 code>}, type (value type), kind
(reading | limit | margin | counter | state | set-point), description}`; only types a shipped schema uses, added when
the first sensor of that type is added. Removed candidates are listed in COMMON_SENSOR_TYPES.md.

**Offsets.** Permanent and allocated, never computed or hand-written: an existing (schema, sensor name) keeps its
offset forever, a new name gets the next free one, a changed meaning is a new name (the merge refuses a type change on
an existing name). The build runs the merge with the ledger frozen; a name without an offset fails the build. Sensor
ids on the wire are the offsets (schema roots at base 0; repeated child parts, if a schema ever gains them, get 256-id
blocks through libnst Instances).

**Schema ids.** `class_id` as is (decision 2026-11-02): gpu 1, cpu 2, processor_module 3, gpu_sma 4, io_board_sma 5, bay_c_sma 6,
network_adapter 7, nvlink_port 8, pcie_port 9; a new kind of
hardware with its own identity takes the next free number; a shipped id is never reused.
