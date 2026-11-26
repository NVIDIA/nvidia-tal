// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
#pragma once
/**
 * The NST-facing types of nvidia-tal (namespace tal::nst), the only
 * header a producer needs besides tal.hpp and the generated
 * nst/definitions.hpp (which includes this one):
 *
 *  - the types the generated header is written in: Definition, SchemaInfo,
 *    DefinitionRow, KnobType, KnobDefinition. A producer names the generated
 *    constants and never writes these;
 *  - the parameter types of the TelemetryAggregator calls a streaming
 *    producer makes: DeviceInfo (describeDevice), KnobMeta, KnobApply,
 *    KnobDone, KnobStatus, LoopPost (registerKnob).
 *
 * Nothing here depends on libnst: producers never include libnst, so the
 * values that must equal libnst's (KnobType, KnobStatus) are mirrored and
 * pinned by static_assert in the module (nst_module.cpp).
 */
#include <cstdint>
#include <functional>
#include <string_view>

namespace tal::nst
{

/** A catalog sensor, named by the generated constant of its row.
 *  Wire alignment of every field is tabulated in lib/nst/WIRE_TYPES.md. */
struct Definition
{
    /** device-type schema id; valid range 0..0x0FFFFFFF (28-bit compact
     *  value), checked by the catalog loader (SchemaDb::maxSchemaId).
     *  api: ::nst::Nst::AddDevice schema_id uint32_t;
     *  wire: zapp.fbs Namespace.schema_id uint32 (pin 5d3df0df) */
    uint32_t schemaId = 0;
    /** ledger offset inside that schema; becomes the low bits of the wire
     *  sensor id. Valid range 1..NstModule::kMaxSensorId (design cap L9,
     *  checked at registration).
     *  wire: zapp.fbs Reading.sensor_id int32 (pin 5d3df0df) */
    uint32_t idOffset = 0;
    /** catalog sensor name inside that schema (generated constant); the
     *  module resolves the wire sensor id through libnst's schema database
     *  (::nst::SchemaDatabase::FindSensor) by this name. Empty in a
     *  hand-written Definition: then the row is looked up by offset. */
    const char* name = "";
    /** the catalog revision the generated header this constant comes from
     *  was built from (tal::nst::catalogue_revision); the module compares
     *  it once with the installed schema database's revision at the first
     *  sight of a value (contract v3 C.6). Null in a hand-written
     *  Definition: not checked. */
    const char* revision = nullptr;
};

/** A catalog device schema as the generated constants header describes
 *  it (tal::nst::<schema>::info): what the module needs of it for the
 *  fallback device detail (type; name as the model fallback) and for
 *  logging. Strings are string literals in the generated header. The
 *  manufacturer and version live in the schema database only (catalog
 *  source revision.json); the module does not send them. */
struct SchemaInfo
{
    uint32_t schemaId = 0;
    const char* name = "";
    const char* type = "";
};

/** One catalog row as the generated header tabulates it (tal::nst::rows):
 *  for unit tests and tools, never for producers. */
struct DefinitionRow
{
    Definition definition;
    const char* valueType;
    uint16_t pldmUnit;
    bool active;
};

/**
 * The device detail a producer hands to the streaming module (binding
 * design section 3c, D4-14/D4-16/D4-17): what the NST wire manifest
 * carries as DeviceDetail.id, .model_name and .serial_number for the
 * device (section 10 per device type; lib/nst/README.md "Device detail").
 * An overlay: any field may be empty and keeps the module's current value,
 * so facts may be handed over one at a time. The module copies the views
 * under its lock; the caller's buffers need not outlive the call.
 */
struct DeviceInfo
{
    /** the value a NST listener uses to find this device's Redfish
     *  resource, matched against that resource's identifying property. On
     *  VR: GPU, the Chassis UUID the device reports; CPU, the Processor
     *  SerialNumber (no Redfish UUID). Until supplied, the module sends the
     *  device identity text, which matches no Redfish property. */
    std::string_view id;
    /** the device Model as the device reports it; the module falls back
     *  to the schema name while empty */
    std::string_view modelName;
    /** the serial as Redfish shows it; sent on the wire only for the
     *  schemas whose serial is per device (cpu, processor_module) */
    std::string_view serialNumber;
};

} // namespace tal::nst
