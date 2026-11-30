> **Superseded 27 Oct (evening):** the three stage files below still demonstrate additive growth, but their offsets use the earlier type·place·instance bit layout. The catalog now allocates offsets append-only from a ledger (see merge_schema_db.py and COMMON_SENSOR_TYPES.md rule 4); the growth invariants are unchanged.

# Adding groups and sensors to the schema database without touching what exists

Three files, each a superset of the previous, in the format NST uses (libnst schema database format; `python3 catalogue/tools/validate.py <file>` passes on all three).

| stage | what was added | sensor types | device schemas | GPU sensors | CPU sensors | child devices |
|---|---|---|---|---|---|---|
| 1 | base: temperature, power/energy, electrical types; GPU and CPU schemas; one GPU instance | 12 | 2 | 8 | 21 | 0 |
| 2 | a whole group: 8 link types + one shared Port child schema + child references on GPU (36 NVLink, 2 PCIe) and CPU (48 PCIe, 14 NVLink, 1 C2C); GPU instance gains 38 child instances | 20 | 3 | 8 | 21 | 5 |
| 3 | sensors: thermal margin (new type in an existing group), health/throttle group (3 types), 5 new GPU sensors and 4 new CPU sensors | 24 | 3 | 13 | 25 | 5 |

## Invariants checked across the stages

- stage 1 → 2: every (schema id, id offset) of stage 1 present and unchanged in stage 2: **yes**; every sensor type of stage 1 unchanged: **yes**; added sensors 8, added types 8.
- stage 2 → 3: every (schema id, id offset) of stage 2 present and unchanged in stage 3: **yes**; every sensor type of stage 2 unchanged: **yes**; added sensors 9, added types 4.

## How each kind of growth is done

- **New group** (stage 2): append sensor types with a new group number; if the group is a repeated part, add one child device schema and reference it from each parent with a child id. Existing offsets do not move because the ledger never reassigns an allocated offset (in the stage files, because the group number was the high part of the offset).
- **New type in an existing group** (stage 3, thermal margin): append a type with the next type index in that group; devices that have it add one sensor.
- **New sensors on a device** (stage 3): append sensors referencing existing types; the offset is the next free number of that schema in the ledger (in the stage files it was computed as group, type, instance, so a ninth DRAM temperature was instance 8 of the same type).
- **New device type**: a new device schema that references the common types; it brings new types only when none fits.
- **Second producer for a type** (CPU temperature from pldmd and from the SMA): same type id, same offset rule; the identity resolver makes both land on one device id.
- **Retire**: status retired on the sensor; the offset is never reused.

## Id offset convention used in the stage files (historical; not how offsets are assigned)

The stage files were written with a computed layout. The catalog does not use it: an offset is allocated by the merge tool from the append-only ledger `src/allocations.json` (next free number per schema, kept forever, never computed or hand-written; see README.md "Offsets"). The layout below only explains the numbers inside the three stage files.

`offset = group << 16 | type << 8 | instance` for device-level sensors; a child instance gets `sensor_id_base = 0x40000000 | child_id << 24 | index << 16` and uses the same offsets inside, so sensor id = base + offset is unique within the device URN and the same quantity has the same low 16 bits on every device type.

Example from stage 3: GPU die temperature = 0x00010100; GPU DRAM power = 0x00020200; CPU DRAM temperature 5 = 0x00010205; GPU NVLink port 7 correctable errors = 0x41070000 + 0x00050400.
