// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.

#pragma once

#include "nst_identity.hpp"

#include <nst_api.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <type_traits>
#include <vector>

/**
 * NST actuation knob core: the knob core is already the module.
 *
 * Layer 1: daemon-independent. No nsmd or pldmd types, no sdbusplus, no
 * coroutine types. Depends on libnst's public header, nstIdentity and the
 * standard library only. Identical copy in pldmd; later nvidia-tal/nst/.
 *
 * Rules enforced here so no daemon has to:
 *   - the DeviceLocator is built from the identity by one rule (locatorUuid),
 *   - the library callback never runs Apply on the library thread: it posts
 *     the job onto the daemon loop and waits with a timeout,
 *   - one request in flight per knob, a second one is refused with Failed;
 *     the knob stays busy until the setter's Done fires, even after the
 *     library thread gave up waiting (Timeout),
 *   - every outcome is counted,
 *   - the Status -> ::nst::ActuationStatus mapping lives here only.
 *
 * Threading: registerKnob / unregisterKnob / applyEndpoint run on the daemon
 * loop; onRequest runs on libnst's actuation I/O thread. The knob table is
 * guarded by one mutex; Apply and Done run on the loop and never hold it.
 */
namespace nst_knobs
{

/** (object path, interface, property) of the setter behind the knob; the same
 *  triple that names a telemetry value. */
using Key = std::tuple<std::string, std::string, std::string>;

/** api: ::nst::KnobType : uint16_t {CPU_POWER = 1, GPU_POWER = 2}; the
 *  values are equal by the static_asserts below (spec 19.2 KnobType). */
enum class KnobType : uint16_t
{
    CPUPower = 1,
    GPUPower = 2
};
static_assert(std::is_same_v<std::underlying_type_t<KnobType>,
                             std::underlying_type_t<::nst::KnobType>>);
static_assert(static_cast<uint16_t>(KnobType::CPUPower) ==
              static_cast<uint16_t>(::nst::KnobType::CPU_POWER));
static_assert(static_cast<uint16_t>(KnobType::GPUPower) ==
              static_cast<uint16_t>(::nst::KnobType::GPU_POWER));

/** Outcome of one Apply, daemon side. Not a wire field: the one wire mapping
 *  is toActuationStatus, so the enum keeps the default underlying type. */
enum class Status
{
    Ok = 0,
    InvalidValue,
    Failed,
    Unsupported,
    InvalidKnob,
    Timeout,
    Count
};

/** Same identity gate as telemetry (nst_identity::Tier) -> same device. */
struct Identity
{
    nst_identity::Tier tier = nst_identity::Tier::DeviceUuid;
    std::string value;
};

struct KnobMeta
{
    KnobType type = KnobType::GPUPower;
    Identity device;
    uint32_t index = 0; // api: ::nst::DeviceLocator::index uint32_t
};

/** Completion of one Apply; may be called from any point of the daemon's
 *  asynchronous setter, exactly once. Later calls are ignored. */
using Done = std::function<void(Status)>;

/** The daemon's existing setter, invoked ON THE DAEMON LOOP. Must call done()
 *  (synchronously or later); if it throws, the core reports Failed.
 *  value: api: ::nst::PowerKnobCallback watts float (spec 19.2: power limit
 *  in watts). */
using Apply = std::function<void(float value, Done done)>;

/** Hop onto the daemon's event loop from any thread. Must be thread-safe. */
using Post = std::function<void(std::function<void()>)>;

/** The two libnst calls behind a seam, so tests need no library or socket. */
struct Channel
{
    virtual ~Channel() = default;
    virtual void setKnobs(::nst::Device& device, ::nst::KnobType type,
                          std::vector<::nst::DeviceLocator> locators,
                          ::nst::PowerKnobCallback callback) = 0;
    /** ACTUATION_ENDPOINT_URL; empty = off. */
    virtual void setEndpoint(const std::string& url) = 0;
};

struct Counters
{
    uint64_t received = 0;                // callbacks entered
    uint64_t applied = 0;                 // Status::Ok
    uint64_t unknownLocator = 0;          // no knob behind the locator
    uint64_t refusedBusy = 0;             // a request was already in flight
    uint64_t refusedBusyRegistration = 0; // re-register of a busy knob
    uint64_t postFailed = 0;              // Post threw
    uint64_t timeouts = 0;                // Apply did not call done in time
    uint64_t announceFailed = 0;          // Channel::setKnobs threw
    std::array<uint64_t, static_cast<size_t>(Status::Count)> perStatus{};
};

/**
 * Locator uuid from the identity.
 *   Tier::DeviceUuid: the 16 bytes of the UUID text in RFC 4122 text order
 *     (hex pairs left to right, hyphens ignored, case-insensitive): byte 0 is
 *     the first two hex digits, byte 15 the last two. "8-4-4-4-12" or 32 bare
 *     hex digits are accepted; anything else throws std::invalid_argument.
 *   Other tiers: the first 16 bytes of SHA-256(value text) (deterministic,
 *     same digest family as nst_identity::deviceIdFromUuid).
 */
std::array<uint8_t, 16> locatorUuid(const Identity& identity);
// api: ::nst::DeviceLocator::uuid std::array<uint8_t, 16>, every byte
// pattern valid (spec 19.2 UUID: 16 opaque bytes)

/** {locatorUuid(meta.device), meta.index}. */
::nst::DeviceLocator makeLocator(const KnobMeta& meta);

/** Outcome of KnobRegistry::registerKnob: Ok, or the one reason nothing was
 *  registered. The module counts and logs each reason by name. */
enum class KnobRegistration : uint8_t
{
    Ok = 0,
    NoApply,         // Apply is empty
    InvalidIdentity, // the identity cannot form a locator (makeLocator threw)
    LocatorTaken,    // the locator is already behind another key
    Busy,            // a request is in flight on the old knob of this key
};

/** "ok", "no_apply", "invalid_identity", "locator_taken", "busy": the
 *  statistics suffix and the word in the refusal log line. */
const char* knobRegistrationName(KnobRegistration r) noexcept;

/** The one place the daemon status becomes a wire status.
 *  Ok->OK, InvalidValue->INVALID_VALUE, Failed->FAILED, Unsupported->
 *  UNSUPPORTED, InvalidKnob->INVALID_KNOB, Timeout->FAILED. */
::nst::ActuationStatus toActuationStatus(Status status) noexcept;

::nst::KnobType toNstKnobType(KnobType type) noexcept;

const char* statusName(Status status) noexcept;

/**
 * One per process, owned beside the producer. The library callback handed to
 * Channel::setKnobs captures `this`, so the owner must call
 * applyEndpoint("") (or destroy the library) before destroying the registry.
 * A setter's Done, by contrast, may fire at any time after the registry is
 * gone: it owns a reference to the knob table and is safe on its own.
 */
class KnobRegistry
{
  public:
    KnobRegistry(Channel& channel, Post post,
                 std::chrono::milliseconds applyTimeout);
    KnobRegistry(const KnobRegistry&) = delete;
    KnobRegistry& operator=(const KnobRegistry&) = delete;
    ~KnobRegistry() = default;

    /** Build the locator and (re)announce the knobs of (device, type).
     *  Re-registering a key replaces it unless a request is in flight on
     *  the old knob (Busy, counted refusedBusyRegistration). Nothing is
     *  registered when the identity cannot produce a locator
     *  (InvalidIdentity), the locator is already taken by another key
     *  (LocatorTaken), or Apply is empty (NoApply); the caller gets the one
     *  reason. A Channel failure is counted (announceFailed) and the knob
     *  stays registered for the next announce. */
    KnobRegistration registerKnob(const Key& key, const KnobMeta& meta,
                                  ::nst::Device& device, Apply apply);

    /** Device gone: announce (device, type) without it. No-op for an unknown
     *  key. */
    void unregisterKnob(const Key& key);

    /** From the settings object; empty = off. Never throws. Returns false
     *  (counted, previous endpoint kept) when the channel refused it. */
    bool applyEndpoint(const std::string& url) noexcept;

    /** Library thread: look up, post Apply onto the loop, wait, map. Never
     *  throws and never runs Apply on the calling thread. */
    ::nst::ActuationStatus onRequest(const ::nst::DeviceLocator& locator,
                                     float watts) noexcept;

    Counters counters() const;
    size_t size() const;
    std::optional<Key> keyFor(const ::nst::DeviceLocator& locator) const;
    std::optional<::nst::DeviceLocator> locatorFor(const Key& key) const;
    const std::string& endpoint() const
    {
        return endpoint_;
    }

  private:
    struct Knob
    {
        KnobMeta meta;
        ::nst::Device* device = nullptr; // owned by the library
        ::nst::DeviceLocator locator{};
        Apply apply;
        bool busy = false; // cleared only by the request's Done
        /** Token of whoever holds the knob: bumped on every (re)registration
         *  and again when a request takes it, so a Done of an earlier
         *  request (or a repeated Done) cannot free a later one. */
        size_t generation = 0;
    };

    /** The table a late Done still needs after the registry is gone: the
     *  Done keeps it alive through a shared_ptr while it runs, so the
     *  registry destructor never races with a completing setter. */
    struct Table
    {
        mutable std::mutex mutex;
        std::map<Key, Knob> knobs;
        std::map<::nst::DeviceLocator, Key> byLocator;
        Counters counters;
        size_t generation = 0;
    };

    /** Done of one request: frees the knob if `generation` is still the
     *  token the request took it with. Static on purpose: it must not touch
     *  the registry, only the table the Done owns a reference to. */
    static void release(Table& table, const Key& key,
                        size_t generation) noexcept;

    /** Collect every knob of (device, type) and hand the list to the channel.
     *  Called with the mutex held; the channel call itself is made unlocked
     *  because libnst may announce synchronously. */
    void announceLocked(std::unique_lock<std::mutex>& lock,
                        ::nst::Device& device, ::nst::KnobType type);
    ::nst::PowerKnobCallback callback();

    Channel& channel_;
    Post post_;
    std::chrono::milliseconds timeout_;
    std::string endpoint_;
    std::shared_ptr<Table> table_ = std::make_shared<Table>();
};

} // namespace nst_knobs
