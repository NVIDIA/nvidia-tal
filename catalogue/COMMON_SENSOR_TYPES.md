# Common sensor type catalog — draft v1 (27 Oct 2026, evening): bounded types

**Decision (user, 27 Oct):** a sensor type is **unit × kind** only. The set is defined once and frozen (24 types today) and changes only when the
spec or libnst adds a unit or a value type, or a new kind is agreed (reading, limit, margin, counter, state, set-point). *What a sensor is
measured on* (device, Memory, VoltageRegulator, Board, Port, StorageDevice, Cache — Redfish PhysicalContext names) is a field of the sensor
definition in the device schema (for grouping and review), not a type dimension and not part of the id. Scaling (new devices, sensors, places, instances) never
touches the type list. Machine form: source split by ownership under `src/` (sensor_types.json frozen list; children/port.json; devices/<type>.json one per device type, references by name; platforms/vr-nvl.json instances) and merged by tools/merge_schema_db.py into the libnst schema database JSON (`nvidia-5703.schemadb.json`, compiled by flatc at build time; validate.py passes). Ids are assigned by the merge, never by hand. The group tables
below (v0, written when measured-on was still a type dimension) now read as the **sensor definitions** each device carries; the type is the
unit × kind column pair.

Purpose: one sensor type catalog shared by every device type. A device-type entry (GPU, Grace CPU, SMA, NIC, switch, hot-swap controller, NVMe)
references these types and adds its own only when no common type fits. The more a device entry references, the less there is to define,
review and explain per device.

How a type is defined (spec 13.2.9.1 SensorTypeSpec plus two attributes carried as metadata):

| field | vocabulary | why fixed |
|---|---|---|
| unit | PLDM sensor units only (DSP0248 Table 75 names, plus the OEM placeholder); the spec's Unit union also allows Redfish reading types, which this catalog does not use (decision S30, 4 Nov 2026) | wire vocabulary, owned by DMTF/the spec |
| data type | spec list: float32, float64, int16, uint16, int32, uint32, bool, byte | wire |
| kind | reading · limit · margin · counter · state · set-point | six words (the vocabulary of README.md and `src/sensor_types.json`); grows only by agreement |
| measured on | Redfish PhysicalContext names (CPU, GPU, Memory, VoltageRegulator, Board, Intake, Exhaust, NetworkingDevice, StorageDevice, SystemBoard, PowerSupply, Chassis, LiquidInlet …) | standard enum, owned by DMTF |
| description | one line, plain words | the only free text |

Identity of a type = unit + kind (the decision above); *measured on* and the description belong to the sensor definition, so die and
memory temperature are two sensor definitions of the one type `temperature`, not two types. Two sensors of the same type on one device are
told apart by their names and labels. Offsets come from the ledger (README.md "Offsets"); the same quantity does not carry the same id
on different device types.

Sources behind this draft: the GPU (libnsm/NSM commands), SMA (NSM numeric sensors), Grace CPU (PLDM PDR set as read on the bench), and the
BMC-side producers (ConnectX via PLDM, PDB hot-swap controllers via PMBus, NVMe-MI, board thermistors, leak detectors). Device columns say
where the type is known to exist today; a dot means not seen yet, not "impossible".

## Group 1 — temperature

| type | kind | unit | measured on | data type | GPU | SMA | CPU | NIC | PDB | NVMe | board |
|---|---|---|---|---|---|---|---|---|---|---|---|
| die temperature | reading | DegreesC | device (GPU / CPU / NetworkingDevice / StorageDevice) | float32 | ✓ | ✓ | ✓ | ✓ | · | ✓ | · |
| memory temperature | reading | DegreesC | Memory | float32 | ✓ | · | ✓ (×8) | · | · | · | · |
| voltage-regulator temperature | reading | DegreesC | VoltageRegulator | float32 | · | ✓ | ✓ | · | ✓ | · | · |
| board temperature | reading | DegreesC | Board / SystemBoard / Intake / Exhaust | float32 | · | ✓ (bus bar, GPU VR) | · | · | · | · | ✓ |
| thermal limit | limit | DegreesC | device | float32 | ✓ | · | ✓ (×3: limit, compute overt, system overt) | · | · | · | · |
| memory thermal limit | limit | DegreesC | Memory | float32 | · | · | ✓ (×4) | · | · | · | · |
| thermal margin to throttle | reading | DegreesC | device | float32 | ✓ (TLIMIT) | · | · | · | · | · | · |

## Group 2 — power and energy

| type | kind | unit | measured on | data type | GPU | SMA | CPU | NIC | PDB | NVMe | board |
|---|---|---|---|---|---|---|---|---|---|---|---|
| device power | reading | Watts | device | float32 | ✓ | · | ✓ | ✓ | · | · | · |
| memory power | reading | Watts | Memory | float32 | ✓ (DRAM) | · | · | · | · | · | · |
| rail / regulator power | reading | Watts | VoltageRegulator | float32 | · | ✓ (HSC, HSCC) | ✓ (CPU rail, SoC rail) | · | ✓ (×4 HSC) | · | · |
| peak power | reading | Watts | device | float32 | ✓ | · | · | · | · | · | · |
| energy | counter | Joules | device | float64 (64-bit on device) | ✓ | ✓ | ✓ | · | · | · | · |
| power limit, enforced | limit | Watts | device | float32 | ✓ | · | ✓ (EDPc, EDPp) | · | · | · | · |
| power limit, requested | limit | Watts | device | float32 | ✓ (persistent, one-shot) | · | ✓ (TDP, EDPp × volatile/non-volatile) | · | · | · | · |
| power limit range | limit | Watts | device | float32 | ✓ (min, max) | · | ✓ | · | · | · | · |

## Group 3 — electrical

| type | kind | unit | measured on | data type | GPU | SMA | CPU | NIC | PDB | NVMe | board |
|---|---|---|---|---|---|---|---|---|---|---|---|
| voltage | reading | Volts | VoltageRegulator (input / output as instances) | float32 | ✓ | ✓ (×4) | ✓ (CPU, SoC) | · | ✓ (×8) | · | · |
| current | reading | Amps | VoltageRegulator | float32 | · | · | · | · | ✓ (×4) | · | · |
| leak detector level | reading | Volts | LiquidInlet / Board | float32 | · | ✓ | · | · | · | · | ✓ |

## Group 4 — clocks and utilization

| type | kind | unit | measured on | data type | GPU | SMA | CPU | NIC | PDB | NVMe | board |
|---|---|---|---|---|---|---|---|---|---|---|---|
| clock frequency | reading | Hertz | device (core / graphics / memory as instances) | float32 | ✓ | · | ✓ (CPU, memory controller) | · | · | · | · |
| clock limit | limit | Hertz | device | float32 | ✓ (requested min/max, present min/max) | · | ✓ (power hint) | · | · | · | · |
| utilization | reading | Percentage | device (engine / core as instances) | float32 | ✓ (GPM, 20 metrics) | · | ✓ (×88 cores) | · | · | · | · |
| memory capacity used | reading | Percentage | Memory | float32 | ✓ | · | · | · | · | · | · |

## Group 5 — links (child device type "Port", reused by every device with ports)

| type | kind | unit | measured on | data type | GPU | SMA | CPU | NIC | switch | NVMe | board |
|---|---|---|---|---|---|---|---|---|---|---|---|
| link state | state | enum | Port (PCIe / NVLink / C2C flavour as port attribute) | uint16 | ✓ | · | ✓ (48 PCIe, 14 NVLink, 1 C2C) | ✓ | ✓ | · | · |
| link speed | reading | bits per second (OEM unit or Gbps) | Port | float32 | ✓ | · | ✓ | ✓ | ✓ | · | · |
| link width | state | Counts (lanes) | Port | uint16 | ✓ | · | ✓ | ✓ | ✓ | · | · |
| correctable errors | counter | CorrectedErrors | Port | uint32 | ✓ | · | · | · | ✓ | · | · |
| uncorrectable errors | counter | UncorrectableErrors | Port | uint32 | ✓ | · | · | · | ✓ | · | · |
| replay / recovery count | counter | Counts | Port | uint32 | ✓ | · | · | · | ✓ | · | · |
| bytes received / transmitted | counter | Bytes | Port | float64 (64-bit on device) | ✓ | · | ✓ | · | · | · | · |
| bandwidth | reading | bits per second | Port | float32 | ✓ (NVLink raw/data rx/tx) | · | · | · | · | · | · |

## Group 6 — health and throttling

| type | kind | unit | measured on | data type | GPU | SMA | CPU | NIC | PDB | NVMe | board |
|---|---|---|---|---|---|---|---|---|---|---|---|
| health | state | enum | device | uint16 | ✓ | ✓ | ✓ | ✓ | · | ✓ | ✓ |
| throttle reasons | state | bitmask (Bits) | device | uint32 | ✓ | · | ✓ | · | · | · | · |
| throttle duration | counter | Seconds | device (reason as instance) | float64 | ✓ | · | ✓ | · | · | · | · |
| power-break / EDP violation | state | enum | device | uint16 | ✓ | · | ✓ | · | · | · | · |
| presence | state | enum | device | bool | ✓ | ✓ | · | · | · | · | · |

## Group 7 — memory health (child device type "MemoryController" or device)

| type | kind | unit | measured on | data type | GPU | SMA | CPU | NIC | PDB | NVMe | board |
|---|---|---|---|---|---|---|---|---|---|---|---|
| ECC correctable count | counter | CorrectedErrors | Memory | uint32 | ✓ | · | · | · | · | · | · |
| ECC uncorrectable count | counter | UncorrectableErrors | Memory | uint32 | ✓ | · | · | · | · | · | · |
| row remap / spare channel | counter / state | Counts / enum | Memory | uint32 | ✓ | · | ✓ (spare channel, performance degrade) | · | · | · | · |
| ECC mode | state | enum | Memory | uint16 | ✓ | · | · | · | · | · | · |

## Group 8 — environment and media

| type | kind | unit | measured on | data type | GPU | SMA | CPU | NIC | PDB | NVMe | board |
|---|---|---|---|---|---|---|---|---|---|---|---|
| leak detected | state | enum | LiquidInlet / Board | bool | · | ✓ | · | · | · | · | ✓ |
| altitude pressure | reading | Pascals | device | float32 | ✓ | · | · | · | · | · | · |
| drive status | state | enum | StorageDevice | uint16 | · | · | · | · | · | ✓ | · |

## Group 9 — set-points (controls, written through the actuation path, reported as state)

| type | kind | unit | measured on | data type | GPU | SMA | CPU |
|---|---|---|---|---|---|---|---|
| power cap set-point | set-point | Watts | device | float32 | ✓ | · | ✓ |
| clock limit set-point | set-point | Hertz | device | float32 | ✓ | · | ✓ |
| power smoothing profile | set-point | enum / Watts per second | device | mixed | ✓ | · | · |

## Device-specific today (not in the common catalog until a second device needs them)

| type | device | note |
|---|---|---|
| histograms (12) | GPU | bucketed distributions; shape differs from every other type |
| power smoothing admin override fields | GPU | several fields, one feature |
| FPGA diagnostics, SMA event configuration | SMA | platform management, not device telemetry |
| per-port GPM port metrics | GPU | candidates for Group 5 once NIC equivalents are confirmed |

## Rules that keep it common

1. A device entry references common types; it may add a type only when no common type matches on unit and kind (the two type dimensions, see the decision at the top). **New type vs new definition vs instance test:** same unit and kind → the existing type; what differs is then either the place it is measured on → a new *sensor definition* of that type with its own name and `measured_on` (die vs memory temperature, total vs DRAM power, utilization vs cache hit rate are each two definitions of one type), or nothing but the repeat → an instance (DRAM temperatures 0–7, HSC/HSCC, 88 cores); a different kind (TLIMIT margin vs temperature), a different unit, or a different data type → new type. Measured-on and labels never make a type.
2. Repeats of one type on one device are instances, never new types. Labels carry the human name.
3. Child device types (Port, MemoryController, Core, VoltageRegulator) are shared schemas; every device with ports uses the same Port schema.
4. Offsets are allocated append-only per device schema from the ledger (src/allocations.json) and carry no structure; an existing sensor name keeps its offset forever, a changed meaning is a new name. The same sensor has the same offset on every device of its type; across device types meaning is looked up per schema (decision 27 Oct, user).
5. New common types need two device types that carry them, or one device type plus a named consumer.
6. Units come from the spec's unit table; a quantity with no unit there is deferred (defined, not streamed) and the unit is raised with the NST team. Bit rate is the only case today; NVBMC uses no OEM units.

## Open decisions for the first review

- GPU: total power vs DRAM power are two types (device vs Memory). TLIMIT is "thermal margin", not a thermal limit.
- CPU: three thermal limits — one type with three instances, or three types. Proposal: one type, instances, labels.
- CPU power limits: TDP / EDPp × volatile / non-volatile — proposal: "power limit, requested" with four instances.
- Link speed unit: the spec has no bits-per-second unit; proposal: OEM unit until the spec adds one.
- Energy and byte counters are 64-bit on the device: float64 until the Int64 ask is answered.

## Ownership and duplicates (rule added 27 Oct, problem 3)

1. Every producer's sensor is its own sensor definition. Two sensors are never merged into one quantity on an assumption, however similar the names.
2. Two definitions become instances of one quantity only when the device owner confirms they are the same physical measurement; then exactly one producer is primary (instance 0) and the others are higher instances, streamed when the primary is absent or when selected.
3. A sensor lives in the schema, and streams under the URN, of the device it is a property of — never of the producer that reads it. The CPU's die-sensor-0 and SoC temperatures are CPU sensors even though the module SMA reads them; nsmd streams them under the CPU URN, which it obtains through the shared identity resolver (decision 4). They remain distinct definitions (instances 1 and 2) from the CPU-reported average (instance 0).

## Candidate types removed from sensor_types.json on 13 Nov 2026

Not used by any shipped device schema; re-add a row when the first sensor of that type is added (unit x kind as before).

| name | kind | group | unit (pldm) | type |
|---|---|---|---|---|
| power_setpoint | set-point | power_energy | 7 | float32 |
| voltage | reading | electrical | 5 | float32 |
| current | reading | electrical | 6 | float32 |
| frequency | reading | clock_utilisation | 20 | float32 |
| frequency_limit | limit | clock_utilisation | 20 | float32 |
| frequency_setpoint | set-point | clock_utilisation | 20 | float32 |
| ratio | reading | clock_utilisation | 65 | float32 |
| rate_bps | reading | links | 255 | float32 |
| count | counter | links | 67 | uint32 |
| corrected_errors | counter | links | 80 | uint32 |
| uncorrectable_errors | counter | links | 81 | uint32 |
| bytes | counter | links | 61 | float64 |
| lanes | reading | links | 67 | uint16 |
| state | state | health_throttle | 0 | uint16 |
| flags | state | health_throttle | 60 | uint32 |
| present | state | health_throttle | 0 | bool |
| duration | counter | health_throttle | 21 | float64 |
| pressure | reading | environment_media | 66 | float32 |
