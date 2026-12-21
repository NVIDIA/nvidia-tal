# Limitations outside the catalog that affect it (27 Oct 2026) — tracked separately

Each item is a spec or library limitation, not a catalog decision. The catalog records the interim handling; the ask goes through the
NST / libnst channel on its own timeline (reviews/ASKS_2026-10-26.md, stakeholder ledger). Nothing here blocks the first release of the power-control use case
(power, energy, limits, temperatures are all numeric readings with spec units).

| id | limitation | effect on the listener | interim handling in the catalog | ask |
|---|---|---|---|---|
| L1 | Spec 1.4 has no state-sensor concept: a state is a uint16 with unit None; no field names the value vocabulary (PLDM state set or OEM set) | cannot decode health, link state, throttle reasons, ECC mode, drive status from the stream | types `state` and `flags` exist; all 21 such sensor definitions are **deferred** (offsets reserved, not streamed); `present`/`leak_detected` stay active as Bool readings | A7: add a state-set reference to the Sensor manifest entry (PLDM DSP0249 id or OEM set) |
| L2 | libnst 0.4.0 does not put `sensor_label` on the wire although spec 1.4 defines it | without a shared catalog the listener has unit only; instance (port 7, core 42) is unrecognizable | label composition rule fixed in the merge notes (`<part>_<index>/<sensor>`); id layout carries child id and index as NVIDIA convention | libnst: emit sensor_label (64 B) |
| L3 | No 64-bit integer in the value union (named in headings, absent in the union) | byte and energy counters as float64 lose exactness above 2^53 | counters typed float64, flagged "64-bit on the device" | A6 (filed): add Int64/Uint64 |
| L4 | No bits-per-second unit in the spec unit table | link speed / bandwidth cannot be expressed | all `rate_bps` definitions (link speed, port and aggregate bandwidths) are **deferred**: defined, offsets reserved, not streamed. No OEM unit is used: NVBMC has no requirement for an OEM unit mechanism, only for a bit-rate unit; bit rate is outside the the power-control use case scope | A6: add a bits-per-second unit (or a PLDM-style rate modifier) |
| L5 | No parent / containment in URN or manifest | — closed by design (27 Oct): NST streams values, Redfish owns topology. The manifest's device_detail carries the join keys: `id` = device UUID (tier 1, the same value Redfish exposes as the Chassis/Processor UUID), `serial_number` = FRU serial (tier 2), `type` = catalog device type; `redfish_metadata.path` stays empty. Client joins once per device (REDFISH_JOIN.md), then reads containment from Redfish. Tray identity from the TypeID 3 wrapper. | none (A8 withdrawn). To verify per device type that the Redfish UUID is the same source as the tier-1 value: GPU confirmed on the bench; SMA and CPU module to check |
| L6 | Partial manifests allowed, no completeness marker; no explicit removal | listener needs assembly and staleness rules | periodic complete manifest; staleness period to be stated in the design | B2 (filed) |
| L7 | Device detail repeated per sensor | hundreds of bytes per sensor per manifest | none in the catalog; layout ask filed | B3 (filed) |
| L8 | Spec 13.2.9 says the schema database "can be exposed via a configuration interface and/or an OEM payload" but defines no Redfish property, path or format for it | a listener cannot discover a producer's catalog in a vendor-neutral way; without it, catalog distribution is out of band and version skew is the listener's problem | NVBMC hosts the merged catalog as a read-only file under the manager's OEM NST configuration resource (next to the five sender properties), ETag = revision; listener GETs it per BMC/HMC before subscribing, so it always holds the version that producer streams from; "unknown id → use the manifest" stays as robustness | A11: standardize a SchemaDatabase property (URI + format) under the NST Redfish configuration |
| L9 | CORRECTED 2026-10-28: the libnst we ship (NST monorepo 0.4.0 release f17cc847 and pin 68f12e3b, also main) carries `sensor_id` as **int32**, matching the FlatBuffers schema. The uint16 type seen on 2026-10-27 was in the older standalone libnst repository (d343064), which our images do not build. The 256-id block per repeated part is kept by choice (compact, fits, stays below 65 536 for any 16-bit receiver), not by constraint | none from the wire (int32 carries any layout); the compact allocation caps a URN at 255 parts × 255 sensors | child bases are slot<<8 (VR-NVL Grace uses 160 parts, GPU 38); ledger offsets unaffected; merge fails if a device exceeds 255 parts | none for the wire type (closed: libnst and the schema agree on int32); the prose/schema disagreement is L10 |
| L10 | Spec prose (1.1 onwards, incl. 1.4) defines `sensor_id` as a byte array `[uint8]` of up to 64 bytes (and tells receivers to discard readings with longer ids), while `api/flatbuffer/telemetry/v1/zapp.fbs` and the libnst API use `int32` | the wire is int32 today; a receiver written from the prose would expect bytes; the document and the schema disagree | ask the NST team which is normative and align the other (B-list) |

## Values not cataloged because of the producer

A value is left out of the catalog while the producer does not publish what the value's name says. It is added once the producer is corrected.

| schema | value | reason |
|---|---|---|
| gpu | the four throttle durations (power limit, thermal limit, hardware violation, global software violation; no offset allocated) | the producer ignores the supported mask of the response: nsmd publishes all four counters of NSM Get Violation Duration whatever the mask says, so a counter the GPU does not support would be streamed as zero |
| cpu | the packet CRC error and replay counts of the 14 NVLinks and the CLink (no offset allocated) | the values pldmd reads for them are not plausible as counts: the same large number on every link, and not the number Redfish shows for two of them |
| nvlink_port | the bytes received and transmitted without protocol overhead (RXNoProtocolBytes, TXNoProtocolBytes; no offset allocated) | the producer publishes another value under both properties: nsmd writes the data rate of the port, in kilobits per second, to both, so they are not byte counts and are equal to each other |

A value that is in the catalog but that its producer does not hand over correctly yet:

| schema | value | reason |
|---|---|---|
| pcie_port | l0_to_recovery_count (offset 4) | nsmd hands the correctable error count over under the property L0ToRecoveryCount today; a producer binds this row once it hands over the L0 to recovery count |
