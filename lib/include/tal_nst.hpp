// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.

#pragma once

#include "nst/nst_detail.hpp"
#include "nst/nst_identity.hpp"
#include "nst/nst_knobs.hpp"
#include "nst/nst_settings.hpp"
#include "tal_module.hpp"

#include <nst_api.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <vector>

namespace tal
{

/**
 * Module-internal registration types. A producer never builds these: the
 * module fills SensorMeta itself from a record's two facts at first sight
 * (registerRecordLocked); NstModule::registerTelemetry takes one for the
 * module tests and hand-registered values.
 */
struct Identity
{
    /** Which stable value the identity is derived from (producer contract).
     *  Selects the derivation rule only; the tier is neither sent nor
     *  digested, so the enum keeps the default underlying type. Values
     *  equal nst_identity::Tier (static_assert in nst_module.cpp). */
    enum class Tier
    {
        DeviceUuid = 1, /**< device-reported UUID text (GPU, NVSwitch) */
        FruSerial = 2,  /**< FRU / module serial text (CPU module) */
        Composed = 3,   /**< parent identity + instance */
        Synthetic = 4   /**< stable per-process value; last resort */
    };
    Tier tier = Tier::DeviceUuid;
    std::string value;
};

struct SensorMeta
{
    /** the device the value is a property of; from the record's identity
     *  view (contract v3): the module copies it at first sight */
    Identity identity;
    tal::nst::Definition definition; /**< which catalogue row this value is */
    /** index of a repeated child part (port, core), 0 = the device itself;
     *  valid range 0..NstModule::kMaxSlot (design cap L9, checked at
     *  registration); shifted into the wire sensor id (slot << 8). A record
     *  (contract v3) always registers slot 0.
     *  wire: zapp.fbs Reading.sensor_id int32 (pin 5d3df0df) */
    uint32_t slot = 0;
    /** how often the producer updates the value, in milliseconds; 0 = not
     *  stated (TelemetryData::periodMs). Reported in the device read-out
     *  (DeviceReadout::sensorPeriodsMs); never sent on the wire: libnst's
     *  SensorInfo has no period. A later record of the key that carries a
     *  definition and states another period replaces it; one that states
     *  none leaves it. */
    uint32_t periodMs = 0;
};

/** Locator index value meaning "omitted" (spec 1.5 14.6.1). */
inline constexpr uint32_t kLocatorIndexOmitted = 0xFFFFFFFFu;

/**
 * NST streaming module of nvidia-tal.
 *
 * Threads: producer threads may touch only the registry under mutex_, the
 * queue under queueMutex_, the atomic Registration::streamable flag and the
 * snapshots under mutex_ (counters_, state_, libStats_, the knob core
 * handle); everything else is the worker thread's. The library is called
 * from the worker only. statistics(), state(), streaming() and
 * knobCounters() are callable from any thread and return snapshots: the
 * worker publishes its flags as one State under mutex_ (publishState) each
 * time it changes them and after every loop iteration, so a reader sees a
 * consistent set, never a half-applied configuration.
 *
 * Division of labour:
 *  - caller threads (the daemon's loop): updateAggregateTelemetry runs
 *    updateRecord per record (contract v3): a record that carries a
 *    catalog definition and a device identity registers its key at first
 *    sight (catalog lookup, hash, map inserts under mutex_: the work
 *    registerTelemetry did), rebinds it when the identity differs from the
 *    bound one, and otherwise pushes {registration, value, timestamp} on a
 *    bounded drop-oldest queue; registerTelemetry/registerKnob remain for
 *    tests and hand-registered modules. None of it touches the library,
 *    D-Bus or a file.
 *  - the module's worker thread owns the libnst instance and every call on
 *    it (AddDevice, AddSensor, AcquireReading, AddValue, Dispatch,
 *    DispatchSensorManifest, SetConfig), the settings watch (the
 *    Telemetry.Nst
 *    telemetry and actuation objects, or the deprecated single object,
 *    through a nst_settings::Source, the module's own bus connection in
 *    production) and the timers. A blocking send therefore never stalls a
 *    producer (requirement LC-1 / isolation contract), and the library sees
 *    one thread.
 *
 * Failure contract (from the bench-proven prototype producer): every library
 * call is wrapped and counted; a failed Dispatch releases and re-acquires every
 * reading so the library never holds more than one batch (the "packet size
 * exceeds" wedge) and, until a Dispatch succeeds again, only one probe batch
 * at a time is added; a reading the library does not hand back at that
 * reset is retried on the recovery timer without waiting for a suspension;
 * ten consecutive add/dispatch failures suspend streaming and arm the
 * one-shot recovery timer (5 s, doubling to 5 min) that re-arms the module
 * and sends the manifest again; a manifest part the library refuses is
 * counted and skipped, the rest of the round still goes out; buffered values
 * are flushed before a disable or endpoint change, and a flush that fails
 * resets the readings, so nothing stale is sent later; a missing catalog or an
 * unreachable settings service leaves the module inert, never the daemon.
 */
class NstModule : public TelemetryHandler
{
  public:
    using Key = std::tuple<std::string, std::string, std::string>;
    /** The same triple as views into a record's strings: the per-record
     *  lookups probe the Key-keyed maps with one of these, so the hot path
     *  copies no string (heterogeneous lookup through KeyLess). */
    using KeyView =
        std::tuple<std::string_view, std::string_view, std::string_view>;
    /** Transparent comparator of the Key-keyed maps: a Key and a KeyView
     *  order the same way (lexicographic over the three strings). */
    struct KeyLess
    {
        using is_transparent = void;
        static KeyView view(const Key& k) noexcept
        {
            return KeyView{std::get<0>(k), std::get<1>(k), std::get<2>(k)};
        }
        bool operator()(const Key& a, const Key& b) const noexcept
        {
            return view(a) < view(b);
        }
        bool operator()(const Key& a, const KeyView& b) const noexcept
        {
            return view(a) < b;
        }
        bool operator()(const KeyView& a, const Key& b) const noexcept
        {
            return a < view(b);
        }
    };

    struct Registration
    {
        SensorMeta meta;
        // low 62 bits of SHA-256(identity); api: ::nst::Nst::AddDevice
        // device_id uint64_t; wire: zapp.fbs DeviceURN.device_id uint64
        // (pin 5d3df0df)
        uint64_t deviceId = 0;
        // slot << kSlotShift + ledger offset, <= kMaxSensorId (design cap
        // L9); converted once by wireSensorId(). wire: zapp.fbs
        // Reading.sensor_id int32 (pin 5d3df0df)
        uint32_t sensorId = 0;
        // the generated catalog schema (tal::nst::<schema>::info): device
        // detail for the wire manifest
        const tal::nst::SchemaInfo* schema = nullptr;
        // api: ::nst::SensorUnit from ::nst::SchemaDatabase::FindSensor
        ::nst::SensorUnit unit = ::nst::PLDMSensorUnits::None;
        // Worker-owned state (library handles); read by the worker only.
        ::nst::Device* device = nullptr;
        ::nst::Reading* reading = nullptr;
        // api: ::nst::Device::AcquireReading precision; selects the wire
        // InstanceReadings* value table (zapp.fbs, pin 5d3df0df)
        ::nst::Nst::Precision precision = ::nst::Nst::Precision::FLOAT32;
        // Factor from the unit of the record's D-Bus property to the unit
        // of the catalog row (tal::nst::DbusUnit::scale), set when the
        // property is in tal::nst::dbus_units and converts to the row's
        // unit; 1 otherwise. Applied where a value goes to the library.
        double scale = 1.0;
        std::atomic<bool> alive{true};
        // set by the worker when a library reading exists; read lock-free by
        // the producer path
        std::atomic<bool> streamable{false};
        // Set by the worker when the library refused the registration for a
        // PERMANENT reason (device already bound to another schema, AddDevice
        // refused or threw, AddSensor threw): registerLost() never retries
        // it. A reading the library did not hand back (AcquireReading null)
        // is transient and is retried on the recovery timer.
        std::atomic<bool> refused{false};
        // The latest value seen while !streamable (contract v3 C.5): written
        // on the producer path under mutex_, flushed once by the worker after
        // AcquireReading so the first poll of a sensor streams. Latest wins.
        std::optional<std::pair<double, uint64_t>> pending;
    };

    struct Counters
    {
        uint64_t registered = 0;
        uint64_t unmapped = 0;
        uint64_t deferred = 0;
        uint64_t identityRefused = 0;
        uint64_t revisionMismatch =
            0; // producer header revision != loaded catalog revision
        uint64_t updates = 0;         // values queued
        uint64_t updatesUnregistered = 0;
        uint64_t updatesNotReady = 0; // registration not yet in the library
        uint64_t updatesDropped = 0;  // queue full, oldest dropped
        uint64_t nanSkipped = 0;
        uint64_t valuesAdded = 0;     // AddValue succeeded
        uint64_t valuesSaturated = 0; // clamped to the sensor type's range
        uint64_t valuesDropped = 0;   // added, then discarded by a reset
        uint64_t dispatches = 0;
        uint64_t recoveries = 0;      // re-armed by the recovery timer
        // manifest rounds completed: every part of one round handed to the
        // library without an exception (a round stopped by a switch-off or
        // replaced by a fresh one is not counted)
        uint64_t manifests = 0;
        uint64_t unregistered = 0;
        uint64_t devices = 0;
        uint64_t libraryRegistered = 0; // sensors with a live reading
        uint64_t failures = 0;          // all kinds
        uint64_t configApplied = 0;
        // --- device read-out: the module reports, the host publishes
        uint64_t readoutUpdates = 0;    // read-out recomputed on the worker
        uint64_t readoutCallbacks = 0;  // change callbacks handed to `post`
        uint64_t readoutPostFailed = 0; // the subscriber's `post` threw
        uint64_t knobsRegistered = 0;   // accepted knob registrations
        uint64_t knobsRefused = 0;      // sum of the nine knobsRefused* below
        // --- knob registration refusals by reason (added 17 Nov 2026):
        // the module's own checks on the producer thread ...
        uint64_t knobsRefusedNoApply = 0;       // apply empty
        uint64_t knobsRefusedNoPost = 0;        // post empty
        uint64_t knobsRefusedNoDefinition = 0;  // definition nullptr
        uint64_t knobsRefusedNoCatalogue = 0;   // catalog Unloaded or Missing
        uint64_t knobsRefusedSchemaUnknown = 0; // definition names no schema
        uint64_t knobsRefusedIdentityCollision =
            0; // the identity's device id is held by another identity
        // ... and the knob core's answers on the worker (KnobRegistration)
        uint64_t knobsRefusedInvalidIdentity =
            0;                                 // no locator from the identity
        uint64_t knobsRefusedLocatorTaken = 0; // locator behind another key
        uint64_t knobsRefusedBusy = 0;  // request in flight on the old knob
        uint64_t duplicateIdentity = 0; // wire id already held by another key
        uint64_t acceptedBeforeCatalogue =
            0; // held until the worker had read the catalog
        // --- contract v3 ---
        uint64_t updatesNoIdentity =
            0;                  // definition set, identity empty: dropped
        uint64_t firstSightRegistered =
            0;                  // keys registered by their first record
        uint64_t rebinds = 0;   // keys re-registered under a new identity
        uint64_t knobsHeld = 0; // knobs declared without an identity
        uint64_t pendingFlushed =
            0;                  // pending values added after AcquireReading
        uint64_t devicesRemoved = 0; // RemoveDevice: last registration gone
        // --- device detail: describeDevice only ---
        uint64_t detailUpdates = 0;    // detail changed: sensors re-added
        uint64_t devicesDescribed = 0; // describeDevice calls taken
        // --- containment and retry policy (review of 9591a56) ---
        uint64_t callerExceptions = 0; // exceptions caught on a producer call
        uint64_t registrationsRefusedPermanent =
            0; // worker: library refused the registration for good
        // Producer-path cost (owner ask, 15 Nov 2026): wall time of one
        // updateAggregateTelemetry call, batch of records, measured with one
        // steady_clock pair per batch on the producer thread; buckets
        // <=100us, <=1ms, <=10ms, <=100ms, >100ms, and the maximum. Read
        // through statistics() and logged once a minute by the worker.
        uint64_t batches = 0;
        std::array<uint64_t, 5> batchTimeBuckets{};
        uint64_t batchTimeMaxUs = 0;
        // The same batch measured in the producer thread's own CPU time
        // (CLOCK_THREAD_CPUTIME_ID): what the module itself costs the loop.
        // Wall minus CPU is time the thread spent off the CPU inside the
        // call (preempted on a loaded BMC), which the module cannot avoid.
        std::array<uint64_t, 5> batchCpuBuckets{};
        uint64_t batchCpuMaxUs = 0;
        uint64_t pendingDropped =
            0; // pending value discarded: not streaming when the reading came
    };

    /** The worker's streaming flags as last published (state()). */
    struct State
    {
        bool libraryReady = false; // libnst instance created
        bool enabled = false;      // settings Enabled
        bool active = false;       // library ACTIVE (enabled and endpoint)
        bool suspended = false;    // consecutive failures, recovery armed
        bool sendFailing = false;  // a Dispatch failed since the last success
        std::chrono::milliseconds recoveryBackoff{0};
        bool operator==(const State&) const = default;
    };

    /** Transport and manifest constants (prototype measurements).
     *
     *  kPacketSize bounds every container the library builds, including the
     *  sensor manifest, which is the only payload that packs up to the limit.
     *  The BMC relay forwards one UDP datagram as one QUIC DATAGRAM and drops
     *  anything above the connection's MaxSendLength: measured 1187 bytes at
     *  the QUIC minimum path MTU (1200) and 1439 at a 1500-byte MTU (bench,
     *  2026-10-29). A 1472-byte manifest datagram was dropped silently, so the
     *  producer stays below the minimum the relay can carry at connect time.
     *  This limit belongs in configuration, not code.
     *  api: ::nst::ConfigKey::TRANSPORT_PACKET_SIZE takes ConfigValue
     *  uint64_t; wire: PayloadSize uint16 (spec 9.1, hard limit 65507).
     */
    static constexpr uint64_t kPacketSize = 1180;
    static constexpr uint64_t kWireMaxPacketSize = 65507; // spec 9.1
    static_assert(kPacketSize <= kWireMaxPacketSize);
    /** Manifest timing. The module sends the sensor manifest itself, in
     *  rounds; the library's own whole-manifest timer stays off (api:
     *  ::nst::ConfigKey::MANIFEST_AUTO_SEND false), because one send of the
     *  whole manifest holds the library's state lock for its full length
     *  (seconds at a few thousand sensors) and values stop for that long.
     *
     *  A round announces every sensor of every device once, in parts: one
     *  part is at most kManifestChunkSensors entries of one device (api:
     *  ::nst::Device::DispatchSensorManifest), one timer tick sends at most
     *  kManifestChunkSensors entries in all, and ticks are kManifestGap
     *  apart, so values go out between the parts. 128 entries are about a
     *  dozen packets of kPacketSize; at 20 ms a round of 3000 sensors takes
     *  about half a second.
     *
     *  Rounds: at once when streaming starts or the endpoint changes and
     *  after a recovery; kManifestDebounce after a change (sensor or device
     *  added or removed, detail changed; a burst of changes gives one
     *  round); and kManifestInterval after the last round ended (5 min:
     *  spec 18.7.1 recommends 5 to 60 min; proven at 30 s on 2 Nov).
     *
     *  After an activation (every "at once" case above) the round is
     *  repeated kManifestActivationRepeats after the activation, then the
     *  kManifestInterval repeat takes over. The manifest travels over UDP
     *  and a listener that is not up yet refuses it without the sender
     *  noticing: the listener on the same controller opens its port a few
     *  hundred milliseconds after the producers are switched on, one on
     *  another controller within about a second. The times are counted
     *  from the activation, not from the end of the previous round, and a
     *  repeat never overlaps a round: one that falls due while a round is
     *  running starts after it, and a round that started at or after a
     *  repeat's time stands in for that repeat. An activation therefore
     *  gives at most 1 + kManifestActivationRepeats.size() rounds of its
     *  own. A repeat with no sensor to announce is skipped. */
    static constexpr std::chrono::milliseconds kManifestInterval{300000};
    static constexpr std::array<std::chrono::milliseconds, 3>
        kManifestActivationRepeats{std::chrono::milliseconds{1000},
                                   std::chrono::milliseconds{3000},
                                   std::chrono::milliseconds{10000}};
    static constexpr std::chrono::milliseconds kManifestDebounce{1000};
    static constexpr size_t kManifestChunkSensors = 128;
    static constexpr std::chrono::milliseconds kManifestGap{20};
    static constexpr std::chrono::milliseconds kDispatchFallback{200};
    static constexpr size_t kMaxConsecutiveFailures = 10;
    static constexpr std::chrono::milliseconds kRecoveryInitial{5000};
    static constexpr std::chrono::milliseconds kRecoveryMax{300000};
    static constexpr size_t kQueueCapacity = 8192;
    static constexpr std::chrono::milliseconds kLogRateLimit{60000};
    static constexpr std::chrono::milliseconds kSettingsRetry{5000};

    /** Sensor id layout: slot << kSlotShift plus the
     *  catalog id offset. On the wire the sensor id is a signed 32-bit
     *  integer (wire: zapp.fbs Reading.sensor_id int32, Sensor.sensor_id
     *  int32; api: ::nst::SensorInfo::sensor_id int32_t,
     *  Device::AcquireReading/RemoveSensor int32_t, pin 5d3df0df).
     *  kMaxSensorId is the catalog DESIGN CAP, not a wire width
     *  (LIMITATIONS L9: 255 child parts, bases below 0x10000), well inside
     *  the wire range; kMaxSlot follows from it. Both slot and id offset are
     *  refused against these caps before the shift, so the sum cannot wrap.
     *  The one uint32 -> int32 conversion is wireSensorId(). */
    static constexpr unsigned kSlotShift = 8;
    static constexpr uint32_t kWireMaxSensorId = 0x7FFFFFFFu; // int32 wire
    static constexpr uint32_t kMaxSensorId = 0xFFFFu;         // design cap L9
    static constexpr uint32_t kMaxSlot = kMaxSensorId >> kSlotShift;
    static_assert(kMaxSensorId <= kWireMaxSensorId);

    /** Production: the installed catalog, settings over the system bus. */
    NstModule();
    /** `settings` null: no settings watch; applyConfig() is the only
     *  configuration path (tests, or a daemon that owns the watch). The
     *  manifest carries the initial detail (schema type and name, identity
     *  as id) until describeDevice supplies the device's own. */
    explicit NstModule(std::filesystem::path cataloguePath,
                       std::unique_ptr<nst_settings::Source> settings = {});
    ~NstModule() override;

    /** Start the module's worker thread and return at once. The catalog
     *  is read on the worker (no file I/O on the caller); registrations
     *  made before it is in are kept and mapped on the worker once it is
     *  (Counters::acceptedBeforeCatalogue). False only when the worker
     *  cannot be created. */
    bool namespaceInit(const std::string& processName) override;

    /** Where the catalog read stands: Unloaded before namespaceInit,
     *  Loading until the worker has tried, then Loaded or Missing. The
     *  module refuses registrations when Unloaded or Missing. */
    enum class CatalogueState
    {
        Unloaded,
        Loading,
        Loaded,
        Missing
    };
    CatalogueState catalogueState() const;

    /** Producer thread. Both update entrances are noexcept: anything thrown
     *  under the lock is caught, counted (Counters::callerExceptions) and
     *  never reaches the producer's loop. */
    int updateTelemetry(
        const std::string& devicePath, const std::string& interface,
        const std::string& propName, std::vector<uint8_t>& rawData,
        const uint64_t timestamp, int rc,
        nv::sensor_aggregation::DbusVariantType& value,
        const std::string associatedEntityPath = {}) noexcept override;
    void updateAggregateTelemetry(
        std::vector<tal::TelemetryData>& telemetryData) noexcept override;

    std::vector<nv::shmem::SensorValue>
        getAllMrds(const std::string& /*mrdNamespace*/) override
    {
        return {};
    }

    /** Module-level registration with an explicit SensorMeta (slot chosen by
     *  the caller). Not on the TelemetryAggregator API: a producer's value
     *  registers itself at its first sight (registerRecordLocked); this
     *  entrance remains for the module tests and a module registered by
     *  hand. */
    bool registerTelemetry(const std::string& devicePath,
                           const std::string& interface,
                           const std::string& propName, const SensorMeta& meta);
    void unregisterTelemetry(const std::string& devicePath,
                             const std::string& interface,
                             const std::string& propName) noexcept override;
    /** Producer thread: copies the strings under mutex_ and posts
     *  one worker job; no D-Bus, no libnst. An empty identity is ignored
     *  (Counters::identityRefused). */
    void describeDevice(std::string_view identity,
                        const tal::nst::DeviceInfo& info) noexcept override;
    bool registerKnob(const std::string& devicePath,
                      const std::string& interface, const std::string& propName,
                      const tal::nst::KnobMeta& meta, tal::nst::KnobApply apply,
                      tal::nst::LoopPost post) noexcept override;
    void unregisterKnob(const std::string& devicePath,
                        const std::string& interface,
                        const std::string& propName) noexcept override;
    /** Knob core counters (nullopt before the library is up). Any thread:
     *  the registry handle is taken under mutex_, the registry itself is
     *  thread-safe. */
    std::optional<nst_knobs::Counters> knobCounters() const;

    // --- device read-out: the module reports, the producer
    // publishes Telemetry.Nst.Device on its own tree ---
    /** Any thread: one readout per device with a registration (sensor in
     *  registry_ or announced knob in knobRegs_), from the same state under
     *  mutex_; sensor ids and knobs sorted. */
    std::vector<tal::nst::DeviceReadout> nstDevices() const noexcept override;
    std::optional<tal::nst::DeviceReadout>
        nstDevice(std::string_view identity) const noexcept override;
    /** Producer thread. Stores the one subscriber under mutex_ (a second
     *  call replaces the first, logged) and posts one worker job that
     *  replays every current device through `post`. An empty `cb` or
     *  `post` clears the subscription. Never blocks, never throws. */
    void onNstDeviceChanged(tal::nst::DeviceReadoutChanged cb,
                            tal::nst::LoopPost post) noexcept override;

    // --- participant read-out (Participant interface): the module reports
    // its lifecycle, the producer publishes
    // com.nvidia.Telemetry.Nst.Participant on its own tree ---
    /** Any thread: the read-out the worker last published (mutex_). */
    std::optional<tal::nst::ParticipantReadout>
        nstParticipant() const noexcept override;
    /** Producer thread. Stores the one subscriber under mutex_ and posts
     *  one worker job that replays the current read-out through `post`.
     *  Never blocks, never throws. */
    void onNstParticipantChanged(tal::nst::ParticipantChanged cb,
                                 tal::nst::LoopPost post) noexcept override;

    /** Settings seam, also callable directly (tests, or a daemon that owns
     *  the settings watch itself): enabled + numeric udp://host:port endpoint
     *  + tcp:// actuation ingress (empty = off). Applied on the worker. */
    void applyConfig(bool enabled, const std::string& endpoint,
                     const std::string& actuationEndpoint = {});

    /** The loaded libnst schema database, or null before the read / when
     *  the file is missing. */
    std::shared_ptr<const ::nst::SchemaDatabase> catalogue() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return catalogue_;
    }
    std::optional<SensorMeta> registration(const Key& key) const;
    Counters counters() const;
    /** Knobs held for an identity (contract v3 C.8), keyed by anchor path
     *  (tests). */
    size_t heldKnobs() const;
    /** Snapshot of every counter as flat `nst.*` entries (names in
     *  lib/nst/STATISTICS.md): Counters as `nst.<snake_case>`, the knob
     *  core as `nst.knobs.*` once the library is up, and, when libnst was
     *  built with NST_ENABLE_STATISTICS, its own totals as `nst.lib.*` as
     *  last sampled by the worker at a Dispatch. Any thread. */
    std::map<std::string, uint64_t> statistics() const override;

    /** The URN text of a device (Device.DeviceUUIDv8). */
    static std::string urnUuidString(uint32_t schemaId, uint64_t deviceId);
    size_t size() const;
    /** Snapshot of the worker's flags (any thread). */
    State state() const;
    /** libraryReady && enabled && active && !suspended, from one snapshot. */
    bool streaming() const;
    /** (slot << kSlotShift) + idOffset in 64-bit arithmetic; a result above
     *  kWireMaxSensorId returns UINT32_MAX (never a wrapped value) so the
     *  caller's cap check refuses it. */
    static uint32_t sensorIdFor(uint32_t slot, uint32_t idOffset);
    /** The one place a sensor id becomes the library's int32_t
     *  (api: ::nst::SensorInfo::sensor_id); throws std::out_of_range above
     *  kWireMaxSensorId, which the registration caps rule out. */
    static int32_t wireSensorId(uint32_t sensorId);
    static bool isNumericUdpEndpoint(const std::string& endpoint);
    /** Catalog value type name -> library precision (float32 for any
     *  other name). */
    static ::nst::Nst::Precision precisionFor(const std::string& type);
    /** Converts v to the variant member the precision selects (api:
     *  ::nst::Reading::Precision); integer targets saturate at the type's
     *  limits and set `saturated` instead of narrowing silently. */
    static ::nst::Reading::Precision valueFor(::nst::Nst::Precision p, double v,
                                              bool& saturated);

    // --- test hooks (unit tests only; no production caller) ---
    /** Library factory used by namespaceInit instead of ::nst::Nst::Create;
     *  set before namespaceInit. */
    using LibraryFactory = std::function<::nst::NstPtr()>;
    void setLibraryFactoryForTest(LibraryFactory factory);
    /** Catalog reader used by the worker instead of
     *  ::nst::SchemaDatabase::Load; set before namespaceInit. */
    using CatalogueLoader =
        std::function<std::shared_ptr<const ::nst::SchemaDatabase>(
            const std::filesystem::path&)>;
    void setCatalogueLoaderForTest(CatalogueLoader loader);
    bool suspendedForTest() const
    {
        return state().suspended;
    }
    bool sendFailingForTest() const
    {
        return state().sendFailing;
    }
    std::chrono::milliseconds recoveryBackoffForTest() const
    {
        return state().recoveryBackoff;
    }
    /** Run the recovery timer handler now (on the worker) instead of waiting
     *  for its delay. */
    void runRecoveryNowForTest();
    /** Run the manifest round timer handler now (on the worker) if that
     *  timer is armed, instead of waiting for its delay: the next part of
     *  a round in progress, or the next round (the periodic repeat).
     *  Nothing when the timer is not armed. */
    void runManifestRoundTimerNowForTest();
    /** The same for the manifest change debounce: handle a pending change
     *  now. Nothing when no change is pending. */
    void runManifestDebounceNowForTest();
    /** The clock the manifest repeats are measured with, instead of
     *  std::chrono::steady_clock; set before namespaceInit. With a test
     *  clock the waits for a repeat and for the periodic round are not
     *  armed on the worker's loop (they would run in real time): they are
     *  recorded (manifestWaitForTest) and end only through
     *  runManifestRoundTimerNowForTest. The 20 ms ticks inside a round
     *  stay real. */
    using ManifestClock =
        std::function<std::chrono::steady_clock::time_point()>;
    void setManifestClockForTest(ManifestClock clock);
    /** The wait the round timer was last armed with for the next round (a
     *  repeat after an activation, or the periodic round); empty while
     *  none is pending (inactive, or a round is running). */
    std::optional<std::chrono::milliseconds> manifestWaitForTest() const;
    /** Run `job` on the worker thread (after the jobs already queued). */
    void postForTest(std::function<void()> job);
    /** Log sink the module's log helper (logLine) calls instead of lg2
     *  while one is set: `error` is true for an error line, false for
     *  debug/info/warning; `text` is the line without the "NST: " prefix.
     *  Process-wide (a static); an empty sink restores lg2. A sink that
     *  blocks proves which thread waits on a log: the producer path must
     *  never (its lines are deferred past the lock and written by the
     *  caller after it, the worker writes its own). */
    using LogSink = std::function<void(bool error, std::string_view text)>;
    static void setLogSinkForTest(LogSink sink);

  private:
    enum class LogLevel
    {
        Debug,
        Info,
        Warning,
        Error
    };
    /** The module's log line: the test sink when one is set, else lg2 at
     *  `level` with the "NST: " prefix. Every line the worker writes about
     *  the catalog, devices, sensors, detail, knobs, configuration and
     *  failures, and every deferred caller-side line (emitLogs), goes
     *  through here. Direct lg2 remain: the Worker class's own three lines
     *  (settings bus unavailable, worker loop ended, worker job threw),
     *  "worker not started" in namespaceInit; none of them runs under
     *  mutex_ or on the producer path. */
    static void logLine(LogLevel level, std::string text) noexcept;
    struct DeviceEntry
    {
        ::nst::Device* device = nullptr;
        // sensors in the library's manifest and knobs announced on this
        // device (worker-owned); the device is removed when both are empty
        size_t boundSensors = 0;
        std::set<Key> knobKeys;
        // The sensor ids in the library's manifest of this device, sorted:
        // what a manifest round announces (worker-owned). api:
        // ::nst::Device::DispatchSensorManifest(const int32_t*, size_t)
        // takes a contiguous run of them; wire: zapp.fbs Sensor.sensor_id
        // int32
        std::vector<int32_t> manifestSensors;
        // api: ::nst::Nst::AddDevice device_id uint64_t (62-bit compact);
        // wire: zapp.fbs DeviceURN.device_id uint64 (pin 5d3df0df)
        uint64_t deviceId = 0;
        // api: ::nst::Nst::AddDevice schema_id uint32_t (28-bit compact,
        // checked by the catalog build); wire: zapp.fbs Namespace.schema_id
        // uint32
        uint32_t schemaId = 0;
        // api: ::nst::DeviceDetail strings; wire: zapp.fbs DeviceDetail
        // string fields, model_name required; no length limit in zapp.fbs
        // or spec 13.2.4, bounded only by kPacketSize (manifest must fit)
        ::nst::DeviceDetail detail;
    };
    /** Detail kept per identity across RemoveDevice/AddDevice (pldmd
     *  rebuild, D.3) so the second manifest is full, and the detail a
     *  describeDevice supplied before the device's first bind (only the
     *  described fields set; deviceFor lays it over the initial detail).
     *  Worker-owned. */
    struct CachedDetail
    {
        ::nst::DeviceDetail detail;
    };
    /** The strings of one describeDevice call, copied on the producer
     *  thread; empty = keep the current value. */
    struct DescribedDetail
    {
        std::string id;
        std::string modelName;
        std::string serialNumber;
    };
    /** What the read-out shows of the detail (DeviceReadout deviceId and
     *  serialNumber); published by the worker under mutex_. */
    struct DetailView
    {
        std::string id;
        std::string serialNumber;
    };
    struct Item
    {
        std::shared_ptr<Registration> reg;
        double value = 0.0;
        uint64_t timestamp = 0;
    };
    enum class Fail : size_t
    {
        AddValue = 0,
        DispatchRejected,
        DispatchThrew,
        Manifest,
        Config,
        Registration,
        Settings,
        Count
    };

    class Worker;  // the event loop thread (defined in nst_module.cpp)
    class Channel; // nst_knobs::Channel over nst_ (worker thread)
    /** A knob as the module keeps it: the tal::nst::KnobMeta views copied. */
    struct KnobReg
    {
        const tal::nst::KnobDefinition* definition = nullptr;
        std::string identity;
        std::string anchorPath; // the key's devicePath when none was given
        tal::nst::KnobApply apply;
        tal::nst::LoopPost post;
        uint64_t deviceId = 0;
        const tal::nst::SchemaInfo* schema = nullptr;
    };
    /** A knob declared without an identity (contract v3 C.8): bound when a
     *  record of its anchor path arrives with one. heldKnobs_, by anchor. */
    struct HeldKnob
    {
        Key key;
        const tal::nst::KnobDefinition* definition = nullptr;
        tal::nst::KnobApply apply;
        tal::nst::LoopPost post;
    };
    /** A log line composed under mutex_ and written after the lock is
     *  released (never a journal write under the registry lock on the
     *  producer thread). */
    struct DeferredLog
    {
        bool error = false; // else warning
        std::string text;
    };
    using DeferredLogs = std::vector<DeferredLog>;
    static void emitLogs(const DeferredLogs& logs) noexcept;
    /** Why a knob registration was refused: one counter and one log line
     *  per reason. The first six are the module's own checks
     *  (producer thread, mutex_ held); the last three are the knob core's
     *  answers on the worker (nst_knobs::KnobRegistration). */
    enum class KnobRefusal : size_t
    {
        NoApply = 0,
        NoPost,
        NoDefinition,
        NoCatalogue,
        SchemaUnknown,
        IdentityCollision,
        InvalidIdentity,
        LocatorTaken,
        Busy,
        Count
    };
    /** The statistics suffix of `nst.knobs_refused.<name>` and the word in
     *  the refusal log line. */
    static const char* knobRefusalName(KnobRefusal why) noexcept;
    /** mutex_ held: knobsRefused and the counter of `why`. */
    void countKnobRefusalLocked(KnobRefusal why) noexcept;
    /** mutex_ held, producer thread: compose the refusal line for `key`
     *  ("knob <path> <interface> <property> refused: <reason>") and hand it
     *  to the worker (a queue push, written there); without a worker
     *  (Unloaded) it goes to `logs`, which the caller writes after the lock.
     *  Never a journal write under mutex_. */
    void logKnobRefusalLocked(const Key& key, KnobRefusal why,
                              DeferredLogs& logs);
    /** Both of the above. */
    void refuseKnobLocked(const Key& key, KnobRefusal why, DeferredLogs& logs)
    {
        countKnobRefusalLocked(why);
        logKnobRefusalLocked(key, why, logs);
    }
    using Registry = std::map<Key, std::shared_ptr<Registration>, KeyLess>;
    /** Caller side, mutex_ held, catalog loaded: resolve a registration
     *  against the catalog and queue it for the worker. A key already
     *  registered is replaced only after every check passed (the old
     *  registration is withdrawn in the same critical section). Refusals
     *  are counted here and their log line goes to `logs`. */
    bool mapTelemetryLocked(const Key& key, const SensorMeta& meta,
                            DeferredLogs& logs);
    /** mutex_ held. A key already registered under another identity is
     *  un-announced on the worker first (the post precedes the new one);
     *  when the new registration is refused the key is left unregistered,
     *  so the module's tables and the wire agree. */
    bool mapKnobLocked(const Key& key, const tal::nst::KnobMeta& meta,
                       tal::nst::KnobApply apply, tal::nst::LoopPost post,
                       DeferredLogs& logs);
    /** Producer thread (contract v3 C.1): the per-record state machine.
     *  mutex_ held throughout; no D-Bus, libnst or file I/O. Exceptions
     *  are contained (Counters::callerExceptions). */
    void updateRecord(const TelemetryData& d) noexcept;
    /** The SensorMeta a first-sight record implies (slot 0). */
    static SensorMeta metaFrom(const TelemetryData& d);
    /** The record's value when rc == 0 and it is a finite number. */
    static std::optional<double> valueOf(const TelemetryData& d);
    /** C.2: Registration identity equals the view's content (size and bytes).
     */
    static bool sameIdentity(const Registration& reg,
                             std::string_view identity);
    /** mutex_ held, catalog loaded: register `key` from its record (first
     *  sight or rebind); on success binds held knobs anchored at the key's
     *  path and rebinds bound knobs whose anchor it is (C.8). */
    bool registerRecordLocked(const Key& key, const TelemetryData& d,
                              DeferredLogs& logs);
    /** mutex_ held (C.3): register the key again from the record (the
     *  identity changed). The old registration is replaced inside
     *  mapTelemetryLocked only once the new one passed every check; a
     *  refused rebind leaves the old registration intact and the (key,
     *  identity) in refusedKeys_, so the registry is never half-updated. */
    void rebindLocked(Registry::iterator it, const TelemetryData& d,
                      DeferredLogs& logs);
    /** mutex_ held (C.8): bind every knob held on `anchorPath` and rebind
     *  every bound knob anchored there whose identity differs. */
    void bindKnobsOnAnchorLocked(const std::string& anchorPath,
                                 const std::string& identity,
                                 DeferredLogs& logs);
    /** mutex_ held (C.6): the once-per-process check of a producer's
     *  compiled-in catalog revision against the installed database. */
    void checkRevisionLocked(const tal::nst::Definition& def,
                             DeferredLogs& logs);
    /** Worker thread, first job: read the catalog, then map what was
     *  registered while it was being read. */
    void workerLoadCatalogue() noexcept;
    struct PendingTelemetry
    {
        Key key;
        SensorMeta meta;
        // a first-sight record held while the catalog loads (C.7) carries
        // its value too
        std::optional<std::pair<double, uint64_t>> value = std::nullopt;
        bool firstSight = false; // from a record, not registerTelemetry
    };
    /** A knob with an identity declared while the catalog loads; the
     *  tal::nst::KnobMeta views are copied here (they are the producer's). */
    struct PendingKnob
    {
        Key key;
        const tal::nst::KnobDefinition* definition = nullptr;
        std::string identity;
        std::string anchorPath;
        tal::nst::KnobApply apply;
        tal::nst::LoopPost post;
    };
    void workerRegisterKnob(const Key& key, const KnobReg& reg) noexcept;
    /** mutex_ held: the readout of every device, keyed by identity (the
     *  body of nstDevices / nstDevice / publishReadouts). */
    std::map<std::string, tal::nst::DeviceReadout> readoutsLocked() const;
    /** Worker thread, after every manifest-changing event (device or sensor
     *  registered or removed, detail changed, knob announced or withdrawn,
     *  catalog loaded): recompute the readouts, diff them against what
     *  the subscriber was last told (publishedReadouts_) and hand one
     *  callback per changed device to the subscriber's `post`, removals
     *  first, outside mutex_. Without a subscriber nothing is remembered as
     *  told, so the next subscriber's replay is complete. */
    void publishReadouts() noexcept;
    void workerUnregisterKnob(const Key& key,
                              const std::string& identity) noexcept;
    DeviceEntry* deviceFor(const std::string& identity, uint64_t deviceId,
                           const tal::nst::SchemaInfo& schema) noexcept;
    /** Worker thread (C.3): RemoveDevice when the device has no sensor in
     *  the library and no announced knob; no-op otherwise. */
    void workerRemoveDevice(const std::string& identity) noexcept;
    // --- device detail; worker thread ---
    /** One describeDevice call: lay the described fields over the cached
     *  detail and, when the device is bound, over its live detail; a change
     *  re-announces the device (workerApplyDetail). */
    void workerDescribeDevice(const std::string& identity,
                              const DescribedDetail& described) noexcept;
    /** The detail changed: re-AddSensor every bound registration of the
     *  device (the manifest entry is replaced), debounced manifest, the
     *  read-out published (contract v2 C.5). */
    void workerApplyDetail(const std::string& identity,
                           DeviceEntry& entry) noexcept;
    void publishDetail(const std::string& identity,
                       const ::nst::DeviceDetail& detail) noexcept;

    // --- worker-side ---
    void workerRegister(const std::shared_ptr<Registration>& reg) noexcept;
    void workerUnregister(const std::shared_ptr<Registration>& reg) noexcept;
    void workerDrain() noexcept;
    /** Worker thread: one log line a minute with the producer-path batch time
     *  histogram (owner ask, 15 Nov 2026). */
    void reportBatchTimes() noexcept;
    /** The calling thread's CPU time in microseconds (0 if unavailable). */
    static uint64_t threadCpuUs() noexcept;
    /** Histogram bucket of a batch time: <=100us, <=1ms, <=10ms, <=100ms, more.
     */
    static size_t batchBucket(uint64_t us) noexcept;
    void workerDispatch() noexcept;
    void workerApplyConfig(bool enabled, std::string endpoint,
                           std::string actuationEndpoint) noexcept;
    /** Worker thread, an activation: publish the read-out, start a fresh
     *  manifest round, replacing one in progress (streaming started, the
     *  endpoint changed, the library active again, recovery: the listener
     *  must get every entry again), and start the sequence of repeats
     *  (kManifestActivationRepeats) from now. */
    void workerManifestNow() noexcept;
    /** Worker thread, a round ended (or a repeat was skipped): arm the
     *  round timer for the next one. `again`: a change came during the
     *  round, one tick; else the next repeat still pending after the
     *  activation, at its time or one tick from now when that has passed;
     *  else the periodic round. */
    void armNextManifestRound(bool again) noexcept;
    /** Worker thread: arm the round timer for the next round, `delay` from
     *  now; `repeat`: it is the pending repeat after an activation. */
    void armManifestWait(std::chrono::milliseconds delay, bool repeat) noexcept;
    /** Worker thread: no device has a sensor in the library's manifest. */
    bool manifestEmpty() const noexcept;
    /** Worker thread: now, by the manifest clock. */
    std::chrono::steady_clock::time_point manifestNow() const;
    /** Worker thread, debounce timer: the manifest changed. Publishes the
     *  read-out; starts a round, or, while one is in progress, asks for a
     *  full round after it (the round in progress is not restarted, so a
     *  steady flow of changes cannot keep it from completing). */
    void workerManifestChanged() noexcept;
    /** Worker thread, round timer: the next part of the round in progress,
     *  otherwise a new round (the periodic repeat or the round asked for
     *  by a change; neither publishes the read-out, nothing changed since
     *  the debounce handler did). */
    void workerManifestRoundTimer() noexcept;
    /** Worker thread: begin a round from the first device and send its
     *  first part at once. Nothing while the library is inactive. */
    void startManifestRound() noexcept;
    /** Worker thread: send the next part(s) of the round, at most
     *  kManifestChunkSensors entries in all, from the devices and sensor
     *  ids as they are NOW (devices_; no device pointer or id is kept
     *  between ticks, so a device removed meanwhile is skipped). A part
     *  the library refuses is counted (Fail::Manifest) and the round goes
     *  on with the next one. Runs only while the library is active
     *  (workerApplyConfig stops the round when it turns it inactive). Arms
     *  the round timer: kManifestGap while
     *  parts remain, else as armNextManifestRound says (kManifestGap when a
     * change asked for another round). */
    void workerManifestStep() noexcept;
    /** Worker thread: forget the round in progress and disarm its timer
     *  (the library went inactive, or a fresh round replaces it). */
    void stopManifestRound() noexcept;
    void workerSettingsRead() noexcept;
    /** Worker thread, after publishState(): derive the participant read-out
     *  from the worker's flags (library, settings read, enabled, settings
     *  problem, apply rejected, suspended, sendFailing, active, endpoint);
     *  when State, Reason or Connected moved, store it under mutex_ and
     *  hand one callback to the subscriber's `post` outside the lock.
     *  `replay` reports the current read-out even when unchanged (new
     *  subscriber). */
    void publishParticipant(bool replay = false) noexcept;
    /** Worker thread: the read-out as the flags stand now (no side effect). */
    tal::nst::ParticipantReadout participantNow() const noexcept;
    /** Worker thread, one read's outcome: an error counts as Fail::Settings
     *  and arms the retry; properties are applied with workerApplyConfig. */
    void workerSettingsReply(const nst_settings::Properties& props,
                             const std::string& error) noexcept;
    /** Worker thread: Dispatch what the library holds before a
     *  configuration change; a refused or failed flush resets the readings
     *  so nothing stale is sent after the change. */
    void flushPending() noexcept;
    void rearm() noexcept;
    /** Worker thread: release and re-acquire every live reading so the
     *  library holds no value. A reading the library does not hand back is
     *  left null and uncounted (libraryRegistered) and the recovery timer
     *  is armed so registerLost() tries again. */
    void resetReadings() noexcept;
    /** Worker thread: register with the library every registration that has
     *  no reading and was not refused for good (Registration::refused).
     *  Returns how many are still without one. */
    size_t registerLost() noexcept;
    /** Worker thread: a reading the library did not hand back. Arms the
     *  recovery timer at the current backoff (recoveryBackoff_, doubling to
     *  kRecoveryMax like a suspension) unless streaming is suspended, whose
     *  own timer covers the retry. */
    void armLostRetry() noexcept;
    /** Worker thread: the library refused `reg` for good; counted once. */
    void markRefused(Registration& reg) noexcept;
    /** Worker thread, recovery timer: suspended -> re-arm, reset and send the
     *  manifest; not suspended -> only re-acquire lost readings, re-arming
     *  the timer while any stays lost. */
    void workerRecover() noexcept;
    void failure(Fail kind, std::string_view what) noexcept;
    /** The counting half of failure(): failures_[kind] and
     *  counters_.failures, no log line and no suspension logic. */
    void countFailure(Fail kind) noexcept;
    void success() noexcept;
    /** Worker thread: the flags as they are now. */
    State currentState() const noexcept;
    /** Worker thread: copy currentState() to state_ under mutex_ if it
     *  changed since the last publish. */
    void publishState() noexcept;
    /** Worker thread: derive streaming_ from the flags. */
    void syncStreaming() noexcept;
    /** Worker thread: set pending_ and its copy for the producer path. */
    void setPending(bool pending) noexcept;
    /** Worker thread, after each Dispatch: copy the library's statistics
     *  into libStats_ (nst_api.h documents GetStatisticsCounter as a
     *  per-instance read, not as callable from other threads). */
    void sampleLibraryStatistics() noexcept;
    bool shouldLog(Fail kind) noexcept;
    static uint64_t nowMs();
    static std::optional<double>
        toDouble(const nv::sensor_aggregation::DbusVariantType& v);

    // --- shared state (mutex_) ---
    std::filesystem::path cataloguePath_;
    std::unique_ptr<nst_settings::Source> settings_; // used by the worker
    std::map<std::string, DetailView> detailViews_;  // mutex_; key: identity
    // libnst's schema database (::nst::SchemaDatabase::Load of the compiled
    // catalog, lib/gen/nst); shared with the library via SetSchemaDatabase
    std::shared_ptr<const ::nst::SchemaDatabase> catalogue_;
    std::string
        installedRevision_; // from the .revision sidecar beside the .bin
    CatalogueState catalogueState_ = CatalogueState::Unloaded;
    CatalogueLoader
        catalogueLoader_; // tests only; empty = SchemaDatabase::Load
    /** The one read-out subscriber; mutex_. */
    struct ReadoutSubscriber
    {
        tal::nst::DeviceReadoutChanged callback;
        tal::nst::LoopPost post;
    };
    std::optional<ReadoutSubscriber> readoutSubscriber_;
    /** The one participant subscriber; mutex_. */
    struct ParticipantSubscriber
    {
        tal::nst::ParticipantChanged callback;
        tal::nst::LoopPost post;
        /** the read-out last handed to this subscriber's post; a replay
         *  of a read-out it already has is not posted again */
        std::optional<tal::nst::ParticipantReadout> delivered;
    };
    std::optional<ParticipantSubscriber> participantSubscriber_;
    /** The participant read-out as last published; mutex_ (nstParticipant
     *  reads it). Before namespaceInit it says what the daemon's object
     *  says from start: Stopped, LibraryNotReady. */
    tal::nst::ParticipantReadout participant_{
        tal::nst::ParticipantState::Stopped,
        tal::nst::ParticipantReason::LibraryNotReady, false};
    /** What the current subscriber was last told, by identity; worker-owned
     *  (publishReadouts diffs against it, the subscribe job clears it). */
    std::map<std::string, tal::nst::DeviceReadout> publishedReadouts_;
    /** A read-out rebuild for a changed period is queued on the worker and
     *  has not started: later changes ride on it. Guarded by mutex_. */
    bool periodPublishQueued_ = false;
    std::vector<PendingTelemetry> pendingTelemetry_; // registered while Loading
    std::map<Key, size_t, KeyLess>
        pendingIndex_; // key -> index in pendingTelemetry_
    std::vector<PendingKnob> pendingKnobs_;
    /** Knobs declared without an identity, by anchor path (C.8). */
    std::multimap<std::string, HeldKnob> heldKnobs_;
    /** Keys whose first-sight registration was refused, with the identity
     *  they carried: later records of the same key and identity are counted
     *  (updatesUnregistered) without a second lookup or log; a record with
     *  another identity tries again. */
    std::map<Key, std::string, KeyLess> refusedKeys_;
    bool revisionChecked_ = false; // C.6: one check per process
    nst_identity::DeviceIdRegistry deviceIds_;
    Registry registry_;
    /** (schema id, device id, sensor id) -> the key that owns that wire
     *  identity; a second key resolving to it is refused (duplicateIdentity).
     *  Widths follow zapp.fbs Namespace.schema_id uint32,
     *  DeviceURN.device_id uint64 and Reading.sensor_id (stored unsigned,
     *  <= kMaxSensorId). */
    using WireId = std::tuple<uint32_t, uint64_t, uint32_t>;
    std::map<WireId, Key> wireOwners_;
    Counters counters_;
    State state_; // worker-published copy of its flags
    /** `nst.lib.*` values last read on the worker (statistics()). */
    std::map<std::string, uint64_t> libStats_;
    mutable std::mutex mutex_;
    std::string processName_;
    LibraryFactory libraryFactory_; // tests only; empty = ::nst::Nst::Create

    // --- queue (queueMutex_) ---
    std::deque<Item> queue_;
    bool batchEnd_ = false;
    mutable std::mutex queueMutex_;

    /** True while values are being streamed (enabled, active, not
     *  suspended). Written by the worker whenever one of those flags moves
     *  (syncStreaming), read by the producer path, which then neither queues
     *  a value nor wakes the worker: a module that is not streaming costs
     *  the daemon's loop the registry lookup and the counters only. */
    std::atomic<bool> streaming_{false};
    /** Copy of pending_ for the producer path: values are in the library
     *  that no Dispatch has sent yet, so the end of a batch must still reach
     *  the worker when the batch itself queued nothing. */
    std::atomic<bool> pendingHint_{false};
    /** Set on the producer path when a record of the current batch left a
     *  value with a registration that has no reading yet (the worker adds it
     *  once the reading exists): the end of that batch must reach the worker
     *  although nothing was queued. Cleared at the end of the batch. */
    std::atomic<bool> batchHeld_{false};

    // --- worker-owned (no lock: touched only on the worker thread) ---
    std::unique_ptr<Worker> worker_;
    ::nst::NstPtr nst_{nullptr, nullptr};
    std::unique_ptr<Channel> channel_;
    /** Created and released on the worker; the handle is assigned under
     *  mutex_ so knobCounters() can take a reference from any thread. */
    std::shared_ptr<nst_knobs::KnobRegistry> knobs_;
    tal::nst::LoopPost
        knobPost_; // the producer's loop poster (one per process); mutex_
    std::map<Key, KnobReg, KeyLess> knobRegs_;        // mutex_
    static constexpr std::chrono::milliseconds kApplyTimeout{10000};
    std::map<std::string, DeviceEntry> devices_;      // key: identity value
    std::map<std::string, CachedDetail> detailCache_; // key: identity value
    // describeDevice calls made before namespaceInit created the worker;
    // posted to it right after start (mutex_).
    std::vector<std::pair<std::string, DescribedDetail>> pendingDescribes_;
    // Manifest round (see kManifestChunkSensors): the identities of the
    // devices of the round in devices_ order, the one being announced and
    // how far into it the round is. Identities, not Device pointers: each
    // tick looks the device up again.
    std::vector<std::string> manifestRound_;
    size_t manifestRoundNext_ = 0;
    // api: the last sensor id sent of device manifestRound_[manifestRoundNext_]
    // (::nst::Device::DispatchSensorManifest int32_t); empty = none yet
    std::optional<int32_t> manifestRoundAfter_;
    bool manifestRoundRunning_ = false;
    bool manifestRoundFailed_ = false; // a part of this round was refused
    bool manifestRoundAgain_ = false;  // a change asked for a round after it
    // Repeats after an activation (kManifestActivationRepeats): when the
    // activation was, the next repeat still pending (size() = none), whether
    // the round timer is waiting for that repeat, and when the round in
    // progress (or the last one) started.
    std::chrono::steady_clock::time_point manifestActivatedAt_{};
    size_t manifestRepeatNext_ = kManifestActivationRepeats.size();
    bool manifestRepeatArmed_ = false;
    std::chrono::steady_clock::time_point manifestRoundStartedAt_{};
    ManifestClock manifestClock_; // tests only; empty = steady_clock
    // The wait for the next round as last armed, -1 = none (tests read it
    // from another thread: manifestWaitForTest).
    std::atomic<std::chrono::milliseconds::rep> manifestWaitMs_{-1};
    bool enabled_ = false;
    bool active_ = false;
    bool suspended_ = false;
    bool pending_ = false;
    bool sendFailing_ = false; // a Dispatch failed since the last success
    std::string endpoint_;
    std::string actuationEndpoint_;
    /** The settings problem (transport the producer cannot use, port 0)
     *  last counted as Fail::Config: a repeat of the same reason on the
     *  next read is not counted again; empty when the last read had none. */
    std::string lastSettingsProblem_;
    bool lastSettingsTransport_ = false; // the problem is the Transport
    bool settingsRead_ = false;  // a settings reply has been applied once
    bool libraryFailed_ = false; // the library could not be created
    bool libraryLost_ = false;   // the worker ended and released the library
    bool applyRejected_ = false; // the library rejected the last apply
    tal::nst::ParticipantReadout
        lastParticipant_;        // what the worker last published
    size_t consecutiveFailures_ = 0;
    uint64_t addedSinceSuccess_ = 0; // values in the library, not yet sent
    std::chrono::milliseconds recoveryBackoff_ = kRecoveryInitial;
    std::array<uint64_t, static_cast<size_t>(Fail::Count)> failures_{};
    std::array<uint64_t, static_cast<size_t>(Fail::Count)> lastLogMs_{};
    uint64_t lastBatchReportMs_ = 0; // worker: once-a-minute batch-time line
    State lastPublished_; // what publishState() last copied to state_
};

} // namespace tal
