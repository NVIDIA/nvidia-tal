# Wire type alignment of the NST module

Reference of record: the libnst the platform recipe installs (zapp main; types first recorded at `5d3df0df`, 10 Nov 2026; layout unchanged since `8118c782`):
`nst_api.h` (library API), `api/flatbuffer/telemetry/v1/zapp.fbs` (wire
schema, normative for structure) and `zapp-spec.rst` (behavior). Where the
`.rst` prose and the `.fbs` disagree, the `.fbs` plus `nst_api.h` at the pin
win; the two known cases are listed at the end.

Comment form used on every wire-facing declaration in `lib/`:
`// api: nst::<symbol> <type>` for the library boundary and
`// wire: zapp.fbs <table>.<field> <type> (pin 5d3df0df)` for the schema;
`design cap L9` marks a catalog limit that is narrower than the wire.

Rules applied:

- every value is stored in a type that holds the full wire range, or in a
  type whose narrower range is a documented design cap checked before use;
- the only `uint32 -> int32` conversion is `NstModule::wireSensorId()`, a
  checked conversion against `kWireMaxSensorId`;
- value conversions to integer sensor types saturate and are counted
  (`Counters::valuesSaturated`) instead of narrowing silently;
- enum-to-enum conversions are pinned by `static_assert` on the values.

## Table

| where (file:symbol) | our type | library API type (nst_api.h) | wire type (zapp.fbs) | match | note |
|---|---|---|---|---|---|
| lib/include/tal.hpp:`Definition::schemaId` | `uint32_t` | `Nst::AddDevice(…, uint32_t schema_id, …)` "compact 28-bit" | `Namespace.schema_id: uint32` | yes (wider than the 28-bit design value) | valid 0..0x0FFFFFFF, checked at `SchemaDb::parse` (`maxSchemaId`); a producer value must exist in the loaded catalog or the registration is refused (`unmapped`) |
| lib/include/tal_definitions.hpp:`Definition::idOffset` | `uint32_t` | part of `SensorInfo::sensor_id int32_t` | part of `Reading.sensor_id: int32` / `Sensor.sensor_id: int32` | yes, by cap | format admits 1..0x7FFFFFFF (`SchemaDb::maxIdOffset`, parse); module admits 1..`kMaxSensorId` (0xFFFF, design cap L9) at `registerTelemetry` before the shift |
| lib/include/tal_nst.hpp:`SensorMeta::slot` | `uint32_t` | part of `SensorInfo::sensor_id int32_t` | part of `Reading.sensor_id: int32` | yes, by cap | 0..`kMaxSlot` (0xFF, design cap L9) checked at `registerTelemetry` before the shift |
| lib/include/tal.hpp:`KnobType` | `enum : uint16_t {1, 2}` | `nst::KnobType : uint16_t {CPU_POWER = 1, GPU_POWER = 2}` | actuation.fbs `KnobType` (spec 19.2 values 1, 2; file not in the pin copy) | yes | values pinned by `static_assert` in nst_module.cpp and nst_knobs.hpp |
| lib/include/tal.hpp:`KnobStatus` | `enum` (int) | `nst::ActuationStatus : uint8_t` | actuation.fbs `ActuationStatusCode` (spec 19.5) | mapped | order equals `nst_knobs::Status` (static_assert); the one wire mapping is `nst_knobs::toActuationStatus` (Timeout -> FAILED) |
| lib/include/tal.hpp:`KnobApply` value | `double` | `PowerKnobCallback(…, float watts)` | `CPUPowerKnob.value` / `GPUBasePowerWatts.value` (spec 19.2, watts) | yes (widening) | float -> double at nst_module.cpp `workerRegisterKnob` |
| common/utills.hpp:`TelemetryData::definition` | `const tal::nst::Definition*` | none (selects the catalog row: `SchemaDatabase::FindSensor` by schema id and name) | none (the row's `Sensor.sensor_id` reaches the wire through `Registration::sensorId`) | n/a | contract v3: null = not a NST value; appended after `timestamp` |
| common/utills.hpp:`TelemetryData::identity` | `std::string_view` | none (hashed: `deviceIdFromUuid`) | `DeviceURN.device_id: uint64` (low 62 bits of SHA-256) | n/a | contract v3: the device's MCTP UUID text; content compared per record, copied into `SensorMeta::identity` at first sight; empty = dropped |
| lib/include/tal.hpp:`Definition::revision` | `const char*` | none | none | n/a | the generated header's `catalogue_revision`; compared once per process with the installed database's `.revision` sidecar (`revisionMismatch`) |
| lib/include/tal.hpp:`KnobMeta::definition` | `const KnobDefinition*` (`schemaId uint32_t`, `type KnobType`) | `Nst::AddDevice schema_id uint32_t`; `KnobType` as below | `Namespace.schema_id: uint32`; spec 19.2 `KnobType` | yes | same range and checks as `Definition::schemaId`; refused if not in the catalog |
| lib/include/tal.hpp:`KnobMeta::identity`, `KnobMeta::anchorPath` | `std::string_view` (copied under `mutex_`) | identity -> `DeviceLocator::uuid` via `locatorUuid`; anchorPath none | spec 19.2 `UUID`; none | n/a | an empty identity holds the knob by anchor path until the anchor's first record (C.8); the locator index is always `kLocatorIndexOmitted` (0xFFFFFFFF, spec 1.5 14.6.1) |
| lib/include/tal.hpp:`Identity::Tier` | `enum` (int) `{1..4}` | none (selects the `locatorUuid` rule) | none | n/a | values equal `nst_identity::Tier` (static_assert); the tier is neither sent nor digested, so it carries no fixed width (CG3) |
| lib/include/tal_nst.hpp:`Registration::deviceId` | `uint64_t` | `Nst::AddDevice(…, uint64_t device_id)` "compact 62-bit" | `DeviceURN.device_id: uint64` | yes | masked by `nst_identity::deviceIdMask` (bits 64-65 of the UUIDv8 are the library's) |
| lib/include/tal_nst.hpp:`Registration::sensorId` | `uint32_t` | `SensorInfo::sensor_id int32_t`, `Device::AcquireReading(int32_t …)`, `Device::RemoveSensor(int32_t)` | `Reading.sensor_id: int32`, `Sensor.sensor_id: int32` | checked conversion | <= `kMaxSensorId` (design cap L9); converted in ONE place, `NstModule::wireSensorId()` (throws above `kWireMaxSensorId`, unreachable under the cap) |
| lib/include/tal_nst.hpp:`Registration::precision` | `nst::Nst::Precision` | `Device::AcquireReading(…, Nst::Precision, …)` | selects the `InstanceReadings` union member | yes | from the catalog `type` string (`precisionFor`), which `parse` restricts to the 8 wire names |
| lib/include/tal_nst.hpp:`Item::value` -> `valueFor` | `double` | `Reading::Precision` variant (`int16_t, uint16_t, int32_t, uint32_t, float, double, uint8_t, bool`) | `InstanceReadings<Type>.values` | checked | integer targets saturate at the type's limits and count `valuesSaturated`; float32 may become +/-inf (representable); NaN dropped earlier (`nanSkipped`) |
| lib/include/tal_nst.hpp:`Item::timestamp`, `updateTelemetry(… uint64_t timestamp …)` | `uint64_t` | not passed; `AcquireReading(…, uint64_t interval_ms = 0)` | `InstanceReadings.start_ms: uint64` (library clock) | n/a | the producer timestamp never reaches the wire; the library stamps each value |
| lib/include/tal_nst.hpp:`kPacketSize` | `uint64_t` 1180 (was `size_t` + cast) | `ConfigValue uint64_t` for `ConfigKey::TRANSPORT_PACKET_SIZE` | `PayloadSize uint16` (spec 9.1; hard limit 65507) | yes | `static_assert(kPacketSize <= kWireMaxPacketSize)`; relay-measured bound, see comment |
| lib/include/tal_nst.hpp:`kManifestInterval` | `std::chrono::milliseconds` 300000 | none: the module's own round timer (`ConfigKey::MANIFEST_INTERVAL_MS` is no longer set, `MANIFEST_AUTO_SEND` is false) | none (timer) | n/a | |
| lib/include/tal_nst.hpp:`DeviceEntry::manifestSensors`, `manifestRoundAfter_` | `std::vector<int32_t>`, `std::optional<int32_t>` | `Device::DispatchSensorManifest(const int32_t* sensor_ids, size_t count)`: a contiguous run of the vector is passed as is | `Sensor.sensor_id: int32` | yes | the values `wireSensorId()` produced for `AddSensor`, sorted; at most `kManifestChunkSensors` (a `size_t`) per call |
| lib/include/tal_nst.hpp:`DeviceEntry::deviceId`, `DeviceEntry::schemaId` | `uint64_t`, `uint32_t` | `Nst::AddDevice` | `DeviceURN.device_id: uint64`, `Namespace.schema_id: uint32` | yes | same values as the registration |
| lib/include/tal_nst.hpp:`DeviceEntry::detail` | `nst::DeviceDetail` (7 `std::string`) | `nst::DeviceDetail` (per `SensorInfo` at `AddSensor`; re-`AddSensor` replaces the manifest entry) | `DeviceDetail` table, all `string`, `model_name` required | yes | no maximum length in zapp.fbs or spec 13.2.4 (checked); `model_name` forced non-empty (schema name, else "unknown"); `type`, `id`, `model_name`, `serial_number` filled from the producer's `describeDevice` per the schema rules (`nst_detail`, README.md); `manufacturer`, `model_version`, `hw_revision` left empty (not sent); the manifest must fit `kPacketSize` or the library throws (counted `Manifest`) |
| lib/include/tal_nst.hpp:`WireId` | `tuple<uint32_t, uint64_t, uint32_t>` | none (internal owner map) | `Namespace.schema_id`, `DeviceURN.device_id`, `Reading.sensor_id` | yes | sensor id stored unsigned, <= `kMaxSensorId` |
| lib/include/tal_nst.hpp:`Counters::*`, `libStats_` | `uint64_t` | `Nst::GetStatisticsCounter` returns `uint64_t` (only with `NST_ENABLE_STATISTICS`; sampled on the worker after each Dispatch into `libStats_`, see STATISTICS.md) | none | yes | our own counters, same width as the library statistics |
| lib/include/tal_nst.hpp:`SetConfig` bool/string keys | `bool`, `std::string` | `ConfigValue` `bool` / `std::string` (ACTIVE, MANIFEST_AUTO_SEND (always false), TELEMETRY_AUTO_SEND, ENDPOINT_URL, ACTUATION_ENDPOINT_URL) | none | yes | |
| lib/nst/nst_identity.hpp:`ianaNvidia` | `constexpr uint32_t` 5703 | `Nst::AddDevice(uint32_t iana_id, …)` | `Namespace.iana_id: uint32` | yes | the catalog also carries `SchemaDb::ianaId` (5703); `deviceFor` passes the constant |
| lib/nst/nst_identity.hpp:`deviceIdMask` | `constexpr uint64_t` 2^62-1 | `AddDevice device_id` "62-bit" | `DeviceURN.device_id: uint64` (UUIDv8 variant bits 64-65) | yes | |
| lib/nst/nst_identity.hpp:`schemaIdMask` | `constexpr uint32_t` 2^28-1 | `AddDevice schema_id` "28-bit" | `Namespace.schema_id: uint32` (UUIDv8 version bits 48-51) | yes | same bound as `SchemaDb::maxSchemaId` |
| lib/nst/nst_identity.hpp:`deviceIdFromUuid()` | returns `uint64_t` | `AddDevice device_id uint64_t` | `DeviceURN.device_id: uint64` | yes | result masked by `deviceIdMask` |
| lib/nst/nst_knobs.hpp:`KnobType` | `enum : uint16_t {1, 2}` | `nst::KnobType : uint16_t` | spec 19.2 `KnobType` | yes | `static_assert` on underlying type and both values; `toNstKnobType` is a value-preserving cast |
| lib/nst/nst_knobs.hpp:`Status` -> `toActuationStatus` | `enum` (int) | `nst::ActuationStatus : uint8_t` | spec 19.5 `ActuationStatusCode` | mapped (switch) | not a wire field itself (no fixed width, CG3); Ok->OK, InvalidValue->INVALID_VALUE, Failed->FAILED, Unsupported->UNSUPPORTED, InvalidKnob->INVALID_KNOB, Timeout->FAILED |
| lib/nst/nst_knobs.hpp:`KnobMeta::index` | `uint32_t` | `DeviceLocator::index uint32_t` | spec 19.2 `index` | yes | |
| lib/nst/nst_knobs.hpp:`locatorUuid()` / `Knob::locator.uuid` | `std::array<uint8_t, 16>` | `DeviceLocator::uuid std::array<uint8_t, 16>` ("every byte pattern is valid") | spec 19.2 `UUID` 16 opaque bytes (two LE words) | yes | DeviceUuid tier: RFC 4122 text order; other tiers: first 16 bytes of SHA-256 |
| lib/nst/nst_knobs.hpp:`Apply` value, `KnobRegistry::onRequest(…, float watts)` | `float` | `PowerKnobCallback float watts` | spec 19.2 watts | yes | |
| lib/nst/nst_schema_db.hpp:`SchemaDb::ianaId` | `uint32_t` | `AddDevice iana_id uint32_t` | `Namespace.iana_id: uint32` | yes | `requireU32` at parse |
| lib/nst/nst_schema_db.hpp:`DeviceSchema::schemaId` | `uint32_t` | `AddDevice schema_id uint32_t` | `Namespace.schema_id: uint32` | yes | parse refuses > `maxSchemaId` (28 bits) |
| lib/nst/nst_schema_db.hpp:`SensorDefinition::idOffset` | `uint32_t` | part of `SensorInfo::sensor_id int32_t` | part of `Reading.sensor_id: int32` | yes (fixed) | parse now admits 1..`maxIdOffset` (0x7FFFFFFF), the schema file's range; it accepted up to 0xFFFFFFFF before |
| lib/nst/nst_schema_db.hpp:`SensorTypeSpec::pldmUnit` | `std::optional<uint16_t>` | `nst::PLDMSensorUnits : uint16_t` | `PLDMSensorUnits: uint16` | yes | parse now admits enumerators only (0..86, 255); `unitFor` cast cannot narrow |
| lib/nst/nst_schema_db.hpp (`redfishUnit` removed) | not stored | `tal::nst::RedfishReadingType : uint16_t` | `zapp.fbs RedfishUnit` | n/a: catalog policy S30, PLDM units only; the loader refuses the Redfish member of the Unit union |
| lib/nst/nst_schema_db.hpp:`SensorTypeSpec::type` | `std::string` (8 names) | `Nst::Precision` via `precisionFor` | `InstanceReadings` union member | yes | parse refuses any other name |
| catalogue/tools/gen_definitions.py output `tal::nst::iana_id`, `<schema>::schema_id`, `Definition{schema_id, id_offset}` | `uint32_t`, `uint32_t`, `tal::nst::Definition` | as `Definition` rows above | as `Definition` rows above | yes | no type change needed; values come from the validated catalog |
| (not on the wire) sensor name, URN text, the key's devicePath | strings | none | none (zapp.fbs `Sensor` has no name field) | n/a | logs only |
| (not sent) `SensorInfo::redfish_metadata` | not set | `std::optional<RedfishSensorMetadata>` | `RedfishSensorMetadata.path: string` | n/a | left absent on purpose (no Redfish coupling in the catalog) |

## Mismatches found and fixed

1. `lib/nst/nst_module.cpp` `registerTelemetry`: comment claimed "libnst
   0.4.x carries sensor_id as uint16 on the wire"; the pin carries `int32`.
   Rewritten as the design cap L9 it is.
2. `lib/nst/nst_module.cpp` `registerTelemetry` / `sensorIdFor`:
   `(slot << 8) + idOffset` in 32-bit arithmetic could wrap for a catalog
   `id_offset` near the format's maximum and land below the cap. The id
   offset is now checked against `kMaxSensorId` before the add, and
   `sensorIdFor` computes in 64 bits and returns `UINT32_MAX` instead of a
   wrapped value.
3. `lib/nst/nst_module.cpp`: four `static_cast<int32_t>(reg->sensorId)`
   (AddSensor, AcquireReading x2, RemoveSensor) replaced by the one checked
   `NstModule::wireSensorId()`.
4. `lib/nst/nst_module.cpp` `valueFor`: `static_cast<int16_t/uint16_t/
   int32_t/uint32_t/uint8_t>(double)` was undefined for out-of-range values;
   now saturating with a `valuesSaturated` counter.
5. `lib/include/tal_nst.hpp` `kPacketSize`: `size_t` cast to `uint64_t` at
   the call; now `uint64_t` with `static_assert` against the 65507 hard
   limit.
6. `lib/nst/nst_schema_db.cpp`: `id_offset` accepted the full `uint32`
   range although the wire is `int32`; now 1..0x7FFFFFFF (the schema file's
   own range). Unit codes accepted any `uint16`; now the enumerator sets of
   the pin's `zapp.fbs`.
7. Enum conversions `tal::nst::KnobType -> nst_knobs::KnobType -> nst::KnobType`,
   `tal::nst::KnobStatus -> nst_knobs::Status`, `tal::Identity::Tier ->
   nst_identity::Tier` were unchecked `static_cast`s; values now pinned by
   `static_assert`.

## Narrower than the wire, kept on purpose

- Sensor id: `kMaxSensorId = 0xFFFF` is the catalog design cap (L9, 255
  child parts x 255 sensors per URN), not a wire width. The wire and the API
  carry `int32`; widening is a catalog layout decision, not a type change.
- Schema id: `uint32_t` holds the wire width; the 28-bit bound is the
  library's compact-value contract, checked at parse.
- Device id: `uint64_t` holds the wire width; the 62-bit bound is the
  library's compact-value contract, applied by `deviceIdFromUuid`.

No public type in `lib/include` had to change for the wire; `Definition::idOffset`
and `SensorMeta::slot` keep their `uint32_t` so producer literals compile
unchanged. Contract v3 added `TelemetryData::definition/identity`,
`Definition::revision` and the `KnobMeta` views listed above; none of them is
a wire field.

## Spec prose vs schema at the pin (schema wins)

1. `zapp-spec.rst` 13.2 describes `sensor_id` as `[uint8]` (max 64 bytes);
   `zapp.fbs` `Reading.sensor_id` / `Sensor.sensor_id` and `nst_api.h`
   `SensorInfo::sensor_id` are `int32`. The module follows the schema
   (LIMITATIONS L10 tracks the document fix).
2. `zapp.fbs` `RedfishReadingType` ends at `Boolean = 31`; `nst_api.h`
   `RedfishReadingType` ends at `ValvePercent = 30`. Recorded for the
   record only: the loader admits no Redfish unit at all (`SchemaDb::parse`
   refuses the Redfish member of the Unit union, catalog policy S30), so
   the mismatch cannot reach a producer.

## Wire-format change detection

What went wrong on 18 Nov 2026: dcgm/streaming-telemetry/zapp!365 ("Latest
OCP changes") changed
`zapp.fbs` incompatibly while the container version byte stayed 1: Int64 and
Uint64 members were inserted BEFORE Float32 in the `InstanceReadings`,
`WindowReadings` and `SnapshotValue` unions (float32 tag 5 -> 7, float64
6 -> 8), `interval_ms` went from uint64 to uint16, `sensor_label: [uint8]`
was inserted in table `Sensor` before `unit` (every later slot shifted),
`RedfishUnit` became `GPUMgmtUnit`, `sensor_id` got the default -1 and
`model_name` became optional. The collector-side decoder read every float
sample as a byte and decoded no manifest, and nobody noticed until the
integration suite ran.

The guard is `lib/nst/test/nst_wire_schema_test.cpp` (meson test
`nst_wire_schema_test`, run with the other module tests). It drives the real
library the way the module does (the manifest through
`Device::DispatchSensorManifest`, whose payload it also compares byte for
byte with the library's whole-manifest send), with a UDP socket on 127.0.0.1 as the
endpoint, receives the datagrams and walks them with its own FlatBuffers
reader (hand-written slot numbers, union tags and widths; it never includes
`zapp_generated.h`, which would move with the library). The constants it
compares with were recorded at zapp main `8118c782` and have not moved
since; the test carries the API fingerprint of those declarations, not a
library revision name: nvidia-tal takes libnst from the platform recipe, so
a recipe move needs no re-baseline unless the wire types changed, and on a
mismatch the test prints the installed library's own version string
(`::nst::Nst::Version()`). Every
assertion fails with one sentence:

> libnst wire schema changed (<what>): collectors on the previous generation
> will misread this producer; re-baseline this test only after the NST spec
> revision and the collector pin are confirmed (see lib/nst/WIRE_TYPES.md)

The file needs the libnst headers (`nst_api.h`); against a libnst whose wire
layout moved the failure is this sentence at run time, not a compile error. The
test fakes in `nst_module_test.cpp` and `nst_knobs_test.cpp` take the
`AcquireReading` interval type from the installed header for the same reason.

### How to re-baseline

Only after (1) the NST spec revision that carries the change is confirmed
and (2) the collector pin that decodes the new layout is confirmed. Then:

1. Point the local libnst at the new pin and run the test; each failure
   names the element that moved.
2. Update the `golden::` constants in the test for the elements that moved
   (slot numbers, union tags, widths, enumerator values) from the new
   `zapp.fbs`.
3. API fingerprint: the test always prints
   `nst api fingerprint <sha256>`; copy the printed value into
   `golden::kApiFingerprint`. To see what it hashes:
   `NST_WIRE_DUMP=/tmp/api.txt ./nst_wire_schema_test --gtest_filter=*Fingerprint*`
   (the wire-facing declarations of the installed `nst_api.h` and
   `nst_common.h`, comments and whitespace removed).
4. Vendored schema-DB files: copy `api/flatbuffer/schemadb/v1/schema_db.fbs`
   and `libnst/schema_db/nst-manifest.schema.json` (as `zapp-manifest.schema.json`)
   from the new pin into `catalogue/tools/libzapp/`, record the pin in
   `PROVENANCE.md` and `kVendoredPin`, and put
   `sha256sum catalogue/tools/libzapp/schema_db.fbs catalogue/tools/libzapp/zapp-manifest.schema.json`
   into `golden::kSchemaDbFbsSha` / `golden::kManifestJsonSchemaSha`.
5. Update the revision this file names as the layout's origin, the table
   below and README.md "Wire-schema guard".

### Inventory

Every element our producers and the gateway put on or take from the wire
through zapp main `8118c782`. Status: **implemented** = asserted by
`nst_wire_schema_test` (test name in the detection column), **planned** =
listed with the reason it is not in this file yet, **ask** = belongs to the
NST repository.

| element | where defined | what a change breaks | detection | status |
|---|---|---|---|---|
| Container magic `TEL` | `nst_defs.h` `NST_CONTAINER_ID`; spec 9 | every collector drops the datagram | bytes 0-2 == 'T','E','L' (`ContainerAndPayloadHeaders`) | implemented |
| Container version byte = 1 | `nst_defs.h` `CONTAINER_VERSION` | collectors refuse or misparse; a schema change without a bump is the 18 Nov case | byte 3 == 1 (`ContainerAndPayloadHeaders`) | implemented |
| Container header length 4 | `nst_defs.h` `ContainerHeader` | payload header read at the wrong offset | payload header fields read at byte 4 match (`ContainerAndPayloadHeaders`) | implemented |
| Payload header: iana u32, type u32, size u16 (10 bytes, LE) | `nst_defs.h` `PayloadHeader` | every payload misidentified or truncated | iana at +4, type at +8, size at +12 == remaining bytes; one payload per datagram (`ContainerAndPayloadHeaders`, `onePayload`) | implemented |
| Readings payload ids 42623/1 | `nst_defs.h` `IANA_OCP_ID`, `PAYLOAD_TYPE_TIMESERIES_V1` | collectors route readings to the wrong decoder | asserted on the readings datagram (`ContainerAndPayloadHeaders`) | implemented |
| Manifest payload ids 42623/2 | `PAYLOAD_TYPE_SENSOR_MANIFEST_V1` | manifest ignored, no identity for the readings | asserted on the manifest datagram (`ContainerAndPayloadHeaders`) | implemented |
| Aggregate payload ids 5703/3 with `SYSTEM_UUID` set | `IANA_NVIDIA_ID`, `PAYLOAD_TYPE_AGGREGATE_TIMESERIES_V1` | type-3 consumers lose the system id | asserted with a SYSTEM_UUID (`AggregateLayout`); the module does not set it today | implemented |
| No length or sequence field beyond `payload_size` | `nst_defs.h` | a new field would shift the FlatBuffer start | payload size covers exactly the rest of the datagram (`ContainerAndPayloadHeaders`) | implemented |
| `SensorManifest` root: slot 0 `sensors: [Sensor]`, no other field written | zapp.fbs `SensorManifest` | manifest vector not found | vtable has 1 slot, vector length == sensors added (`ManifestSensorLayout`) | implemented |
| `Sensor.sensor_id` slot 0 int32, default -1 | zapp.fbs `Sensor` | readings cannot be joined to the manifest | value read at slot 0; a sensor added with -1 has the slot absent (`ManifestSensorLayout`) | implemented |
| `Sensor.device_uuidv8` slot 1, inline 16-byte `DeviceURN` {iana u32, schema u32, device u64} | zapp.fbs `DeviceURN`, `Namespace` | device identity lost | struct bytes at +0/+4/+8 (`expectUrn`, every test that decodes a URN) | implemented |
| UUIDv8 bits in the URN (libnst `rel/0.4.x` e8479dd6): version 1000b in bits 23..20 of the schema field (wire byte 6), variant 10b in bits 7..6 of the device field (wire byte 8); the 28 schema bits and 62 device bits sit around them | `device_urn.cpp`; zapp.fbs comment on `DeviceURN` | collectors mask the wrong bits, identity mismatch with Redfish | masked values compared (`expectUrn`) | implemented |
| `Sensor.sensor_label` slot 2 `[uint8]`, not written by the library | zapp.fbs `Sensor` (added by dcgm/streaming-telemetry/zapp!365) | written label shifts nothing but its presence is a behavior change | slot 2 absent (`ManifestSensorLayout`) | implemented |
| `Sensor.unit` union: `unit_type` slot 3 u8, `unit` slot 4; members `PLDMUnit` = 1, `GPUMgmtUnit` = 2 | zapp.fbs `Unit` | unit decoded from the wrong member | tag == 1 and `PLDMUnit.unit` slot 0 u16 == DegreesC/Watts/Joules/OEMUnit (`ManifestSensorLayout`) | implemented (PLDM); GPUMgmt tag 2 via the API fingerprint only: the module never sends it and the previous API has no `GPUMgmtUnits` type to emit one | partially implemented |
| `Sensor.device_detail` slot 5 `DeviceDetail` {type 0, id 1, manufacturer 2, model_name 3, model_version 4, serial_number 5, hw_revision 6: string}; `model_name` required by the library when the table is present, empty strings omitted | zapp.fbs `DeviceDetail`; `sensor_manifest.cpp` | Redfish identity match reads the wrong string | strings at slots 0, 1, 3, 5 equal the values set; 2, 4, 6 absent; 7 slots written (`ManifestSensorLayout`) | implemented |
| `Sensor.redfish_metadata` slot 6, not sent by the module | zapp.fbs `RedfishSensorMetadata` | none for us (catalog policy: no Redfish coupling) | slot 6 absent (`ManifestSensorLayout`) | implemented |
| removed_sensors / SensorReference | not in `zapp.fbs` at the pin | n/a | n/a: would appear as an extra `SensorManifest` slot (`ManifestSensorLayout` slot count) | implemented (absence) |
| `Timeseries` {device_uuidv8 0, readings 1, snapshots 2}; empty `readings` written, empty `snapshots` omitted | zapp.fbs `Timeseries`; `nst.cpp` `BuildTimeseriesFB` | readings vector not found | slots and the empty-vector behavior asserted (`ReadingsInstanceLayout`, `SnapshotLayout`) | implemented |
| `Reading` {sensor_id 0 int32 default -1, window_type 1, window 2, instance_type 3, instance 4}; no measurement/unit field | zapp.fbs `Reading` | sample stream attached to the wrong sensor | slot 0 value, union slots 1-4 (`ReadingsInstanceLayout`) | implemented |
| `InstanceReadings` union tags: Int16 1, Uint16 2, Int32 3, Uint32 4, Int64 5, Uint64 6, Float32 7, Float64 8, Byte 9, Bool 10 | zapp.fbs `InstanceReadings` | the 18 Nov case: float32 decoded as a byte | one reading per precision, tag asserted and the value read back with the tag's width (`ReadingsInstanceLayout`); INT64/UINT64 emitted when the API has them, else the test fails "the library has no INT64 precision" | implemented |
| `InstanceReadingsArray<T>` slot 0 `items` | zapp.fbs | no samples found | asserted (`ReadingsInstanceLayout`) | implemented |
| `InstanceReadings<T>` {start_ms 0 u64 aligned to 65536 ms, interval_ms 1 u16, time_offsets 2 [u16], values 3 [T]} | zapp.fbs; `reading.h` `BuildFB` | timestamps or values misread | start alignment and range, offsets/values counts, value equality per type; interval absent when 0 (`ReadingsInstanceLayout`); interval == 100 at slot 1 and occupying <= 4 bytes when set (`IntervalAndWindowLayout`) | implemented |
| `WindowReadings` union tags (same order, no Bool): Float32 7, Float64 8 | zapp.fbs `WindowReadings` | windows decoded with the wrong extremum width | tag and `WindowReading<T>` {start 0 u64, end 1 u64, nsamples 2 u16, min 3 T, max 4 T, average 5 f64} for float32 and float64 (`IntervalAndWindowLayout`) | implemented (float32/float64); the other seven window members follow the same order and are covered by the instance tags and the API fingerprint | partially implemented |
| `Snapshot` {timestamp_ms 0 u64, readings 1}; `SnapshotReading` {sensor_id 0, value_type 1, value 2}; `SnapshotValue` tags as `InstanceReadings`; `SnapshotValue<T>` slot 0 | zapp.fbs | snapshot values misread | float32 (7) and int32 (3) snapshot values read back (`SnapshotLayout`) | implemented |
| `AggregateSystemReadings` {system_id 0 [u8], aggregate_readings 1}; `AggregateReading` {value_type 0, value 1}; `AggregateReadingValue` Timeseries = 2 | zapp.fbs | type-3 consumers lose the inner Timeseries | asserted with a 16-byte SYSTEM_UUID (`AggregateLayout`) | implemented |
| `PLDMSensorUnits` ordinals we send: DegreesC 2, Watts 7, Joules 8, OEMUnit 255, last DSP0248 value 86; width uint16 | zapp.fbs `PLDMSensorUnits`; `nst_api.h` | unit shown wrong on every collector | API values and the wire u16 (`PrecisionAndUnitEnums`, `ManifestSensorLayout`) | implemented |
| `Nst::Precision` order and count (10), INT64 = 8, UINT64 = 9 | `nst_api.h`; the library static_asserts it against the union | the module's `precisionFor` selects the wrong union member | ordinals and COUNT (`PrecisionAndUnitEnums`) | implemented |
| `AcquireReading` interval parameter width (uint16) | `nst_api.h` | intervals > 65535 ms silently truncated; fakes stop compiling | `sizeof(IntervalMs) == 2` (`PrecisionAndUnitEnums`) | implemented |
| `KnobType` CPU_POWER 1 / GPU_POWER 2; `ActuationStatus` OK 0, FAILED 1, INVALID_VALUE 2, UNSUPPORTED 6, INVALID_KNOB 7 | `nst_api.h`; actuation.fbs (spec 19) | knob announcements and responses misread by the controller | API values (`PrecisionAndUnitEnums`); the module pins them by static_assert too | implemented (API) |
| Wire-facing API declarations as a whole | installed `nst_api.h`, `nst_common.h` | any change to the structs and enums above, including ones the tests above cannot emit (GPUMgmtUnits, 64-bit variants) | SHA-256 of the normalized extract == `golden::kApiFingerprint` (`ApiHeaderFingerprint`) | implemented |
| Schema database format the module loads at start (`schema_db.fbs`: SensorSpecEntry Unit `pldm.*`/`gpumgmt.*`, Type names incl. int64/uint64; the `.bin` the catalog build emits) | `api/flatbuffer/schemadb/v1/schema_db.fbs`; `catalogue/tools/libzapp` | the module refuses to start (`Load` throws) or resolves wrong ids | `SchemaDatabase::Load` of this build's `.bin`, `FindSensor` of the gpu rows (id, precision, PLDM unit), `Device::FindSensor`, `GetSensorManifestJson` (`SchemaDatabaseAccepted`) | implemented |
| Vendored schema-DB files match the pin, PROVENANCE names the pin | `catalogue/tools/libzapp/*` | the catalog is compiled with a stale format description | SHA-256 of both files and the pin string in PROVENANCE.md (`VendoredSchemaDbFilesMatchPin`) | implemented |
| Actuation announcement / request / response frames (5703/2001-2003, actuation.fbs `KnobType`, `DeviceLocator` {uuid[16], index u32}, `ActuationStatusCode`) over the TCP control channel | `nst_defs.h`, `api/flatbuffer/actuation`, `actuation_protocol.cpp` | the MaxLPS controller cannot address our knobs or reads the wrong status | needs a TCP actuation-controller stub in the test (accept, read the announcement, send a request, read the response) and the actuation.fbs golden layout; the enum values are guarded above | planned: TCP stub and actuation golden not written yet |
| Gateway side: the extension forwards manifest bytes and the library's manifest cache decodes them | zapp.git `libnst/extensions/openbmc`, `libnst_gateway` | the gateway drops or misreads what our producers emit | a test that the gateway manifest cache accepts a producer manifest built by the same library revision | ask to the NST repository (docs/asks/libzapp_scenarios_for_zapp_team.md); not ours to implement |
| Spec revision vs library | `zapp-spec.rst` | a library ahead of the spec ships a layout no collector agreed to | no automated check: the re-baseline procedure requires the spec revision first | planned: process, not a test |
