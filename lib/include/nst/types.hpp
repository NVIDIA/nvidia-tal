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
 *    KnobDone, KnobStatus, LoopPost (registerKnob);
 *  - the read-out types the module reports its devices with:
 *    DeviceReadout, KnobReadout, DeviceReadoutChanged (nstDevices,
 *    nstDevice, onNstDeviceChanged). The producer publishes them on its
 *    own D-Bus service as com.nvidia.Telemetry.Nst.Device.
 *
 * Nothing here depends on libnst: producers never include libnst, so the
 * values that must equal libnst's (KnobType, KnobStatus) are mirrored and
 * pinned by static_assert in the module (nst_module.cpp).
 */
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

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

/** The unit of a D-Bus property that is not a unit of the wire, as the
 *  generated header tabulates it (tal::nst::dbus_units, from
 *  common/dbus_units.json): megahertz, where the wire has hertz, and
 *  nanoseconds, where the wire has seconds. The module
 *  multiplies a value by `scale` when the record it rides on is this
 *  property and the catalog row of the value is in `pldmUnit`. Nothing of
 *  this is sent. */
struct DbusUnit
{
    const char* interface;
    const char* property;
    const char* unit;  /**< the unit of the property, as a word */
    uint16_t pldmUnit; /**< the wire unit it converts to (DSP0251 code) */
    double scale;      /**< factor from `unit` to `pldmUnit` */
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

// api: ::nst::KnobType : uint16_t {CPU_POWER = 1, GPU_POWER = 2}; values
// equal by static_assert in nst_module.cpp. Spelled as the spec and the
// schema sources spell them (CPUPower, GPUPower).
enum class KnobType : uint16_t
{
    CPUPower = 1,
    GPUPower = 2
};

/** A catalog knob row (tal::nst::<schema>::knobs::<name>): the mode
 *  (one-shot or persistent) is part of the name; only `type` reaches libnst
 *  (KnobDescriptor.type); `announce` is the module's policy whether the
 *  knob goes on the wire; `description` is for the D-Bus read-out and the
 *  documents. */
struct KnobDefinition
{
    uint32_t schemaId = 0;
    const char* name = "";
    KnobType type = KnobType::GPUPower;
    bool announce = false;
    const char* description = "";
};

/**
 * Actuation knobs. A producer registers a writable value
 * it already exposes (the same setter Redfish uses) as a knob of a device.
 * The NST module announces it to the controller through the relay and, on a
 * request, runs the producer's Apply on the producer's own event loop through
 * the LoopPost the producer supplied (tal_poster.hpp has a ready-made one).
 * Apply must call done() exactly once, synchronously or later.
 */
// Daemon-side outcome; mapped to the wire by nst_knobs::toActuationStatus
// (api: ::nst::ActuationStatus : uint8_t). Order equals nst_knobs::Status
// (static_assert in nst_module.cpp).
enum class KnobStatus
{
    Ok = 0,
    InvalidValue,
    Failed,
    Unsupported,
    InvalidKnob,
    Timeout
};
using KnobDone = std::function<void(KnobStatus)>;
/** value: requested power limit in watts; the library hands it over as
 *  float (api: ::nst::PowerKnobCallback watts float), widened to double. */
using KnobApply = std::function<void(double value, KnobDone done)>;
using LoopPost = std::function<void(std::function<void()>)>;

struct KnobMeta
{
    /** which catalog knob this is: a generated constant,
     *  tal::nst::<schema>::knobs::<name> (the mode, one-shot or persistent,
     *  is part of the name). The module announces it over NST only when
     *  the definition says `announce`; the locator index is omitted
     *  (spec 1.5 14.6.1: 0xFFFFFFFF) because every device has its own URN. */
    const KnobDefinition* definition = nullptr;
    /** the device the knob belongs to (same identity as its telemetry); may
     *  be empty at declaration (a producer may declare knobs from static
     *  configuration before the device is discovered): the knob is then HELD
     * until the first record of its anchor carries the identity. The module
     * copies the view under its lock. */
    std::string_view identity;
    /** the object path whose fed records carry this device's identity
     *  (contract v3); empty = the knob's own devicePath. A held knob
     *  binds when a record of that path arrives with an identity, and
     *  rebinds when that path's identity changes. Copied by the module. */
    std::string_view anchorPath;
};

/**
 * The device detail a producer hands to the streaming module (GPU and
 * switch from nsmd, CPU from pldmd): what the NST wire manifest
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

/**
 * The device read-out: what the module has registered for
 * one device, as the producer publishes it on its own D-Bus service and
 * tree (phosphor-dbus-interfaces com.nvidia.Telemetry.Nst.Device:
 * SchemaId, DeviceUUIDv8, DeviceId, SensorIds, Knobs; the comment on each
 * field names its property, or says that the field stays in the library).
 * The module serves no D-Bus object of its own: it reports, the host
 * publishes.
 * Snapshots come from TelemetryAggregator::nstDevices() and nstDevice();
 * changes arrive through onNstDeviceChanged().
 */
/** One announced knob of a device: Device.Knobs, a(su). The catalogue
 *  knob name is not part of the read-out: the catalogue installed with the
 *  image maps a knob type of a schema to its name, and the module keeps the
 *  name for its own journal lines. */
struct KnobReadout
{
    std::string type;      /**< the KnobType spelled as the spec spells
                            *   it: "CPUPower", "GPUPower" */
    uint32_t locatorIndex; /**< spec 1.5 14.6.1; 0xFFFFFFFF = omitted (every
                            *   device has its own URN) */
    bool operator==(const KnobReadout&) const = default;
};

struct DeviceReadout
{
    /** the identity text the producer put on its records (TelemetryData
     *  identity, KnobMeta identity): the producer's own key for the device,
     *  by which it finds the object to update or drop. Known to the module
     *  and the producer, not a D-Bus property. Never empty. */
    std::string identity;
    uint32_t schemaId;        /**< Device.SchemaId */
    std::string deviceUuidv8; /**< Device.DeviceUUIDv8: the URN text */
    /** Device.DeviceId: the join key to the device's Redfish resource (its
     *  Chassis UUID, or its SerialNumber where the resource has no UUID),
     *  sent on the wire as DeviceDetail.id; not the URN's device_id. The
     *  identity text until the producer describes the device. */
    std::string deviceId;
    /** DeviceDetail.serial_number as sent (empty for a schema that sends
     *  none). Known to the module, not a D-Bus property. */
    std::string serialNumber;
    /** the catalog revision the module was built from. Known to the
     *  module, not a D-Bus property. */
    std::string catalogueRevision;
    /** Device.SensorIds: every registered wire sensor id, sorted */
    std::vector<int32_t> sensorIds;
    /** the period the producer stated for each entry of sensorIds, in
     *  milliseconds, same order and length; 0 = not stated
     *  (TelemetryData::periodMs). Known to the module, not a D-Bus
     *  property. */
    std::vector<uint32_t> sensorPeriodsMs;
    /** Device.Knobs: every announced knob, sorted by type, index */
    std::vector<KnobReadout> knobs;
    bool operator==(const DeviceReadout&) const = default;
};

/**
 * The change callback of onNstDeviceChanged. `removed` false: the device
 * appeared or its registrations or detail changed; the readout carries the
 * complete current lists (one callback per device per change, never one per
 * sensor). `removed` true: the device's last registration was withdrawn;
 * the readout is the last one reported for it, so the producer can find the
 * object to drop by `identity`. Runs on the producer's loop through the
 * LoopPost given at subscription, never under a module lock, never on the
 * module's worker thread.
 */
using DeviceReadoutChanged =
    std::function<void(const DeviceReadout&, bool removed)>;

/**
 * The participant read-out: how far the module has got with the stored
 * settings, in the vocabulary of com.nvidia.Telemetry.Nst.Participant
 * (phosphor-dbus-interfaces). The producer publishes it as the one
 * Participant object of its service (Role Producer, Name the daemon's), so
 * every participant can be found by that interface name alone. The module
 * serves nothing on D-Bus itself (nstParticipant,
 * onNstParticipantChanged).
 */
enum class ParticipantState
{
    Stopped, /**< nothing is sent; reason says why */
    Running, /**< the stored configuration was accepted and sends to the
              *   gateway ingress are running; a link failure the module
              *   retries by itself (suspended with the recovery timer
              *   armed, sends failing since the last success) is still
              *   Running with connected false */
    Failed   /**< the stored settings cannot be applied as they are, or the
              *   library is gone; nothing changes until the settings change
              *   or the daemon restarts; reason says why */
};

/** Why the read-out is Stopped or Failed; None while Running. The members
 *  are the PDI's Reason enumeration one to one. */
enum class ParticipantReason
{
    None,                 /**< Running */
    Disabled,             /**< the settings object says Enabled false */
    SettingsNotRead,      /**< no settings reply applied yet (or the last
                           *   read failed; retried) */
    LibraryNotReady,      /**< the libnst instance is not created yet */
    InvalidConfiguration, /**< malformed for a producer: port 0, a
                           *   destination the library rejected, or no
                           *   destination while enabled */
    TransportNotAllowed,  /**< Transport is not UDP, the one transport a
                           *   producer sends on */
    IngressUnavailable,   /**< a gateway could not bind its ingress address
                           *   and port; cleared by itself once the bind
                           *   succeeds. A gateway-only reason: this module
                           *   is a producer and never produces it */
    LibraryLost           /**< the library instance could not be created or
                           *   the worker ended; a daemon restart is needed */
};

struct ParticipantReadout
{
    ParticipantState state = ParticipantState::Stopped;
    ParticipantReason reason = ParticipantReason::None;
    bool connected = false; /**< the link is up: sends reach the gateway
                             *   ingress with no failure since the last
                             *   success; false while Running means
                             *   retrying */
    bool operator==(const ParticipantReadout&) const = default;
};

/** The change callback of onNstParticipantChanged: the complete current
 *  read-out, once per change of state, reason or connected (coalesced),
 *  replayed once on subscription. Runs on the producer's loop through the
 *  LoopPost given at subscription, never under a module lock, never on
 *  the worker. */
using ParticipantChanged = std::function<void(const ParticipantReadout&)>;

} // namespace tal::nst
