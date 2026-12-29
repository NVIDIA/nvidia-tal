// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.

#include "nst_detail.hpp"
#include "nst_identity.hpp"
#include "tal_nst.hpp"

#include <signal.h>
#include <sys/eventfd.h>
#include <sys/types.h>
#include <unistd.h>

#include <nst/definitions.hpp>
#include <sdeventplus/event.hpp>
#include <sdeventplus/source/io.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

using tal::Identity;
using tal::NstModule;
using tal::SensorMeta;
using tal::nst::Definition;

namespace
{

// The interval parameter type of ::nst::Device::AcquireReading, taken from the
// installed library (uint64_t before zapp main 8118c782, uint16_t since).
template <class M>
struct AcquireThirdArg;
template <class R, class C, class A, class B, class D>
struct AcquireThirdArg<R (C::*)(A, B, D)>
{
    using type = D;
};
using AcquireIntervalMs =
    AcquireThirdArg<decltype(&::nst::Device::AcquireReading)>::type;
// The catalog this build generated from catalogue/src; meson passes its
// path in NST_CATALOGUE.
const std::filesystem::path kCatalogue = std::getenv("NST_CATALOGUE")
                                             ? std::getenv("NST_CATALOGUE")
                                             : "nvidia-5703.schemadb.bin";

// First active definition of the schema named `name`, as a producer would
// get it from the generated constants header.
static Definition firstActive(const NstModule&, const std::string& name)
{
    const tal::nst::SchemaInfo* info = nullptr;
    for (const tal::nst::SchemaInfo* s : tal::nst::schema_infos)
    {
        if (name == s->name)
        {
            info = s;
        }
    }
    if (info != nullptr)
    {
        for (const auto& row : tal::nst::rows)
        {
            if (row.active && row.definition.schemaId == info->schemaId)
            {
                return row.definition;
            }
        }
    }
    return Definition{};
}

static SensorMeta gpuMeta(const NstModule& m, const std::string& uuid)
{
    SensorMeta meta;
    meta.identity = Identity{Identity::Tier::DeviceUuid, uuid};
    meta.definition = firstActive(m, "gpu");
    return meta;
}

// Device identities used throughout (UUID text as sample identities).
static constexpr const char* kGpu0 = "c6064bff-8abc-438e-9652-08b2d5e993c9";
static constexpr const char* kGpu1 = "8dc46893-165c-4611-9d90-2bde4909b656";

/** One feed record as a producer builds it (contract v3): the two static
 *  facts ride on the record. `identity` is a view into the caller's buffer. */
static tal::TelemetryData record(const std::string& path,
                                 const tal::nst::Definition* def,
                                 std::string_view identity, double value,
                                 int rc = 0, const std::string& entity = {})
{
    tal::TelemetryData d;
    d.devicePath = path;
    d.interface = "xyz.openbmc_project.Sensor.Value";
    d.propName = "Value";
    d.rc = rc;
    d.value = value;
    d.associatedEntityPath = entity;
    d.timestamp = 1;
    d.definition = def;
    d.identity = identity;
    return d;
}

static void feed(NstModule& m, tal::TelemetryData d)
{
    std::vector<tal::TelemetryData> batch{std::move(d)};
    m.updateAggregateTelemetry(batch);
}

/** The read-out keyed by identity, as the producer publishes it;
 *  the tests below check what the module reports per device. */
static std::map<std::string, tal::nst::DeviceReadout>
    readouts(const NstModule& m)
{
    std::map<std::string, tal::nst::DeviceReadout> out;
    for (auto& r : m.nstDevices())
    {
        out.emplace(r.identity, std::move(r));
    }
    return out;
}

// --- a fake library for the send-failure paths (no socket, no transport) ---

struct FakeNst;

struct FakeReading : ::nst::Reading
{
    explicit FakeReading(FakeNst& owner) : owner(owner) {}
    void AddWindowReading(const ::nst::WindowReading&) override {}
    void AddValue(Precision) override;
    FakeNst& owner;
};

struct FakeDevice : ::nst::Device
{
    FakeDevice(FakeNst& owner, size_t index) : owner(owner), index(index) {}
    void AddSensor(::nst::SensorInfo) override;
    void RemoveSensor(int32_t) override;
    ::nst::Reading* AcquireReading(int32_t, ::nst::Nst::Precision,
                                   AcquireIntervalMs) override;
    void ReleaseReading(::nst::Reading*) override;
    ::nst::Snapshot* AcquireSnapshot() override
    {
        return nullptr;
    }
    void ReleaseSnapshot(::nst::Snapshot*) override {}
    void SetPowerKnobs(::nst::KnobType, std::vector<::nst::DeviceLocator>,
                       ::nst::PowerKnobCallback) override;
    // Added by libnst rel/0.4.x e8479dd6 (knobs that can be set and
    // queried); the module registers through the three-argument form, the
    // fake only has to be concrete.
    void SetPowerKnobs(::nst::KnobType, std::vector<::nst::DeviceLocator>,
                       ::nst::PowerKnobCallback,
                       ::nst::PowerKnobQueryCallback) override
    {}
    // The module's manifest path: one part of a round. Recorded in the
    // owner's log; like the library it refuses an id the device does not
    // have.
    void DispatchSensorManifest(const int32_t* ids, size_t count) override;
    // The module does not call it; the fake only has to be concrete.
    std::optional<::nst::SchemaSensor>
        FindSensor(std::string_view, std::string_view) const override
    {
        return std::nullopt;
    }
    FakeNst& owner;
    const size_t index;        // position in FakeNst::devices (creation order)
    std::set<int32_t> sensors; // added and not removed; FakeNst::mutex
    std::atomic<bool> removed{false}; // RemoveDevice was called on it
};

/** Dispatch result and throw are set by the test; everything the module
 *  does on the library is counted. Only the worker thread calls into it. */
struct FakeNst : ::nst::Nst
{
    std::atomic<bool> dispatchOk{true};
    std::atomic<bool> dispatchThrows{false};
    std::atomic<bool> acquireFails{false}; // AcquireReading returns null
    std::atomic<bool> addValueThrows{false};
    std::atomic<bool> removeThrows{false};
    std::atomic<bool> setConfigThrows{false};
    std::atomic<bool> manifestThrows{false};
    std::atomic<bool> addDeviceThrows{false};
    std::atomic<bool> addDeviceNull{false};
    std::atomic<bool> removeDeviceThrows{false};
    std::atomic<bool> addSensorThrows{false};
    std::atomic<bool> releaseThrows{false};
    std::atomic<bool> statisticsThrow{false};
    // Adversarial modes (worker thread): a throw, a null/false result, or a
    // hang of N ms inside the library call; switchable mid-test.
    std::atomic<bool> acquireThrows{false};
    std::atomic<int> addSensorHangMs{0};
    std::atomic<int> acquireHangMs{0};
    std::atomic<int> addValueHangMs{0};
    std::atomic<int> dispatchHangMs{0};
    // Deterministic hang: while `hold` is set every hanging call site
    // blocks (on the worker) until the test clears it; `inHang` counts the
    // calls inside a hang, so a test can see the worker is blocked in the
    // library without a clock.
    std::atomic<bool> hold{false};
    std::atomic<unsigned> inHang{0};
    void hang(const std::atomic<int>& ms)
    {
        ++inHang;
        if (const int n = ms.load(); n > 0)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(n));
        }
        while (hold)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        --inHang;
    }
    std::atomic<uint64_t> dispatches{0};
    // Nst::DispatchManifest calls: the module never sends the whole
    // manifest in one call.
    std::atomic<size_t> wholeManifests{0};
    // Device::DispatchSensorManifest calls, refused ones included, and
    // those made on a device after RemoveDevice (never allowed).
    std::atomic<size_t> manifestParts{0};
    std::atomic<size_t> partsAfterRemove{0};
    /** This one call (counted from 0) throws; -1: none. */
    std::atomic<ssize_t> manifestThrowsOnPart{-1};
    /** One accepted DispatchSensorManifest call. `round` is roundTag() at
     *  the call (a test sets it to the module's count of completed rounds,
     *  so the parts of one round carry one tag). */
    struct ManifestPart
    {
        size_t device = 0; // FakeDevice::index
        std::vector<int32_t> ids;
        size_t round = 0;
        std::chrono::steady_clock::time_point at;
    };
    std::vector<ManifestPart> parts; // mutex
    std::function<size_t()> roundTag;
    /** Runs on the worker inside every DispatchSensorManifest, before the
     *  outcome is decided, with the call's number (from 0): a test's way
     *  into a round in progress. Set before the round starts. */
    std::function<void(size_t)> onManifestPart;
    std::vector<ManifestPart> partLog() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return parts;
    }
    /** The ids device `index` holds now, ascending. */
    std::vector<int32_t> sensorsOf(size_t index) const
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto& have = devices.at(index)->sensors;
        return {have.begin(), have.end()};
    }
    std::atomic<uint64_t> adds{0};
    // every value handed to AddValue, as a double, in order (under mutex)
    std::vector<double> values;
    std::atomic<uint64_t> acquires{0};
    std::atomic<uint64_t> releases{0};
    std::atomic<uint64_t> removes{0};
    std::atomic<uint64_t> removedDevices{0};
    std::atomic<uint64_t> addSensors{0};
    /** Runs on the worker inside every AcquireReading, before the result is
     *  decided: a test's way into the window of a reset (the registration
     *  is not streamable between the release and the re-acquire). Set by
     *  the test thread before the call that triggers it. */
    std::function<void()> onAcquire;
    std::deque<std::unique_ptr<FakeDevice>> devices;
    std::deque<std::unique_ptr<FakeReading>> readings;

    /** SetConfig and SetPowerKnobs calls, read by the test thread. */
    struct Announce
    {
        ::nst::KnobType type;
        std::vector<::nst::DeviceLocator> locators;
        ::nst::PowerKnobCallback callback;
    };
    mutable std::mutex mutex;
    std::vector<std::pair<::nst::ConfigKey, ::nst::ConfigValue>> configs;
    std::vector<Announce> announces;
    std::vector<::nst::SensorInfo> sensorInfos; // every AddSensor, in order

    /** The device detail of the last AddSensor (nullopt when none carried
     *  one). */
    std::optional<::nst::DeviceDetail> lastDetail() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (sensorInfos.empty())
        {
            return std::nullopt;
        }
        return sensorInfos.back().device_detail;
    }

    std::vector<std::pair<::nst::ConfigKey, ::nst::ConfigValue>>
        configLog() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return configs;
    }
    size_t announceCount() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return announces.size();
    }
    Announce lastAnnounce() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return announces.back();
    }
    /** Values SetConfig received for `key`, in order. */
    std::vector<::nst::ConfigValue> configValues(::nst::ConfigKey key) const
    {
        std::vector<::nst::ConfigValue> out;
        for (const auto& [k, v] : configLog())
        {
            if (k == key)
            {
                out.push_back(v);
            }
        }
        return out;
    }

    /** SetConfig throws for this one key only (-1: none); a library that
     *  rejects the endpoint while everything else takes. */
    std::atomic<int> setConfigThrowsOnKey{-1};
    /** Whether the thread of the last SetConfig (the worker) blocked
     *  SIGUSR1 and SIGUSR2. */
    std::atomic<bool> callerBlocksUserSignals{false};
    void SetConfig(::nst::ConfigKey key, ::nst::ConfigValue value) override
    {
        sigset_t mask;
        sigemptyset(&mask);
        pthread_sigmask(SIG_BLOCK, nullptr, &mask);
        callerBlocksUserSignals = sigismember(&mask, SIGUSR1) == 1 &&
                                  sigismember(&mask, SIGUSR2) == 1;
        if (setConfigThrows || static_cast<int>(key) == setConfigThrowsOnKey)
        {
            throw std::runtime_error("SetConfig refused");
        }
        std::lock_guard<std::mutex> lock(mutex);
        configs.emplace_back(key, std::move(value));
    }
    ::nst::ConfigValue GetConfig(::nst::ConfigKey) const override
    {
        return false;
    }
    void AddRawPayload(uint32_t, uint32_t, const uint8_t*, uint16_t) override {}
    bool Dispatch() override
    {
        ++dispatches;
        hang(dispatchHangMs);
        if (dispatchThrows)
        {
            throw std::runtime_error("transport down");
        }
        return dispatchOk;
    }
    ::nst::Device* AddDevice(uint32_t, uint32_t, uint64_t) override
    {
        if (addDeviceThrows)
        {
            throw std::runtime_error("AddDevice refused");
        }
        if (addDeviceNull)
        {
            return nullptr;
        }
        std::lock_guard<std::mutex> lock(mutex);
        devices.push_back(std::make_unique<FakeDevice>(*this, devices.size()));
        return devices.back().get();
    }
    void RemoveDevice(::nst::Device* device) override
    {
        if (removeDeviceThrows)
        {
            throw std::runtime_error("RemoveDevice refused");
        }
        // The fake keeps the object, so a later call on it is seen, not
        // a use after free.
        static_cast<FakeDevice*>(device)->removed = true;
        ++removedDevices;
    }
    void DispatchManifest() override
    {
        ++wholeManifests;
    }
    // Added by zapp main 5d3df0df; unused by the module (own schema database).
    void
        SetSchemaDatabase(std::shared_ptr<const ::nst::SchemaDatabase>) override
    {}
    std::string GetSensorManifestJson() const override
    {
        return {};
    }
#ifdef NST_ENABLE_STATISTICS
    uint64_t GetStatisticsCounter(StatisticsCounter) const override
    {
        if (statisticsThrow)
        {
            throw std::runtime_error("statistics unavailable");
        }
        return 0;
    }
    void ResetStatisticsCounter(StatisticsCounter) override {}
    void ResetStatistics() override {}
#endif

    /** Hand the module this fake; the test owns it (no-op deleter). */
    NstModule::LibraryFactory factory()
    {
        return
            [this] { return ::nst::NstPtr{this, [](::nst::Nst*) noexcept {}}; };
    }
};

::nst::Reading* FakeDevice::AcquireReading(int32_t, ::nst::Nst::Precision,
                                           AcquireIntervalMs)
{
    ++owner.acquires;
    if (owner.onAcquire)
    {
        owner.onAcquire();
    }
    owner.hang(owner.acquireHangMs);
    if (owner.acquireThrows)
    {
        throw std::runtime_error("AcquireReading refused");
    }
    if (owner.acquireFails)
    {
        return nullptr;
    }
    owner.readings.push_back(std::make_unique<FakeReading>(owner));
    return owner.readings.back().get();
}

void FakeDevice::ReleaseReading(::nst::Reading*)
{
    ++owner.releases;
    if (owner.releaseThrows)
    {
        throw std::runtime_error("ReleaseReading refused");
    }
}

void FakeDevice::AddSensor(::nst::SensorInfo info)
{
    owner.hang(owner.addSensorHangMs);
    if (owner.addSensorThrows)
    {
        throw std::runtime_error("AddSensor refused");
    }
    ++owner.addSensors;
    std::lock_guard<std::mutex> lock(owner.mutex);
    sensors.insert(info.sensor_id);
    owner.sensorInfos.push_back(std::move(info));
}

void FakeDevice::RemoveSensor(int32_t id)
{
    ++owner.removes;
    if (owner.removeThrows)
    {
        throw std::runtime_error("RemoveSensor refused");
    }
    std::lock_guard<std::mutex> lock(owner.mutex);
    sensors.erase(id);
}

void FakeDevice::DispatchSensorManifest(const int32_t* ids, size_t count)
{
    const size_t call = owner.manifestParts++;
    if (removed)
    {
        ++owner.partsAfterRemove;
    }
    if (owner.onManifestPart)
    {
        owner.onManifestPart(call);
    }
    if (owner.manifestThrows ||
        owner.manifestThrowsOnPart == static_cast<ssize_t>(call))
    {
        throw std::runtime_error("DispatchSensorManifest refused");
    }
    FakeNst::ManifestPart part;
    part.device = index;
    part.ids.assign(ids, ids + count);
    part.round = owner.roundTag ? owner.roundTag() : 0;
    part.at = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(owner.mutex);
    for (const int32_t id : part.ids)
    {
        if (sensors.count(id) == 0)
        {
            throw std::runtime_error("sensor was not added to the device");
        }
    }
    owner.parts.push_back(std::move(part));
}

void FakeReading::AddValue(Precision value)
{
    {
        std::lock_guard<std::mutex> lock(owner.mutex);
        owner.values.push_back(
            std::visit([](auto v) { return static_cast<double>(v); }, value));
    }
    ++owner.adds;
    owner.hang(owner.addValueHangMs);
    if (owner.addValueThrows)
    {
        throw std::runtime_error("AddValue refused");
    }
}

void FakeDevice::SetPowerKnobs(::nst::KnobType type,
                               std::vector<::nst::DeviceLocator> locators,
                               ::nst::PowerKnobCallback callback)
{
    std::lock_guard<std::mutex> lock(owner.mutex);
    owner.announces.push_back({type, std::move(locators), std::move(callback)});
}

// --- a fake settings source (the worker's view of the settings objects, the
// telemetry and actuation object merged as nst_settings::readChain delivers
// them) ---

using tal::nst_settings::Properties;
using tal::nst_settings::ReadHandler;

/** Scripted by the test thread (props/error/flags), driven on the worker's
 *  loop through an eventfd so replies and change notifications arrive on
 *  the worker thread, as the real source delivers them. */
struct FakeSettings
{
    std::mutex mutex;
    Properties props;
    std::string error;
    std::atomic<bool> throwOnAttach{false};
    std::atomic<bool> throwOnRead{false};
    std::atomic<bool> holdReplies{false}; // deliver only on release()
    std::atomic<unsigned> attaches{0};
    std::atomic<unsigned> reads{0};
    std::atomic<unsigned> replies{0};
    std::atomic<unsigned> detaches{0};
    std::atomic<bool> changeRequested{false};
    std::atomic<bool> releaseRequested{false};
    // worker side
    std::function<void()> onChanged;
    ReadHandler pending;
    std::optional<sdeventplus::Event> event;
    std::unique_ptr<sdeventplus::source::IO> io;
    int fd = -1;

    ~FakeSettings()
    {
        if (fd >= 0)
        {
            ::close(fd);
        }
    }
    void set(Properties p, std::string e = {})
    {
        std::lock_guard<std::mutex> lock(mutex);
        props = std::move(p);
        error = std::move(e);
    }
    void attach(sd_event* loop, std::function<void()> changed)
    {
        ++attaches;
        if (throwOnAttach)
        {
            throw std::runtime_error("no system bus");
        }
        onChanged = std::move(changed);
        fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        event.emplace(loop);
        io = std::make_unique<sdeventplus::source::IO>(
            *event, fd, EPOLLIN,
            [this](sdeventplus::source::IO&, int, uint32_t) { deliver(); });
    }
    void read(ReadHandler handler)
    {
        ++reads;
        if (throwOnRead)
        {
            throw std::runtime_error("GetAll not sent");
        }
        pending = std::move(handler); // replaces one in flight
        if (!holdReplies)
        {
            kick();
        }
    }
    void detach() noexcept
    {
        ++detaches;
        pending = nullptr;
        io.reset();
        event.reset();
    }
    void kick()
    {
        if (fd >= 0)
        {
            const uint64_t one = 1;
            [[maybe_unused]] const ssize_t n = ::write(fd, &one, sizeof(one));
        }
    }
    /** Test thread: the object's properties changed. */
    void change()
    {
        changeRequested = true;
        kick();
    }
    /** Test thread: deliver the held reply. */
    void release()
    {
        releaseRequested = true;
        kick();
    }
    void deliver()
    {
        uint64_t count = 0;
        [[maybe_unused]] const ssize_t n = ::read(fd, &count, sizeof(count));
        if (changeRequested.exchange(false) && onChanged)
        {
            onChanged(); // the module reads again
        }
        if (pending && (!holdReplies || releaseRequested.exchange(false)))
        {
            auto handler = std::move(pending);
            pending = nullptr;
            Properties p;
            std::string e;
            {
                std::lock_guard<std::mutex> lock(mutex);
                p = props;
                e = error;
            }
            ++replies;
            handler(std::move(p), std::move(e));
        }
    }

    /** The Source the module owns; the fake itself outlives the module. */
    std::unique_ptr<tal::nst_settings::Source> source()
    {
        struct Proxy : tal::nst_settings::Source
        {
            explicit Proxy(FakeSettings& f) : f(f) {}
            void attach(sd_event* loop, std::function<void()> c) override
            {
                f.attach(loop, std::move(c));
            }
            void read(ReadHandler h) override
            {
                f.read(std::move(h));
            }
            void detach() noexcept override
            {
                f.detach();
            }
            FakeSettings& f;
        };
        return std::make_unique<Proxy>(*this);
    }
};

/** First active definition whose sensor type has the value type `type`
 *  (byte, bool, int16, uint16, int32, uint32, float32, float64). */
static std::optional<Definition> firstActiveOfValueType(const NstModule&,
                                                        const std::string& type)
{
    for (const auto& row : tal::nst::rows)
    {
        if (row.active && type == row.valueType)
        {
            return row.definition;
        }
    }
    return std::nullopt;
}

template <typename Pred>
static bool
    waitFor(Pred pred,
            std::chrono::milliseconds timeout = std::chrono::milliseconds(3000))
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!pred())
    {
        if (std::chrono::steady_clock::now() >= deadline)
        {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

// The longest the first manifest repeat (due 1 s after the activation) may
// take to arrive by itself on a loaded host.
static constexpr std::chrono::milliseconds kFirstRepeatWait{5000};

/** A manifest clock that stands still. With it the module records its
 *  waits for a manifest repeat or the periodic round instead of arming
 *  them, so a test that counts manifest rounds never gets one from a timer
 *  that ran out while it was busy (the first repeat is due after 1 s). */
static NstModule::ManifestClock frozenManifestClock()
{
    return [] { return std::chrono::steady_clock::time_point{}; };
}

/** Stops and joins a test's helper thread when the scope ends, so a failed
 *  ASSERT (which returns from the test body) never leaves a joinable
 *  std::thread behind: its destructor would call std::terminate and take
 *  the whole test binary down. */
struct StopJoin
{
    std::atomic<bool>& stop;
    std::thread& thread;
    ~StopJoin()
    {
        stop = true;
        if (thread.joinable())
        {
            thread.join();
        }
    }
};

/** Clears a hold flag when the scope ends, so a failed ASSERT while the
 *  worker is held in the fake never leaves it held for the module's
 *  destructor to join against. */
struct ClearOnExit
{
    std::atomic<bool>& flag;
    ~ClearOnExit()
    {
        flag = false;
    }
};

/** Run the worker's queue to the end: true once every job posted so far
 *  ran. The flag the job sets is shared with it, so a job that runs after
 *  a timeout (the test has given up and returned) writes into live memory,
 *  never into a destroyed local. */
static bool
    drained(NstModule& m,
            std::chrono::milliseconds timeout = std::chrono::milliseconds(3000))
{
    auto done = std::make_shared<std::atomic<bool>>(false);
    m.postForTest([done] { *done = true; });
    return waitFor([done] { return done->load(); }, timeout);
}

/** A gate a test-supplied loader waits behind, so the test can act while
 *  the worker is inside the catalog read. It opens when the test says so
 *  and, failing that, when its scope ends: declared after the module it
 *  gates, it is destroyed first, so a failed ASSERT never leaves the
 *  worker blocked in wait() for the module's destructor to join. */
struct Gate
{
    std::promise<void> promise;
    std::shared_future<void> released = promise.get_future().share();
    bool opened = false;
    void open()
    {
        if (!opened)
        {
            opened = true;
            promise.set_value();
        }
    }
    ~Gate()
    {
        open();
    }
};

/** namespaceInit returns before the worker has read the catalog; the
 *  tests below register against a loaded catalog, so wait for the read. */
static bool initLoaded(NstModule& m, const char* process)
{
    if (!m.namespaceInit(process))
    {
        return false;
    }
    return waitFor([&] {
        return m.catalogueState() != NstModule::CatalogueState::Loading;
    });
}

/** One GPU sensor registered with the fake library, streaming enabled to a
 *  numeric udp endpoint; the fixture's push() queues one value with a batch
 *  end so the worker dispatches at once. */
struct SendFailure : public ::testing::Test
{
    FakeNst fake; // before the module: outlives it
    NstModule m{kCatalogue};

    void SetUp() override
    {
        m.setLibraryFactoryForTest(fake.factory());
        m.setManifestClockForTest(frozenManifestClock());
        ASSERT_TRUE(initLoaded(m, "nsmd"));
        ASSERT_TRUE(m.registerTelemetry(
            "/gpu0", "i", "Value",
            gpuMeta(m, "c6064bff-8abc-438e-9652-08b2d5e993c9")));
        m.applyConfig(true, "udp://127.0.0.1:5000");
        ASSERT_TRUE(waitFor([&] {
            return m.counters().libraryRegistered == 1 &&
                   m.counters().configApplied == 1;
        }));
        ASSERT_TRUE(m.streaming());
        ASSERT_EQ(fake.acquires, 1u);
    }

    void push(double value = 42.0)
    {
        tal::TelemetryData d;
        d.devicePath = "/gpu0";
        d.interface = "i";
        d.propName = "Value";
        d.rc = 0;
        d.value = value;
        d.timestamp = 1;
        std::vector<tal::TelemetryData> batch{d};
        m.updateAggregateTelemetry(batch);
    }

    /** Fail every Dispatch until streaming is suspended. */
    void suspend()
    {
        fake.dispatchOk = false;
        for (unsigned i = 1; i <= NstModule::kMaxConsecutiveFailures; ++i)
        {
            push();
            ASSERT_TRUE(waitFor([&] {
                return m.counters().valuesDropped >= i;
            })) << "failure "
                << i;
        }
        ASSERT_TRUE(m.suspendedForTest());
    }
};
} // namespace

TEST(NstModule, InitLoadsTheCatalogue)
{
    NstModule m(kCatalogue);
    ASSERT_TRUE(initLoaded(m, "nsmd"));
    ASSERT_NE(m.catalogue(), nullptr);
    EXPECT_GE(std::size(tal::nst::schema_infos), 4u);
}

TEST(NstModule, MissingCatalogueLeavesTheModuleInert)
{
    NstModule m("fixtures/does-not-exist.json");
    // init itself succeeds: the read happens on the worker
    EXPECT_TRUE(m.namespaceInit("nsmd"));
    ASSERT_TRUE(waitFor([&] {
        return m.catalogueState() == NstModule::CatalogueState::Missing;
    }));
    EXPECT_EQ(m.catalogue(), nullptr);
    SensorMeta meta;
    meta.identity = Identity{Identity::Tier::DeviceUuid, "u"};
    meta.definition = Definition{257, 1};
    EXPECT_FALSE(m.registerTelemetry("/p", "i", "P", meta));
    EXPECT_EQ(m.counters().unmapped, 1u);
    EXPECT_EQ(m.size(), 0u);
}

TEST(NstModule, InitReturnsBeforeTheCatalogueIsReadAndMapsHeldRegistrations)
{
    // A loader that blocks until the test lets it go stands in for a large
    // catalog: namespaceInit must still return at once, a registration
    // made meanwhile is accepted and mapped once the read completes, and an
    // unregistration meanwhile drops it before it is ever mapped. The meta
    // comes from a second module that has the same catalog loaded, since
    // the one under test cannot resolve definitions yet.
    NstModule reference(kCatalogue);
    ASSERT_TRUE(initLoaded(reference, "nsmd"));
    const SensorMeta meta = gpuMeta(reference,
                                    "c6064bff-8abc-438e-9652-08b2d5e993c9");
    NstModule m(kCatalogue);
    Gate gate; // after the module: destroyed first
    m.setCatalogueLoaderForTest(
        [released = gate.released](const std::filesystem::path& p) {
        released.wait();
        return ::nst::SchemaDatabase::Load(p.string());
    });
    EXPECT_EQ(m.catalogueState(), NstModule::CatalogueState::Unloaded);
    EXPECT_FALSE(m.registerTelemetry("/gpu0", "i", "Early", meta));
    const auto t0 = std::chrono::steady_clock::now();
    ASSERT_TRUE(m.namespaceInit("nsmd"));
    const auto spent = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0);
    EXPECT_LT(spent.count(), 200);
    EXPECT_EQ(m.catalogueState(), NstModule::CatalogueState::Loading);
    EXPECT_TRUE(m.registerTelemetry("/gpu0", "i", "Value", meta));
    EXPECT_TRUE(m.registerTelemetry("/gpu0", "i", "Dropped", meta));
    m.unregisterTelemetry("/gpu0", "i", "Dropped");
    EXPECT_EQ(m.counters().acceptedBeforeCatalogue, 2u);
    EXPECT_EQ(m.counters().registered, 0u);
    EXPECT_FALSE(m.registration({"/gpu0", "i", "Value"}).has_value());
    gate.open();
    ASSERT_TRUE(waitFor([&] {
        return m.catalogueState() == NstModule::CatalogueState::Loaded;
    }));
    ASSERT_TRUE(waitFor(
        [&] { return m.registration({"/gpu0", "i", "Value"}).has_value(); }));
    EXPECT_EQ(m.counters().registered, 1u);
    EXPECT_EQ(m.counters().unmapped, 1u); // the one before init
    EXPECT_FALSE(m.registration({"/gpu0", "i", "Dropped"}).has_value());
    EXPECT_EQ(m.size(), 1u);
}

TEST(NstModule, RegistrationResolvesDefinitionIdentityAndSensorId)
{
    NstModule m(kCatalogue);
    ASSERT_TRUE(initLoaded(m, "nsmd"));
    const std::string uuid = "c6064bff-8abc-438e-9652-08b2d5e993c9";
    auto meta = gpuMeta(m, uuid);
    ASSERT_TRUE(
        m.registerTelemetry("/gpu0", "xyz.Sensor.Value", "Value", meta));
    const auto reg = m.registration({"/gpu0", "xyz.Sensor.Value", "Value"});
    ASSERT_TRUE(reg.has_value());
    EXPECT_EQ(reg->identity.value, uuid);
    EXPECT_EQ(reg->definition.schemaId, meta.definition.schemaId);
    EXPECT_EQ(m.counters().registered, 1u);

    // Repeated part: slot shifts the id base (chapter 4, 5.4).
    auto portMeta = meta;
    portMeta.slot = 3;
    ASSERT_TRUE(m.registerTelemetry("/gpu0/port3", "xyz.Sensor.Value", "Value",
                                    portMeta));
    const auto portReg =
        m.registration({"/gpu0/port3", "xyz.Sensor.Value", "Value"});
    ASSERT_TRUE(portReg.has_value());
    EXPECT_EQ(portReg->slot, 3u);
    EXPECT_EQ(NstModule::sensorIdFor(0, 7), 7u);
    EXPECT_EQ(NstModule::sensorIdFor(2, 7), 519u);

    // A slot outside the id layout is refused before the shift can wrap.
    auto badSlot = meta;
    badSlot.slot = NstModule::kMaxSlot + 1;
    EXPECT_FALSE(m.registerTelemetry("/gpu0/portX", "xyz.Sensor.Value", "Value",
                                     badSlot));
    EXPECT_EQ(m.counters().unmapped, 1u);
    EXPECT_EQ(m.counters().registered, 2u);
}

TEST(NstModule, DuplicateWireIdentityIsRefusedUntilTheOwnerUnregisters)
{
    NstModule m(kCatalogue);
    ASSERT_TRUE(initLoaded(m, "nsmd"));
    const auto meta = gpuMeta(m, "c6064bff-8abc-438e-9652-08b2d5e993c9");
    ASSERT_TRUE(
        m.registerTelemetry("/gpu0", "xyz.Sensor.Value", "Value", meta));
    // Another key resolving to the same (schema, device, sensor) is refused.
    EXPECT_FALSE(
        m.registerTelemetry("/gpu0alias", "xyz.Sensor.Value", "Value", meta));
    EXPECT_EQ(m.counters().duplicateIdentity, 1u);
    EXPECT_EQ(m.counters().registered, 1u);
    EXPECT_EQ(m.size(), 1u);
    // The same key again is a replace, not a duplicate.
    EXPECT_TRUE(
        m.registerTelemetry("/gpu0", "xyz.Sensor.Value", "Value", meta));
    EXPECT_EQ(m.counters().duplicateIdentity, 1u);
    EXPECT_EQ(m.size(), 1u);
    // Once the owner is gone the other key may take the identity.
    m.unregisterTelemetry("/gpu0", "xyz.Sensor.Value", "Value");
    EXPECT_TRUE(
        m.registerTelemetry("/gpu0alias", "xyz.Sensor.Value", "Value", meta));
    EXPECT_EQ(m.counters().duplicateIdentity, 1u);
    EXPECT_EQ(m.size(), 1u);
    EXPECT_TRUE(m.registration({"/gpu0alias", "xyz.Sensor.Value", "Value"})
                    .has_value());
}

TEST(NstModule, UnknownDeferredAndUnidentifiedRegistrationsAreCountedNotStored)
{
    NstModule m(kCatalogue);
    ASSERT_TRUE(initLoaded(m, "pldmd"));
    const std::string uuid = "8dc46893-165c-4611-9d90-2bde4909b656";
    auto meta = gpuMeta(m, uuid);

    auto unknown = meta;
    unknown.definition.idOffset = 0xFFFF; // the name resolves to another id
    EXPECT_FALSE(m.registerTelemetry("/a", "i", "P", unknown));
    EXPECT_EQ(m.counters().unmapped, 1u);

    // a deferred definition, if the catalog has one
    for (const auto& row : tal::nst::rows)
    {
        if (!row.active)
        {
            auto deferred = meta;
            deferred.definition = row.definition;
            EXPECT_FALSE(m.registerTelemetry("/b", "i", "P", deferred));
            EXPECT_EQ(m.counters().deferred, 1u);
            break;
        }
    }
    auto noIdentity = meta;
    noIdentity.identity.value.clear();
    EXPECT_FALSE(m.registerTelemetry("/d", "i", "P", noIdentity));
    EXPECT_EQ(m.counters().identityRefused, 1u);
    EXPECT_EQ(m.size(), 0u);
}

TEST(NstModule, UpdatesAreCountedAgainstRegistrations)
{
    NstModule m(kCatalogue);
    ASSERT_TRUE(initLoaded(m, "nsmd"));
    auto meta = gpuMeta(m, "c6064bff-8abc-438e-9652-08b2d5e993c9");
    ASSERT_TRUE(m.registerTelemetry("/gpu0", "i", "Value", meta));
    std::vector<uint8_t> raw;
    nv::sensor_aggregation::DbusVariantType v = 42.0;
    // Give the worker a moment to register the sensor with the library.
    for (int i = 0; i < 200 && m.counters().libraryRegistered == 0; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_EQ(m.counters().libraryRegistered, 1u);
    m.updateTelemetry("/gpu0", "i", "Value", raw, 1, 0, v);
    m.updateTelemetry("/other", "i", "Value", raw, 1, 0, v);
    EXPECT_EQ(m.counters().updates, 1u);
    EXPECT_EQ(m.counters().updatesUnregistered, 1u);
    EXPECT_FALSE(m.streaming()); // no endpoint configured: values are dropped
                                 // at the worker
    m.unregisterTelemetry("/gpu0", "i", "Value");
    EXPECT_EQ(m.counters().unregistered, 1u);
    EXPECT_EQ(m.size(), 0u);
}

TEST(NstModule, KnobRegistrationGoesThroughTheModule)
{
    NstModule m(kCatalogue);
    ASSERT_TRUE(initLoaded(m, "nsmd"));
    tal::nst::KnobMeta meta;
    meta.definition = &tal::nst::gpu::knobs::base_power_limit_oneshot;
    meta.identity = kGpu0;
    bool applied = false;
    auto apply = [&applied](double, tal::nst::KnobDone done) {
        applied = true;
        done(tal::nst::KnobStatus::Ok);
    };
    auto post = [](std::function<void()> job) { job(); };
    ASSERT_TRUE(m.registerKnob("/gpu0", "xyz.Control.Power.Cap", "PowerCap",
                               meta, apply, post));
    EXPECT_EQ(m.counters().knobsRegistered, 1u);
    for (int i = 0; i < 200 && !(m.knobCounters() && m.counters().devices == 1);
         ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_EQ(m.counters().devices, 1u);
    ASSERT_TRUE(m.knobCounters().has_value());
    // empty identity is HELD (contract v3 C.8), not refused
    tal::nst::KnobMeta held = meta;
    held.identity = {};
    EXPECT_TRUE(m.registerKnob("/x", "i", "P", held, apply, post));
    EXPECT_EQ(m.counters().knobsRefused, 0u);
    EXPECT_EQ(m.counters().knobsHeld, 1u);
    EXPECT_EQ(m.heldKnobs(), 1u);
    m.unregisterKnob("/x", "i", "P");
    EXPECT_EQ(m.heldKnobs(), 0u);
    m.unregisterKnob("/gpu0", "xyz.Control.Power.Cap", "PowerCap");
    EXPECT_FALSE(applied); // no request arrived: apply never ran
}

TEST(NstModule, StatisticsSnapshotNamesEveryCounter)
{
    FakeNst fake;
    fake.acquireFails = true; // the sensor never gets a library reading
    NstModule m(kCatalogue);
    m.setLibraryFactoryForTest(fake.factory());
    ASSERT_TRUE(initLoaded(m, "nsmd"));
    ASSERT_TRUE(m.registerTelemetry(
        "/gpu0", "i", "Value",
        gpuMeta(m, "c6064bff-8abc-438e-9652-08b2d5e993c9")));
    // The worker tried AcquireReading, got null and counted a failure; the
    // registration stays not streamable.
    ASSERT_TRUE(waitFor([&] { return m.counters().failures == 1; }));
    EXPECT_EQ(fake.acquires, 1u);
    std::vector<uint8_t> raw;
    nv::sensor_aggregation::DbusVariantType v = 42.0;
    m.updateTelemetry("/gpu0", "i", "Value", raw, 1, 0, v);

    const auto stats = m.statistics();
    ASSERT_TRUE(stats.count("nst.updates_not_ready"));
    EXPECT_EQ(stats.at("nst.updates_not_ready"), 1u);
    EXPECT_EQ(stats.at("nst.updates"), 0u);
    EXPECT_EQ(stats.at("nst.registered"), 1u);
    EXPECT_EQ(stats.at("nst.library_registered"), 0u);
    EXPECT_EQ(stats.at("nst.failures"), 1u);
    ASSERT_TRUE(stats.count("nst.statistics_available"));
#ifdef NST_ENABLE_STATISTICS
    EXPECT_EQ(stats.at("nst.statistics_available"), 1u);
#else
    EXPECT_EQ(stats.at("nst.statistics_available"), 0u);
    for (const auto& [name, value] : stats)
    {
        EXPECT_NE(name.rfind("nst.lib.", 0), 0u) << name;
    }
#endif
    // The knob core is up once the library is: its counters are present.
    EXPECT_TRUE(m.knobCounters().has_value());
    EXPECT_EQ(stats.at("nst.knobs.received"), 0u);
    EXPECT_EQ(stats.at("nst.knobs.status.ok"), 0u);
    // contract v3 counters (C.4)
    for (const char* name :
         {"nst.updates_no_identity", "nst.first_sight_registered",
          "nst.rebinds", "nst.knobs_held", "nst.pending_flushed",
          "nst.devices_removed", "nst.accepted_before_catalogue",
          "nst.devices_described", "nst.caller_exceptions",
          "nst.registrations_refused_permanent", "nst.pending_dropped",
          // knob registration refusals by reason
          "nst.knobs_refused", "nst.knobs_refused.no_apply",
          "nst.knobs_refused.no_post", "nst.knobs_refused.no_definition",
          "nst.knobs_refused.no_catalogue", "nst.knobs_refused.schema_unknown",
          "nst.knobs_refused.identity_collision",
          "nst.knobs_refused.invalid_identity",
          "nst.knobs_refused.locator_taken", "nst.knobs_refused.busy"})
    {
        ASSERT_TRUE(stats.count(name)) << name;
        EXPECT_EQ(stats.at(name), 0u) << name;
    }
    // device read-out: readout_updates moves at the catalog load
    for (const char* name : {"nst.readout_updates", "nst.readout_callbacks",
                             "nst.readout_post_failed"})
    {
        ASSERT_TRUE(stats.count(name)) << name;
    }
    EXPECT_EQ(stats.at("nst.readout_callbacks"), 0u); // no subscriber
    EXPECT_EQ(stats.at("nst.readout_post_failed"), 0u);
    // the module-served objects are gone with their counter
    EXPECT_EQ(stats.count("nst.devices.updates"), 0u);
    // Every Counters field has an entry, all under the nst. prefix.
    EXPECT_GE(stats.size(), 40u);
    for (const auto& [name, value] : stats)
    {
        EXPECT_EQ(name.rfind("nst.", 0), 0u) << name;
    }
}

TEST_F(SendFailure, WorkerBlocksTheUserSignals)
{
    // SetUp applied the configuration on the worker: that thread blocks
    // SIGUSR1 and SIGUSR2 (a producer's flight-recorder trigger must never
    // land on it). The mask is the worker's own, not inherited: the test
    // thread, which created it, does not block them.
    EXPECT_TRUE(fake.callerBlocksUserSignals);
    sigset_t mask;
    sigemptyset(&mask);
    pthread_sigmask(SIG_BLOCK, nullptr, &mask);
    EXPECT_EQ(sigismember(&mask, SIGUSR1), 0);
    EXPECT_EQ(sigismember(&mask, SIGUSR2), 0);
}

TEST_F(SendFailure, StatisticsFollowTheCounters)
{
    push();
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches == 1; }));
    const auto stats = m.statistics();
    EXPECT_EQ(stats.at("nst.registered"), 1u);
    EXPECT_EQ(stats.at("nst.library_registered"), 1u);
    EXPECT_EQ(stats.at("nst.updates"), 1u);
    EXPECT_EQ(stats.at("nst.values_added"), 1u);
    EXPECT_EQ(stats.at("nst.dispatches"), 1u);
    EXPECT_EQ(stats.at("nst.updates_not_ready"), 0u);
#ifdef NST_ENABLE_STATISTICS
    // Sampled on the worker at the Dispatch; the fake reports zero.
    ASSERT_TRUE(stats.count("nst.lib.packets_sent"));
    EXPECT_EQ(stats.at("nst.lib.packets_sent"), 0u);
#endif
}

// ----------------------------------------------------------- send failures

TEST_F(SendFailure, FirstDispatchFailureResetsReadingsAndStopsAdding)
{
    fake.dispatchOk = false;
    push();
    ASSERT_TRUE(waitFor([&] { return m.counters().valuesDropped == 1; }));
    EXPECT_EQ(fake.dispatches, 1u);
    EXPECT_EQ(fake.adds, 1u);
    // The reading was released and acquired again: the library holds no
    // value from the failed batch.
    EXPECT_EQ(fake.releases, 1u);
    EXPECT_EQ(fake.acquires, 2u);
    EXPECT_TRUE(m.sendFailingForTest());
    EXPECT_FALSE(m.suspendedForTest());
    auto c = m.counters();
    EXPECT_EQ(c.failures, 1u);
    EXPECT_EQ(c.valuesAdded, 1u);
    EXPECT_EQ(c.dispatches, 0u);

    // While sends fail only one probe batch is open: the first value is
    // added, the next drain before its dispatch is skipped.
    std::vector<uint8_t> raw;
    nv::sensor_aggregation::DbusVariantType v = 1.0;
    m.updateTelemetry("/gpu0", "i", "Value", raw, 2, 0, v);
    ASSERT_TRUE(waitFor([&] { return fake.adds == 2; }));
    m.updateTelemetry("/gpu0", "i", "Value", raw, 3, 0, v);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(fake.adds, 2u);
    // The fallback timer dispatches the probe; it fails and is dropped.
    ASSERT_TRUE(waitFor([&] { return m.counters().valuesDropped == 2; }));
    EXPECT_EQ(fake.dispatches, 2u);
    EXPECT_EQ(fake.releases, 2u);

    // A send that works again clears the failing state.
    fake.dispatchOk = true;
    push();
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches == 1; }));
    EXPECT_FALSE(m.sendFailingForTest());
    EXPECT_EQ(m.counters().valuesDropped, 2u);
}

TEST_F(SendFailure, DispatchThrowIsAFailureToo)
{
    fake.dispatchThrows = true;
    push();
    ASSERT_TRUE(waitFor([&] { return m.counters().valuesDropped == 1; }));
    EXPECT_EQ(m.counters().failures, 1u);
    EXPECT_TRUE(m.sendFailingForTest());
    EXPECT_EQ(fake.releases, 1u);
}

TEST_F(SendFailure, TenFailuresSuspendAndArmRecovery)
{
    suspend();
    EXPECT_FALSE(m.streaming());
    EXPECT_EQ(fake.dispatches, NstModule::kMaxConsecutiveFailures);
    EXPECT_EQ(m.counters().failures, NstModule::kMaxConsecutiveFailures);
    EXPECT_EQ(m.counters().recoveries, 0u);
    // Armed at the initial delay, doubled for the next cycle.
    EXPECT_EQ(m.recoveryBackoffForTest(), 2 * NstModule::kRecoveryInitial);

    // Suspended: values are not added and nothing is dispatched.
    const auto adds = fake.adds.load();
    push();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(fake.adds, adds);
    EXPECT_EQ(fake.dispatches, NstModule::kMaxConsecutiveFailures);
}

TEST_F(SendFailure, SuspendedIsStillRunningButNotConnected)
{
    // There is no Degraded state. A module that retries by itself stays
    // Running with reason None; connected drops to false while it retries.
    using S = tal::nst::ParticipantState;
    using R = tal::nst::ParticipantReason;
    ASSERT_TRUE(waitFor([&] {
        auto p = m.nstParticipant();
        return p && p->state == S::Running && p->connected;
    }));
    EXPECT_EQ(m.nstParticipant()->reason, R::None);
    suspend();
    ASSERT_TRUE(waitFor([&] {
        auto p = m.nstParticipant();
        return p && !p->connected;
    }));
    const auto during = *m.nstParticipant();
    EXPECT_EQ(during.state, S::Running);
    EXPECT_EQ(during.reason, R::None);
    // Recovery: connected again, still Running.
    fake.dispatchOk = true;
    m.runRecoveryNowForTest();
    ASSERT_TRUE(waitFor([&] { return m.counters().recoveries == 1; }));
    ASSERT_TRUE(waitFor([&] {
        auto p = m.nstParticipant();
        return p && p->connected;
    }));
    EXPECT_EQ(m.nstParticipant()->state, S::Running);
    EXPECT_EQ(m.nstParticipant()->reason, R::None);
}

TEST_F(SendFailure, RecoverySucceedsAndSendsManifest)
{
    suspend();
    // A change still waiting for its debounce (the fixture's registration)
    // is handled now, so the round counted below is the recovery's.
    m.runManifestDebounceNowForTest();
    ASSERT_TRUE(drained(m));
    const auto manifests = m.counters().manifests;
    const auto parts = fake.manifestParts.load();
    fake.dispatchOk = true;
    m.runRecoveryNowForTest();
    ASSERT_TRUE(waitFor([&] { return m.counters().recoveries == 1; }));
    EXPECT_FALSE(m.suspendedForTest());
    EXPECT_FALSE(m.sendFailingForTest());
    EXPECT_TRUE(m.streaming());
    // One round of one part (one sensor), sent by the recovery itself.
    EXPECT_EQ(m.counters().manifests, manifests + 1);
    EXPECT_EQ(fake.manifestParts, parts + 1);
    EXPECT_EQ(fake.wholeManifests, 0u);

    push();
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches == 1; }));
    EXPECT_EQ(fake.dispatches, NstModule::kMaxConsecutiveFailures + 1);
    EXPECT_EQ(m.counters().valuesDropped, NstModule::kMaxConsecutiveFailures);
    // A successful send resets the backoff.
    EXPECT_EQ(m.recoveryBackoffForTest(), NstModule::kRecoveryInitial);
}

TEST_F(SendFailure, RecoveryWithoutSuccessDoublesTheBackoff)
{
    suspend();
    m.runRecoveryNowForTest(); // the link is still down
    ASSERT_TRUE(waitFor([&] { return m.counters().recoveries == 1; }));
    EXPECT_FALSE(m.suspendedForTest());
    for (unsigned i = 1; i <= NstModule::kMaxConsecutiveFailures; ++i)
    {
        push();
        ASSERT_TRUE(waitFor([&] {
            return m.counters().valuesDropped >=
                   NstModule::kMaxConsecutiveFailures + i;
        }));
    }
    EXPECT_TRUE(m.suspendedForTest());
    EXPECT_EQ(m.recoveryBackoffForTest(), 4 * NstModule::kRecoveryInitial);

    // Disabling cancels recovery; enabling again re-arms the module.
    m.applyConfig(false, "udp://127.0.0.1:5000");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 2; }));
    EXPECT_FALSE(m.streaming());
    m.applyConfig(true, "udp://127.0.0.1:5000");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 3; }));
    EXPECT_FALSE(m.suspendedForTest());
    EXPECT_TRUE(m.streaming());
}

// ------------------------------------------------------------- state view

TEST(NstModuleState, SnapshotFollowsTheWorker)
{
    FakeNst fake;
    NstModule m(kCatalogue);
    // Before init nothing is published.
    EXPECT_EQ(m.state(), NstModule::State{});
    EXPECT_FALSE(m.streaming());
    m.setLibraryFactoryForTest(fake.factory());
    ASSERT_TRUE(initLoaded(m, "nsmd"));
    ASSERT_TRUE(waitFor([&] { return m.state().libraryReady; }));
    auto s = m.state();
    EXPECT_FALSE(s.enabled);
    EXPECT_FALSE(s.active);
    EXPECT_EQ(s.recoveryBackoff, NstModule::kRecoveryInitial);

    m.applyConfig(true, "udp://127.0.0.1:5000");
    ASSERT_TRUE(waitFor([&] { return m.streaming(); }));
    s = m.state();
    EXPECT_TRUE(s.enabled && s.active && !s.suspended && !s.sendFailing);

    // Enabled without a destination: not active.
    m.applyConfig(true, "");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 2; }));
    s = m.state();
    EXPECT_TRUE(s.enabled);
    EXPECT_FALSE(s.active);
    EXPECT_FALSE(m.streaming());

    // Disabled with a destination: not active either.
    m.applyConfig(false, "udp://127.0.0.1:5000");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 3; }));
    s = m.state();
    EXPECT_FALSE(s.enabled);
    EXPECT_FALSE(s.active);
}

TEST(NstModuleState, LibraryCreateFailureIsCountedAndLeavesNoLibrary)
{
    NstModule m(kCatalogue);
    m.setLibraryFactoryForTest(
        [] { return ::nst::NstPtr{nullptr, [](::nst::Nst*) noexcept {}}; });
    ASSERT_TRUE(initLoaded(m, "nsmd"));
    ASSERT_TRUE(waitFor([&] { return m.counters().failures == 1; }));
    EXPECT_FALSE(m.state().libraryReady);
    EXPECT_FALSE(m.knobCounters().has_value());
    // Registrations are still kept (the catalog is loaded) but nothing
    // reaches a library: updates count as not ready.
    ASSERT_TRUE(m.registerTelemetry(
        "/gpu0", "i", "Value",
        gpuMeta(m, "c6064bff-8abc-438e-9652-08b2d5e993c9")));
    std::vector<uint8_t> raw;
    nv::sensor_aggregation::DbusVariantType v = 1.0;
    m.updateTelemetry("/gpu0", "i", "Value", raw, 1, 0, v);
    EXPECT_EQ(m.counters().updatesNotReady, 1u);
    m.unregisterTelemetry("/gpu0", "i", "Value"); // nothing to release
    m.applyConfig(true, "udp://127.0.0.1:5000");  // ignored without a library
    tal::nst::KnobMeta knob;
    knob.definition = &tal::nst::gpu::knobs::base_power_limit_oneshot;
    knob.identity = kGpu0;
    ASSERT_TRUE(m.registerKnob("/gpu0", "i", "Cap", knob,
                               [](double, tal::nst::KnobDone d) {
        d(tal::nst::KnobStatus::Ok);
    }, [](std::function<void()> j) { j(); }));
    m.unregisterKnob("/gpu0", "i", "Cap"); // no knob core: both are no-ops
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(m.counters().configApplied, 0u);

    NstModule throwing(kCatalogue);
    throwing.setLibraryFactoryForTest(
        []() -> ::nst::NstPtr { throw std::runtime_error("no transport"); });
    ASSERT_TRUE(throwing.namespaceInit("nsmd"));
    ASSERT_TRUE(waitFor([&] { return throwing.counters().failures == 1; }));
    EXPECT_FALSE(throwing.state().libraryReady);
}

TEST_F(SendFailure, SnapshotsAreConsistentWhileTheWorkerChangesThem)
{
    // A reader thread hammers every cross-thread getter while the worker
    // applies configurations, adds values, dispatches and fails. Every
    // snapshot must be internally consistent; under ThreadSanitizer this is
    // also the data-race check for the published state.
    std::atomic<bool> stop{false};
    std::atomic<unsigned> reads{0};
    std::thread reader([&] {
        while (!stop)
        {
            const auto s = m.state();
            EXPECT_TRUE(!s.active || (s.libraryReady && s.enabled));
            EXPECT_TRUE(!s.suspended || s.libraryReady);
            EXPECT_GE(s.recoveryBackoff, NstModule::kRecoveryInitial);
            EXPECT_GE(m.statistics().size(), 26u);
            EXPECT_TRUE(m.knobCounters().has_value());
            const auto c = m.counters();
            EXPECT_LE(c.dispatches, c.valuesAdded + 1);
            ++reads;
        }
    });
    StopJoin joiner{stop, reader};
    for (int i = 0; i < 60; ++i)
    {
        m.applyConfig(i % 2 == 0, "udp://127.0.0.1:5000");
        fake.dispatchOk = i % 5 != 0;
        push(static_cast<double>(i));
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    stop = true;
    reader.join();
    EXPECT_GT(reads.load(), 0u);
    // Back to a known state: enabled and sending.
    fake.dispatchOk = true;
    m.applyConfig(true, "udp://127.0.0.1:5000");
    ASSERT_TRUE(waitFor([&] { return m.streaming(); }));
}

TEST(NstModuleState, KnobCountersAreReadableDuringStartup)
{
    // The knob core handle is handed over under the module lock: a reader
    // polling knobCounters() across the worker's start sees nullopt, then a
    // value, never a torn handle.
    FakeNst fake;
    NstModule m(kCatalogue);
    m.setLibraryFactoryForTest(fake.factory());
    std::atomic<bool> stop{false};
    std::atomic<unsigned> seen{0};
    std::thread reader([&] {
        while (!stop)
        {
            if (m.knobCounters())
            {
                ++seen;
            }
        }
    });
    StopJoin joiner{stop, reader};
    ASSERT_TRUE(initLoaded(m, "nsmd"));
    ASSERT_TRUE(waitFor([&] { return seen.load() > 0; }));
}

// ------------------------------------------------------------ configuration

TEST(NstModuleConfig, EndpointFormIsNumericUdpOnly)
{
    EXPECT_TRUE(NstModule::isNumericUdpEndpoint("udp://172.31.13.1:5000"));
    EXPECT_TRUE(NstModule::isNumericUdpEndpoint("udp://1.2.3.4:1"));
    EXPECT_TRUE(NstModule::isNumericUdpEndpoint("udp://1.2.3.4:65535"));
    EXPECT_FALSE(NstModule::isNumericUdpEndpoint(""));
    EXPECT_FALSE(NstModule::isNumericUdpEndpoint("udp"));
    EXPECT_FALSE(NstModule::isNumericUdpEndpoint("udp://"));
    EXPECT_FALSE(NstModule::isNumericUdpEndpoint("udp://1.2.3.4"));
    EXPECT_FALSE(NstModule::isNumericUdpEndpoint("udp://1.2.3.4:"));
    EXPECT_FALSE(NstModule::isNumericUdpEndpoint("udp://:5000"));
    EXPECT_FALSE(NstModule::isNumericUdpEndpoint("udp://1.2.3.4:0"));
    EXPECT_FALSE(NstModule::isNumericUdpEndpoint("udp://1.2.3.4:65536"));
    EXPECT_FALSE(NstModule::isNumericUdpEndpoint("udp://1.2.3.4:50a"));
    EXPECT_FALSE(NstModule::isNumericUdpEndpoint("udp://gateway:5000"));
    EXPECT_FALSE(NstModule::isNumericUdpEndpoint("tcp://1.2.3.4:5000"));
    EXPECT_FALSE(NstModule::isNumericUdpEndpoint("quic://1.2.3.4:5000"));
}

TEST(NstModuleConfig, SensorIdConversionsAreChecked)
{
    EXPECT_EQ(NstModule::sensorIdFor(0xFFFFFFFFu, 0xFFFFu),
              std::numeric_limits<uint32_t>::max());
    EXPECT_EQ(NstModule::wireSensorId(NstModule::kWireMaxSensorId),
              static_cast<int32_t>(NstModule::kWireMaxSensorId));
    EXPECT_THROW(NstModule::wireSensorId(NstModule::kWireMaxSensorId + 1),
                 std::out_of_range);
}

TEST(NstModuleConfig, BeforeInitEverythingIsInert)
{
    NstModule m(kCatalogue);
    EXPECT_TRUE(m.getAllMrds("any").empty());    // not an MRD module
    EXPECT_TRUE(m.getMrdNamespaces().empty());
    EXPECT_FALSE(m.statistics().empty());        // counters, no knob core
    EXPECT_EQ(m.statistics().count("nst.knobs.received"), 0u);
    m.applyConfig(true, "udp://127.0.0.1:5000"); // no worker: ignored
    m.unregisterTelemetry("/none", "i", "P");    // unknown key: no-op
    m.unregisterKnob("/none", "i", "P");
    m.runRecoveryNowForTest();
    m.postForTest([] {});
    EXPECT_EQ(m.counters().configApplied, 0u);
    EXPECT_EQ(m.size(), 0u);
}

TEST_F(SendFailure, InvalidEndpointIsRejectedAndCounted)
{
    m.applyConfig(true, "udp://gateway.local:5000");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 2; }));
    EXPECT_EQ(m.counters().failures, 1u);
    // A second one within the log rate limit is counted but not logged.
    m.applyConfig(true, "udp://gateway.local:5001");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 3; }));
    EXPECT_EQ(m.counters().failures, 2u);
    EXPECT_FALSE(m.streaming()); // the endpoint was cleared, not kept
    // Quiesced the library: ACTIVE false, no new ENDPOINT_URL.
    const auto urls = fake.configValues(::nst::ConfigKey::ENDPOINT_URL);
    ASSERT_EQ(urls.size(), 1u);
    EXPECT_EQ(std::get<std::string>(urls[0]), "udp://127.0.0.1:5000");
}

TEST_F(SendFailure, EndpointChangeRepointsAndAnnouncesAgain)
{
    // A change still waiting for its debounce (the fixture's registration)
    // is handled now, so the rounds counted below are the configuration's.
    m.runManifestDebounceNowForTest();
    ASSERT_TRUE(drained(m));
    const auto manifests = m.counters().manifests;
    // The same configuration again: counted, nothing re-armed or announced.
    m.applyConfig(true, "udp://127.0.0.1:5000");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 2; }));
    EXPECT_EQ(m.counters().manifests, manifests);
    EXPECT_EQ(fake.configValues(::nst::ConfigKey::ENDPOINT_URL).size(), 1u);
    m.applyConfig(true, "udp://127.0.0.1:5001");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 3; }));
    EXPECT_TRUE(m.streaming());
    // The new listener gets the manifest at once: a round of one part.
    EXPECT_EQ(m.counters().manifests, manifests + 1);
    const auto urls = fake.configValues(::nst::ConfigKey::ENDPOINT_URL);
    ASSERT_EQ(urls.size(), 2u);
    EXPECT_EQ(std::get<std::string>(urls[1]), "udp://127.0.0.1:5001");
    // Transport parameters are re-applied after the re-point (libnst
    // resets the packet size on an endpoint change).
    EXPECT_EQ(fake.configValues(::nst::ConfigKey::TRANSPORT_PACKET_SIZE).size(),
              2u);
    const auto active = fake.configValues(::nst::ConfigKey::ACTIVE);
    ASSERT_GE(active.size(), 3u);
    EXPECT_FALSE(std::get<bool>(active[active.size() - 2]));
    EXPECT_TRUE(std::get<bool>(active.back()));
}

TEST_F(SendFailure, DisableFlushesThePendingBatch)
{
    // A value without a batch end sits in the library until the fallback
    // timer; disabling first flushes it (one Dispatch, either way).
    std::vector<uint8_t> raw;
    nv::sensor_aggregation::DbusVariantType v = 7.0;
    m.updateTelemetry("/gpu0", "i", "Value", raw, 1, 0, v);
    ASSERT_TRUE(waitFor([&] { return fake.adds == 1; }));
    m.applyConfig(false, "udp://127.0.0.1:5000");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 2; }));
    EXPECT_FALSE(m.streaming());
    ASSERT_TRUE(waitFor([&] { return fake.dispatches == 1; }));
    // Nothing is added while disabled, and the fallback dispatch timer
    // armed by the earlier value finds nothing to send.
    push();
    std::this_thread::sleep_for(NstModule::kDispatchFallback +
                                std::chrono::milliseconds(100));
    EXPECT_EQ(fake.adds, 1u);
    EXPECT_EQ(fake.dispatches, 1u);
    // An endpoint change while disabled has nothing to flush.
    m.applyConfig(false, "udp://127.0.0.1:5001");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 3; }));
    EXPECT_EQ(fake.dispatches, 1u);
    EXPECT_EQ(m.counters().failures, 0u);
}

TEST_F(SendFailure, RefusedFlushIsCountedOnceWhenABatchWasPending)
{
    std::vector<uint8_t> raw;
    nv::sensor_aggregation::DbusVariantType v = 7.0;
    m.updateTelemetry("/gpu0", "i", "Value", raw, 1, 0, v);
    ASSERT_TRUE(waitFor([&] { return fake.adds == 1; }));
    fake.dispatchOk = false;
    m.applyConfig(false, "udp://127.0.0.1:5000");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 2; }));
    EXPECT_EQ(m.counters().failures, 1u);
    // The refused batch is dropped from the library (reading released and
    // acquired again) so a later re-enable cannot send it.
    EXPECT_EQ(fake.releases, 1u);
    EXPECT_EQ(fake.acquires, 2u);
    EXPECT_EQ(m.counters().valuesDropped, 1u);
    // A flush with nothing pending is not a failure.
    m.applyConfig(true, "udp://127.0.0.1:5000");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 3; }));
    m.applyConfig(false, "udp://127.0.0.1:5000");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 4; }));
    EXPECT_EQ(m.counters().failures, 1u);
}

// --------------------------------------------------------------- settings

struct WithSettings : public ::testing::Test
{
    FakeNst fake;
    FakeSettings settings;
    std::unique_ptr<NstModule> m;

    void start(Properties props, std::string error = {})
    {
        settings.set(std::move(props), std::move(error));
        m = std::make_unique<NstModule>(kCatalogue, settings.source());
        m->setLibraryFactoryForTest(fake.factory());
        ASSERT_TRUE(m->namespaceInit("nsmd"));
    }
    /** Enabled, UDP to address:port, the other properties at their
     *  interface defaults (what GetAll returns on a configured HMC). */
    static Properties enabledAt(const std::string& address,
                                uint16_t port = 5000)
    {
        Properties p;
        p["Enabled"] = true;
        p["Address"] = address;
        p["Port"] = port;
        p["Transport"] = std::string(tal::nst_settings::kTransportUdp);
        p["ActuationEnabled"] = false;
        return p;
    }
};

TEST_F(WithSettings, AreReadOnceTheLibraryIsUpAndApplied)
{
    start(enabledAt("127.0.0.1"));
    ASSERT_TRUE(waitFor([&] { return m->streaming(); }));
    EXPECT_EQ(settings.attaches, 1u);
    EXPECT_EQ(settings.reads, 1u);
    EXPECT_EQ(settings.replies, 1u);
    EXPECT_EQ(m->counters().configApplied, 1u);
    EXPECT_EQ(m->counters().failures, 0u);
    m.reset(); // teardown detaches the source on the worker
    EXPECT_EQ(settings.detaches, 1u);
}

TEST_F(WithSettings, ChangeNotificationTriggersANewRead)
{
    start(enabledAt("127.0.0.1"));
    ASSERT_TRUE(waitFor([&] { return m->streaming(); }));
    Properties off = enabledAt("127.0.0.1");
    off["Enabled"] = false;
    settings.set(off);
    settings.change();
    ASSERT_TRUE(waitFor([&] { return m->counters().configApplied == 2; }));
    EXPECT_EQ(settings.reads, 2u);
    EXPECT_FALSE(m->streaming());
    EXPECT_FALSE(m->state().enabled);
}

TEST_F(WithSettings, ANewReadReplacesOneInFlight)
{
    settings.holdReplies = true;
    start(enabledAt("127.0.0.1"));
    ASSERT_TRUE(waitFor([&] { return settings.reads == 1; }));
    settings.change();
    ASSERT_TRUE(waitFor([&] { return settings.reads == 2; }));
    settings.change();
    ASSERT_TRUE(waitFor([&] { return settings.reads == 3; }));
    EXPECT_EQ(m->counters().configApplied, 0u);
    settings.release();
    ASSERT_TRUE(waitFor([&] { return m->counters().configApplied == 1; }));
    EXPECT_EQ(settings.replies, 1u); // the two superseded reads never reply
    EXPECT_TRUE(m->streaming());
}

TEST_F(WithSettings, ErrorReplyCountsAndKeepsTheConfiguration)
{
    start({}, "GetAll failed: org.freedesktop.DBus.Error.ServiceUnknown");
    ASSERT_TRUE(waitFor([&] { return m->counters().failures == 1; }));
    EXPECT_EQ(m->counters().configApplied, 0u);
    EXPECT_FALSE(m->state().enabled);
    // The daemon-side seam still works meanwhile.
    m->applyConfig(true, "udp://127.0.0.1:5000");
    ASSERT_TRUE(waitFor([&] { return m->streaming(); }));
}

TEST_F(WithSettings, ReadFailureCountsAsASettingsFailure)
{
    settings.throwOnRead = true;
    start(enabledAt("127.0.0.1"));
    ASSERT_TRUE(waitFor([&] { return m->counters().failures == 1; }));
    EXPECT_EQ(settings.replies, 0u);
    EXPECT_FALSE(m->streaming());
}

TEST_F(WithSettings, UnavailableBusLeavesTheModuleWithoutSettings)
{
    settings.throwOnAttach = true;
    start(enabledAt("127.0.0.1"));
    ASSERT_TRUE(waitFor([&] { return m->state().libraryReady; }));
    EXPECT_EQ(settings.attaches, 1u);
    EXPECT_EQ(settings.detaches, 1u);
    EXPECT_EQ(settings.reads, 0u);
    EXPECT_EQ(m->counters().failures, 0u);
    m->applyConfig(true, "udp://127.0.0.1:5000");
    ASSERT_TRUE(waitFor([&] { return m->streaming(); }));
    m.reset();
    EXPECT_EQ(settings.detaches, 1u); // nothing attached: not detached again
}

TEST_F(WithSettings, MissingOrMistypedPropertiesFallBackToDefaults)
{
    Properties odd;
    odd["Enabled"] = std::string("yes"); // wrong type
    odd["Address"] = true;               // wrong type
    odd["Unknown"] = uint16_t{7};        // unknown name
    start(odd);
    ASSERT_TRUE(waitFor([&] { return m->counters().configApplied == 1; }));
    EXPECT_FALSE(m->state().enabled);
    EXPECT_FALSE(m->state().active);
    EXPECT_EQ(m->counters().failures, 0u);
}

TEST_F(WithSettings, TypedEndpointReachesTheLibraryAsAUdpUri)
{
    start(enabledAt("172.31.13.241", 10001));
    ASSERT_TRUE(waitFor([&] { return m->streaming(); }));
    const auto urls = fake.configValues(::nst::ConfigKey::ENDPOINT_URL);
    ASSERT_EQ(urls.size(), 1u);
    EXPECT_EQ(std::get<std::string>(urls[0]), "udp://172.31.13.241:10001");
    EXPECT_TRUE(
        fake.configValues(::nst::ConfigKey::ACTUATION_ENDPOINT_URL).empty());
}

TEST_F(WithSettings, ATransportTheProducerCannotUseStreamsNothing)
{
    Properties p = enabledAt("172.31.13.241");
    p["Transport"] =
        std::string("com.nvidia.Telemetry.Nst.Transport.QUICStream");
    start(p);
    ASSERT_TRUE(waitFor([&] { return m->counters().configApplied == 1; }));
    EXPECT_EQ(m->counters().failures, 1u); // counted as a Config failure
    EXPECT_TRUE(m->state().enabled);
    EXPECT_FALSE(m->state().active);
    EXPECT_FALSE(m->streaming());
    EXPECT_TRUE(fake.configValues(::nst::ConfigKey::ENDPOINT_URL).empty());
    // Back to UDP on a change notification: streams.
    p["Transport"] = std::string(tal::nst_settings::kTransportUdp);
    settings.set(p);
    settings.change();
    ASSERT_TRUE(waitFor([&] { return m->streaming(); }));
    EXPECT_EQ(m->counters().failures, 1u);
}

TEST_F(WithSettings, RepeatedUnusableTransportCountsOneFailure)
{
    // The same unusable configuration re-read (change notification, retry)
    // is one failure, not one per read; another reason counts again.
    Properties p = enabledAt("172.31.13.241");
    p["Transport"] =
        std::string("com.nvidia.Telemetry.Nst.Transport.QUICStream");
    start(p);
    ASSERT_TRUE(waitFor([&] { return m->counters().configApplied == 1; }));
    EXPECT_EQ(m->counters().failures, 1u);
    settings.change();
    ASSERT_TRUE(waitFor([&] { return m->counters().configApplied == 2; }));
    EXPECT_EQ(settings.replies, 2u);
    EXPECT_EQ(m->counters().failures, 1u);
    p["Transport"] = std::string(tal::nst_settings::kTransportUdp);
    p["Port"] = uint16_t{0};
    settings.set(p);
    settings.change();
    ASSERT_TRUE(waitFor([&] { return m->counters().configApplied == 3; }));
    EXPECT_EQ(m->counters().failures, 2u);
    EXPECT_FALSE(m->streaming());
}

// ---- participant read-out (com.nvidia.Telemetry.Nst.Participant): the
// module reports its lifecycle in the PDI's three states, a Reason and
// Connected; the settings object is the only way to change it.

// The read-out's DeviceUUIDv8 is the text of the 16 wire bytes of the
// DeviceURN (libnst rel/0.4.x e8479dd6 layout). Fixed values, so a change of
// the packing or of the text form shows here; the wire-schema guard checks
// the same layout against the real library.
TEST(NstModule, UrnTextIsTheWireBytesOfTheUuidv8)
{
    EXPECT_EQ(NstModule::urnUuidString(1, 0x18a625ba4c08b34dULL),
              "47160000-0100-8000-8dcd-2230e9969862");
    EXPECT_EQ(NstModule::urnUuidString(2, 1),
              "47160000-0200-8000-8100-000000000000");
    // device id bit 6 is the first bit above the variant
    EXPECT_EQ(NstModule::urnUuidString(4, 0x40),
              "47160000-0400-8000-8001-000000000000");
    // a schema id above 20 bits and a device id that uses all 62 bits
    EXPECT_EQ(NstModule::urnUuidString(0x0ABCDEF1, 0x3FFFFFFFFFFFFFFFULL),
              "47160000-f1de-8cab-bfff-ffffffffffff");
    // bits above the 62-bit device id are not part of the identity
    EXPECT_EQ(NstModule::urnUuidString(2, 0xC000000000000001ULL),
              NstModule::urnUuidString(2, 1));
}

TEST(NstParticipant, ReadoutBeforeInitIsStoppedLibraryNotReady)
{
    NstModule m(kCatalogue);
    // Before namespaceInit the read-out is the published default: Stopped,
    // LibraryNotReady (the object exists from daemon start).
    const auto p = m.nstParticipant();
    ASSERT_TRUE(p.has_value());
    EXPECT_EQ(p->state, tal::nst::ParticipantState::Stopped);
    EXPECT_EQ(p->reason, tal::nst::ParticipantReason::LibraryNotReady);
    EXPECT_FALSE(p->connected);
}

TEST_F(WithSettings, ParticipantIsRunningWhenStreamingAndStoppedWhenDisabled)
{
    using S = tal::nst::ParticipantState;
    using R = tal::nst::ParticipantReason;
    start(enabledAt("127.0.0.1"));
    ASSERT_TRUE(waitFor([&] {
        auto p = m->nstParticipant();
        return p && p->state == S::Running;
    }));
    auto p = *m->nstParticipant();
    EXPECT_EQ(p.reason, R::None);
    EXPECT_TRUE(p.connected);

    // The settings change to Enabled false: the module re-reads them on
    // the worker and the read-out becomes Stopped/Disabled.
    Properties off = enabledAt("127.0.0.1");
    off["Enabled"] = false;
    settings.set(off);
    settings.change();
    ASSERT_TRUE(waitFor([&] {
        auto q = m->nstParticipant();
        return q && q->state == S::Stopped;
    }));
    p = *m->nstParticipant();
    EXPECT_EQ(p.reason, R::Disabled);
    EXPECT_FALSE(p.connected);
    EXPECT_EQ(settings.reads, 2u);
}

TEST_F(WithSettings,
       ParticipantIsFailedOnAnUnusableTransportUntilTheSettingsChange)
{
    using S = tal::nst::ParticipantState;
    using R = tal::nst::ParticipantReason;
    Properties p = enabledAt("127.0.0.1");
    p["Transport"] =
        std::string("com.nvidia.Telemetry.Nst.Transport.QUICStream");
    start(p);
    ASSERT_TRUE(waitFor([&] {
        auto q = m->nstParticipant();
        return q && q->state == S::Failed;
    }));
    const auto readout = *m->nstParticipant();
    // The Reason is the enumeration a reader maps without parsing text.
    EXPECT_EQ(readout.reason, R::TransportNotAllowed);
    EXPECT_FALSE(readout.connected);
    // The way out of Failed is the settings object: once it changes (the
    // PropertiesChanged path), the read-out leaves Failed (Stopped here:
    // Enabled false).
    Properties off = enabledAt("127.0.0.1");
    off["Enabled"] = false;
    settings.set(off);
    settings.change();
    ASSERT_TRUE(waitFor([&] {
        auto q = m->nstParticipant();
        return q && q->state == S::Stopped;
    }));
    EXPECT_EQ(m->nstParticipant()->reason, R::Disabled);
}

TEST_F(WithSettings, ParticipantIsFailedWithInvalidConfigurationOnPortZero)
{
    // A malformed destination that is not the transport: the other Failed
    // reason.
    using S = tal::nst::ParticipantState;
    using R = tal::nst::ParticipantReason;
    start(enabledAt("127.0.0.1", 0));
    ASSERT_TRUE(waitFor([&] {
        auto q = m->nstParticipant();
        return q && q->state == S::Failed;
    }));
    EXPECT_EQ(m->nstParticipant()->reason, R::InvalidConfiguration);
    EXPECT_FALSE(m->nstParticipant()->connected);
}

TEST_F(WithSettings, ParticipantChangesReachTheSubscriberThroughThePost)
{
    using S = tal::nst::ParticipantState;
    // The module keeps posting changes while it tears down (the fixture
    // outlives this body), so the subscriber's state lives on the heap and
    // is held by the callbacks, not on this frame.
    struct Seen
    {
        std::mutex mu;
        std::vector<tal::nst::ParticipantReadout> readouts;
        std::atomic<unsigned> posted{0};
    };
    auto seen = std::make_shared<Seen>();
    start(enabledAt("127.0.0.1"));
    m->onNstParticipantChanged([seen](const tal::nst::ParticipantReadout& r) {
        std::lock_guard<std::mutex> lock(seen->mu);
        seen->readouts.push_back(r);
    }, [seen](std::function<void()> job) {
        ++seen->posted;
        job(); // inline: the test has no loop of its own
    });
    ASSERT_TRUE(waitFor([&] {
        std::lock_guard<std::mutex> lock(seen->mu);
        return !seen->readouts.empty() &&
               seen->readouts.back().state == S::Running;
    }));
    EXPECT_GE(seen->posted.load(), 1u);
    // one callback per change: no two consecutive read-outs are equal
    std::lock_guard<std::mutex> lock(seen->mu);
    for (size_t i = 1; i < seen->readouts.size(); ++i)
    {
        EXPECT_NE(seen->readouts[i], seen->readouts[i - 1])
            << "duplicate delivery at " << i;
    }
}

// ---- participant read-out, row by row. A producer loop stands in for the
// daemon: the module's post queues the job on whatever thread calls it,
// the test thread drains the queue, so every callback is observed where a
// daemon would observe it.

namespace
{

struct ParticipantLoop
{
    std::mutex mu;
    std::deque<std::function<void()>> jobs;
    std::vector<tal::nst::ParticipantReadout> seen;
    std::vector<std::thread::id> postedFrom; // the thread of every post
    std::vector<std::thread::id> calledOn;   // the thread of every callback

    size_t queued()
    {
        std::lock_guard<std::mutex> lock(mu);
        return jobs.size();
    }
    /** Test thread: run every queued job here, as a loop would. */
    size_t drain()
    {
        std::deque<std::function<void()>> batch;
        {
            std::lock_guard<std::mutex> lock(mu);
            batch.swap(jobs);
        }
        for (auto& job : batch)
        {
            job();
        }
        return batch.size();
    }
    std::vector<tal::nst::ParticipantReadout> readouts()
    {
        std::lock_guard<std::mutex> lock(mu);
        return seen;
    }
    std::optional<tal::nst::ParticipantReadout> last()
    {
        std::lock_guard<std::mutex> lock(mu);
        if (seen.empty())
        {
            return std::nullopt;
        }
        return seen.back();
    }
};

/** Subscribe `m` to `loop`; `probe` runs inside every post (worker side).
 *  The callbacks hold the loop weakly: a posted job captures the callback,
 *  the loop queues the job, so a strong capture would make every job left
 *  undrained at the end of a test a reference cycle (seen by the leak
 *  sanitizer as the queued jobs and their read-outs). */
static void subscribe(NstModule& m,
                      const std::shared_ptr<ParticipantLoop>& loop,
                      std::function<void()> probe = {})
{
    std::weak_ptr<ParticipantLoop> weak = loop;
    m.onNstParticipantChanged([weak](const tal::nst::ParticipantReadout& r) {
        auto loop = weak.lock();
        if (!loop)
        {
            return;
        }
        std::lock_guard<std::mutex> lock(loop->mu);
        loop->seen.push_back(r);
        loop->calledOn.push_back(std::this_thread::get_id());
    }, [weak, probe](std::function<void()> job) {
        if (probe)
        {
            probe();
        }
        auto loop = weak.lock();
        if (!loop)
        {
            return;
        }
        std::lock_guard<std::mutex> lock(loop->mu);
        loop->postedFrom.push_back(std::this_thread::get_id());
        loop->jobs.push_back(std::move(job));
    });
}

/** Drain until the last delivered read-out satisfies `pred`. */
template <typename Pred>
static bool drainUntil(ParticipantLoop& loop, Pred pred)
{
    return waitFor([&] {
        loop.drain();
        auto r = loop.last();
        return r && pred(*r);
    });
}

} // namespace

TEST(NstParticipantRows, MissingCatalogueIsStoppedLibraryNotReady)
{
    using S = tal::nst::ParticipantState;
    using R = tal::nst::ParticipantReason;
    NstModule m("fixtures/does-not-exist.json");
    ASSERT_TRUE(m.namespaceInit("nsmd"));
    ASSERT_TRUE(waitFor([&] {
        return m.catalogueState() == NstModule::CatalogueState::Missing;
    }));
    // No library without a catalogue: the row from daemon start stays.
    const auto p = *m.nstParticipant();
    EXPECT_EQ(p.state, S::Stopped);
    EXPECT_EQ(p.reason, R::LibraryNotReady);
    EXPECT_FALSE(p.connected);
}

TEST(NstParticipantRows, LibraryCreateFailureIsFailedLibraryLost)
{
    using S = tal::nst::ParticipantState;
    using R = tal::nst::ParticipantReason;
    NstModule m(kCatalogue);
    m.setLibraryFactoryForTest(
        []() -> ::nst::NstPtr { throw std::runtime_error("no transport"); });
    ASSERT_TRUE(m.namespaceInit("nsmd"));
    ASSERT_TRUE(waitFor([&] {
        auto p = m.nstParticipant();
        return p && p->state == S::Failed;
    }));
    const auto p = *m.nstParticipant();
    EXPECT_EQ(p.reason, R::LibraryLost);
    EXPECT_FALSE(p.connected);
    // A null instance is the same row.
    NstModule nul(kCatalogue);
    nul.setLibraryFactoryForTest(
        [] { return ::nst::NstPtr{nullptr, [](::nst::Nst*) noexcept {}}; });
    ASSERT_TRUE(nul.namespaceInit("nsmd"));
    ASSERT_TRUE(waitFor([&] {
        auto q = nul.nstParticipant();
        return q && q->state == S::Failed;
    }));
    EXPECT_EQ(nul.nstParticipant()->reason, R::LibraryLost);
    EXPECT_FALSE(nul.nstParticipant()->connected);
}

TEST_F(WithSettings, LibraryReleasedAtTeardownIsDeliveredAsLibraryLost)
{
    using S = tal::nst::ParticipantState;
    using R = tal::nst::ParticipantReason;
    auto loop = std::make_shared<ParticipantLoop>();
    start(enabledAt("127.0.0.1"));
    subscribe(*m, loop);
    ASSERT_TRUE(drainUntil(*loop, [](const tal::nst::ParticipantReadout& r) {
        return r.state == S::Running;
    }));
    const auto before = loop->readouts().size();
    // The worker ends and releases the library: the last read-out it
    // hands to the loop says so, as one more delivery.
    m.reset();
    loop->drain();
    const auto last = loop->last();
    ASSERT_TRUE(last.has_value());
    EXPECT_EQ(last->state, S::Failed);
    EXPECT_EQ(last->reason, R::LibraryLost);
    EXPECT_FALSE(last->connected);
    EXPECT_GT(loop->readouts().size(), before);
}

TEST_F(WithSettings, SettingsNotReadIsStoppedWhileTheReplyIsOutstanding)
{
    using S = tal::nst::ParticipantState;
    using R = tal::nst::ParticipantReason;
    settings.holdReplies = true;
    start(enabledAt("127.0.0.1"));
    ASSERT_TRUE(waitFor([&] {
        auto p = m->nstParticipant();
        return p && p->reason == R::SettingsNotRead;
    }));
    auto p = *m->nstParticipant();
    EXPECT_EQ(p.state, S::Stopped);
    EXPECT_FALSE(p.connected);
    // the reply arrives: Running
    settings.holdReplies = false;
    settings.release();
    ASSERT_TRUE(waitFor([&] {
        auto q = m->nstParticipant();
        return q && q->state == S::Running;
    }));
    EXPECT_EQ(m->nstParticipant()->reason, R::None);
}

TEST_F(WithSettings, SettingsReadErrorIsStoppedSettingsNotReadAndRetried)
{
    using S = tal::nst::ParticipantState;
    using R = tal::nst::ParticipantReason;
    start(enabledAt("127.0.0.1"), "GetAll failed: no reply");
    ASSERT_TRUE(waitFor([&] {
        auto p = m->nstParticipant();
        return p && p->reason == R::SettingsNotRead;
    }));
    const auto p = *m->nstParticipant();
    EXPECT_EQ(p.state, S::Stopped);
    EXPECT_FALSE(p.connected);
    // a good reply on the next read leaves the row
    settings.set(enabledAt("127.0.0.1"));
    settings.change();
    ASSERT_TRUE(waitFor([&] {
        auto q = m->nstParticipant();
        return q && q->state == S::Running;
    }));
    EXPECT_EQ(m->nstParticipant()->reason, R::None);
}

TEST_F(WithSettings, DisabledIsStoppedWithTheReason)
{
    using S = tal::nst::ParticipantState;
    using R = tal::nst::ParticipantReason;
    Properties off = enabledAt("127.0.0.1");
    off["Enabled"] = false;
    start(off);
    ASSERT_TRUE(waitFor([&] {
        auto p = m->nstParticipant();
        return p && p->reason == R::Disabled;
    }));
    const auto p = *m->nstParticipant();
    EXPECT_EQ(p.state, S::Stopped);
    EXPECT_FALSE(p.connected);
}

TEST_F(WithSettings, EnabledWithoutADestinationIsFailedInvalidConfiguration)
{
    using S = tal::nst::ParticipantState;
    using R = tal::nst::ParticipantReason;
    start(enabledAt(""));
    ASSERT_TRUE(waitFor([&] {
        auto p = m->nstParticipant();
        return p && p->state == S::Failed;
    }));
    const auto p = *m->nstParticipant();
    EXPECT_EQ(p.reason, R::InvalidConfiguration);
    EXPECT_FALSE(p.connected);
}

TEST_F(WithSettings, LibraryRejectingTheConfigurationIsFailedUntilItTakes)
{
    // The library rejects the endpoint on the first apply: the destination
    // never reached the library and the row is Failed/InvalidConfiguration
    // (the settings do carry a destination; the library refused it).
    using S = tal::nst::ParticipantState;
    using R = tal::nst::ParticipantReason;
    fake.setConfigThrowsOnKey =
        static_cast<int>(::nst::ConfigKey::ENDPOINT_URL);
    start(enabledAt("127.0.0.1"));
    ASSERT_TRUE(waitFor([&] {
        auto p = m->nstParticipant();
        return p && p->state == S::Failed;
    }));
    const auto p = *m->nstParticipant();
    EXPECT_EQ(p.reason, R::InvalidConfiguration);
    EXPECT_FALSE(p.connected);
    // The next settings read tries the library again; once it takes,
    // Running.
    fake.setConfigThrowsOnKey = -1;
    settings.change();
    ASSERT_TRUE(waitFor([&] {
        auto q = m->nstParticipant();
        return q && q->state == S::Running;
    }));
    EXPECT_TRUE(m->nstParticipant()->connected);
}

TEST_F(SendFailure, RunningConnectedWhileSendsSucceed)
{
    using S = tal::nst::ParticipantState;
    using R = tal::nst::ParticipantReason;
    ASSERT_TRUE(waitFor([&] {
        auto p = m.nstParticipant();
        return p && p->state == S::Running;
    }));
    const auto p = *m.nstParticipant();
    EXPECT_EQ(p.reason, R::None);
    EXPECT_TRUE(p.connected);
}

TEST_F(SendFailure, SendFailingIsRunningNotConnected)
{
    using S = tal::nst::ParticipantState;
    using R = tal::nst::ParticipantReason;
    ASSERT_TRUE(waitFor([&] {
        auto p = m.nstParticipant();
        return p && p->connected;
    }));
    fake.dispatchOk = false;
    push();
    ASSERT_TRUE(waitFor([&] {
        auto p = m.nstParticipant();
        return p && !p->connected;
    }));
    const auto p = *m.nstParticipant();
    EXPECT_EQ(p.state, S::Running);
    EXPECT_EQ(p.reason, R::None);
    // a send that works again: connected, still Running
    fake.dispatchOk = true;
    push();
    ASSERT_TRUE(waitFor([&] {
        auto q = m.nstParticipant();
        return q && q->connected;
    }));
    EXPECT_EQ(m.nstParticipant()->state, S::Running);
    EXPECT_EQ(m.nstParticipant()->reason, R::None);
}

TEST_F(SendFailure, SuspendedIsRunningNotConnected)
{
    using S = tal::nst::ParticipantState;
    using R = tal::nst::ParticipantReason;
    suspend();
    ASSERT_TRUE(waitFor([&] {
        auto p = m.nstParticipant();
        return p && !p->connected;
    }));
    const auto p = *m.nstParticipant();
    EXPECT_EQ(p.state, S::Running);
    EXPECT_EQ(p.reason, R::None);
    // The module retries by itself: the recovery timer is armed at the
    // initial delay, doubled for the next cycle.
    EXPECT_EQ(m.recoveryBackoffForTest(), 2 * NstModule::kRecoveryInitial);
}

TEST_F(WithSettings, EachVisibleChangeIsDeliveredOnceAndNothingElse)
{
    using S = tal::nst::ParticipantState;
    auto loop = std::make_shared<ParticipantLoop>();
    start(enabledAt("127.0.0.1"));
    subscribe(*m, loop);
    ASSERT_TRUE(drainUntil(*loop, [](const tal::nst::ParticipantReadout& r) {
        return r.state == S::Running && r.connected;
    }));
    const auto base = loop->readouts().size();
    // A settings read that applies unchanged settings: a recomputation,
    // nothing visible moves, nothing is delivered.
    const auto applied = m->counters().configApplied;
    settings.change();
    ASSERT_TRUE(waitFor([&] { return m->counters().configApplied > applied; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(loop->drain(), 0u);
    EXPECT_EQ(loop->readouts().size(), base);
    // Two visible changes: disabled, then enabled again. One delivery
    // each, no equal neighbours.
    Properties off = enabledAt("127.0.0.1");
    off["Enabled"] = false;
    settings.set(off);
    settings.change();
    ASSERT_TRUE(drainUntil(*loop, [](const tal::nst::ParticipantReadout& r) {
        return r.state == S::Stopped;
    }));
    settings.set(enabledAt("127.0.0.1"));
    settings.change();
    ASSERT_TRUE(drainUntil(*loop, [&](const tal::nst::ParticipantReadout& r) {
        return r.state == S::Running && r.connected;
    }));
    const auto seen = loop->readouts();
    EXPECT_GE(seen.size(), base + 2);
    for (size_t i = 1; i < seen.size(); ++i)
    {
        EXPECT_NE(seen[i], seen[i - 1]) << "duplicate delivery at " << i;
    }
}

TEST_F(WithSettings, SubscriptionReplaysTheCurrentReadoutOnce)
{
    using S = tal::nst::ParticipantState;
    start(enabledAt("127.0.0.1"));
    ASSERT_TRUE(waitFor([&] {
        auto p = m->nstParticipant();
        return p && p->state == S::Running;
    }));
    const auto current = *m->nstParticipant();
    auto loop = std::make_shared<ParticipantLoop>();
    subscribe(*m, loop);
    ASSERT_TRUE(waitFor([&] { return loop->queued() >= 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(loop->drain(), 1u);
    ASSERT_EQ(loop->readouts().size(), 1u);
    EXPECT_EQ(loop->readouts()[0], current);
    // nothing else follows while nothing changes
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(loop->drain(), 0u);
}

TEST_F(WithSettings, ASecondSubscriberReplacesTheFirst)
{
    using S = tal::nst::ParticipantState;
    auto first = std::make_shared<ParticipantLoop>();
    auto second = std::make_shared<ParticipantLoop>();
    start(enabledAt("127.0.0.1"));
    subscribe(*m, first);
    ASSERT_TRUE(drainUntil(*first, [](const tal::nst::ParticipantReadout& r) {
        return r.state == S::Running;
    }));
    subscribe(*m, second);
    ASSERT_TRUE(drainUntil(*second, [](const tal::nst::ParticipantReadout& r) {
        return r.state == S::Running;
    }));
    const auto firstCount = first->readouts().size();
    Properties off = enabledAt("127.0.0.1");
    off["Enabled"] = false;
    settings.set(off);
    settings.change();
    ASSERT_TRUE(drainUntil(*second, [](const tal::nst::ParticipantReadout& r) {
        return r.state == S::Stopped;
    }));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(first->drain(), 0u);
    EXPECT_EQ(first->readouts().size(), firstCount);
    // the module posts to the second loop only, from its worker
    m.reset();
    EXPECT_EQ(first->drain(), 0u);
}

TEST_F(WithSettings, CallbackRunsOnTheLoopThreadNeverOnTheWorker)
{
    using S = tal::nst::ParticipantState;
    auto loop = std::make_shared<ParticipantLoop>();
    start(enabledAt("127.0.0.1"));
    // The probe runs inside every post, on the posting thread: a reader
    // call must go through, so no module lock is held while posting. The
    // counter lives on the heap: the module still posts (LibraryLost)
    // while the fixture tears down, after this frame is gone.
    auto probed = std::make_shared<std::atomic<unsigned>>(0);
    NstModule* module = m.get();
    subscribe(*m, loop, [probed, module] {
        if (module->nstParticipant().has_value())
        {
            ++*probed;
        }
    });
    ASSERT_TRUE(waitFor([&] { return loop->queued() >= 1; }));
    // queued, not called: the module never invokes the callback itself
    EXPECT_TRUE(loop->readouts().empty());
    ASSERT_TRUE(drainUntil(*loop, [](const tal::nst::ParticipantReadout& r) {
        return r.state == S::Running;
    }));
    const auto here = std::this_thread::get_id();
    std::lock_guard<std::mutex> lock(loop->mu);
    ASSERT_FALSE(loop->calledOn.empty());
    for (const auto& id : loop->calledOn)
    {
        EXPECT_EQ(id, here);
    }
    ASSERT_FALSE(loop->postedFrom.empty());
    for (const auto& id : loop->postedFrom)
    {
        EXPECT_NE(id, here);
    }
    EXPECT_EQ(probed->load(), loop->postedFrom.size());
}

TEST_F(WithSettings, ActuationEndpointIsTheActuationObjectDestinationOverTcp)
{
    // The two objects: the actuation channel dials the actuation object's
    // Address and Port over TCP, whatever the telemetry destination is.
    Properties p = enabledAt("172.31.13.241", 9091);
    p[tal::nst_settings::kActuationEnabled] = true;
    p[tal::nst_settings::kActuationAddress] = std::string("172.31.13.1");
    p[tal::nst_settings::kActuationPort] = uint16_t{9092};
    p[tal::nst_settings::kActuationTransport] =
        std::string(tal::nst_settings::kActuationTransportTcp);
    start(p);
    ASSERT_TRUE(waitFor([&] { return m->streaming(); }));
    auto urls = fake.configValues(::nst::ConfigKey::ACTUATION_ENDPOINT_URL);
    ASSERT_EQ(urls.size(), 1u);
    EXPECT_EQ(std::get<std::string>(urls[0]), "tcp://172.31.13.1:9092");
    EXPECT_EQ(std::get<std::string>(
                  fake.configValues(::nst::ConfigKey::ENDPOINT_URL)[0]),
              "udp://172.31.13.241:9091");
    // An actuation Transport the producer cannot dial withdraws the channel
    // and is counted once as a configuration problem; the stream stays.
    p[tal::nst_settings::kActuationTransport] =
        std::string("com.nvidia.Telemetry.Nst.Actuation.Transport.QUICStream");
    settings.set(p);
    settings.change();
    ASSERT_TRUE(waitFor([&] { return m->counters().configApplied == 2; }));
    urls = fake.configValues(::nst::ConfigKey::ACTUATION_ENDPOINT_URL);
    ASSERT_EQ(urls.size(), 2u);
    EXPECT_EQ(std::get<std::string>(urls[1]), "");
    EXPECT_TRUE(m->streaming());
    EXPECT_EQ(m->counters().failures, 1u);
}

// ------------------------------------------------------------ registration

TEST_F(SendFailure, UnregisterReleasesTheReadingAndRemovesTheSensor)
{
    m.unregisterTelemetry("/gpu0", "i", "Value");
    ASSERT_TRUE(waitFor([&] { return fake.removes == 1; }));
    EXPECT_EQ(fake.releases, 1u);
    EXPECT_EQ(m.counters().libraryRegistered, 0u);
    EXPECT_EQ(m.counters().unregistered, 1u);
    // Values for the gone sensor are not queued.
    push();
    EXPECT_EQ(m.counters().updatesUnregistered, 1u);
}

TEST_F(SendFailure, UnregisterThenRegisterOfTheSameWireIdentityKeepsTheNew)
{
    // Both jobs are queued under the registry lock, so the worker removes
    // the old sensor before it adds the new owner of the same wire identity
    // and the removal can never hit the new sensor.
    m.unregisterTelemetry("/gpu0", "i", "Value");
    ASSERT_TRUE(m.registerTelemetry(
        "/gpu0", "i", "Value",
        gpuMeta(m, "c6064bff-8abc-438e-9652-08b2d5e993c9")));
    ASSERT_TRUE(waitFor([&] { return fake.acquires == 2; }));
    EXPECT_EQ(fake.removes, 1u);
    EXPECT_EQ(fake.releases, 1u);
    EXPECT_EQ(m.counters().libraryRegistered, 1u);
    EXPECT_EQ(m.counters().duplicateIdentity, 0u);
    push();
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches == 1; }));
}

TEST_F(SendFailure, ReplacingARegistrationReleasesTheOldReading)
{
    ASSERT_TRUE(m.registerTelemetry(
        "/gpu0", "i", "Value",
        gpuMeta(m, "c6064bff-8abc-438e-9652-08b2d5e993c9")));
    ASSERT_TRUE(waitFor([&] { return fake.acquires == 2; }));
    EXPECT_EQ(fake.releases, 1u);
    EXPECT_EQ(fake.removes, 1u);
    EXPECT_EQ(m.counters().libraryRegistered, 1u);
    EXPECT_EQ(m.size(), 1u);
}

TEST_F(SendFailure, SameIdentityUnderAnotherSchemaIsRefusedByTheWorker)
{
    SensorMeta cpu = gpuMeta(m, "c6064bff-8abc-438e-9652-08b2d5e993c9");
    cpu.definition = firstActive(m, "cpu");
    ASSERT_NE(cpu.definition.schemaId, 0u);
    ASSERT_TRUE(m.registerTelemetry("/cpu0", "i", "Value", cpu));
    ASSERT_TRUE(waitFor([&] { return m.counters().failures == 1; }));
    EXPECT_EQ(m.counters().devices, 1u);
    EXPECT_EQ(m.counters().libraryRegistered, 1u);
}

TEST(NstModuleRegistration, LibraryErrorsAtRegistrationAreCounted)
{
    FakeNst fake;
    NstModule m(kCatalogue);
    m.setLibraryFactoryForTest(fake.factory());
    ASSERT_TRUE(initLoaded(m, "nsmd"));
    const auto meta = gpuMeta(m, "c6064bff-8abc-438e-9652-08b2d5e993c9");

    fake.addDeviceThrows = true;
    ASSERT_TRUE(m.registerTelemetry("/gpu0", "i", "A", meta));
    ASSERT_TRUE(waitFor([&] { return m.counters().failures == 1; }));
    EXPECT_EQ(m.counters().devices, 0u);

    // Same definition and device: the failed key must go first, or the
    // next one is refused as a duplicate wire identity.
    m.unregisterTelemetry("/gpu0", "i", "A");
    fake.addDeviceThrows = false;
    fake.addDeviceNull = true;
    ASSERT_TRUE(m.registerTelemetry("/gpu0", "i", "B", meta));
    ASSERT_TRUE(waitFor([&] { return m.counters().failures == 2; }));
    EXPECT_EQ(m.counters().devices, 0u);

    m.unregisterTelemetry("/gpu0", "i", "B");
    fake.addDeviceNull = false;
    fake.addSensorThrows = true;
    ASSERT_TRUE(m.registerTelemetry("/gpu0", "i", "C", meta));
    ASSERT_TRUE(waitFor([&] { return m.counters().failures == 3; }));
    EXPECT_EQ(m.counters().devices, 1u);
    EXPECT_EQ(m.counters().libraryRegistered, 0u);
    std::vector<uint8_t> raw;
    nv::sensor_aggregation::DbusVariantType v = 1.0;
    m.updateTelemetry("/gpu0", "i", "C", raw, 1, 0, v);
    EXPECT_EQ(m.counters().updatesNotReady, 1u);
    // Withdrawing a sensor the library never took is a no-op on the
    // library side and does not touch the live-reading count.
    m.unregisterTelemetry("/gpu0", "i", "C");
    ASSERT_TRUE(waitFor([&] { return m.counters().unregistered == 3; }));
    EXPECT_EQ(fake.removes, 0u);
    EXPECT_EQ(m.counters().libraryRegistered, 0u);
}

TEST(NstModuleRegistration, PermanentlyRefusedRegistrationIsNotRetried)
{
    // A registration the library refused for good (AddDevice threw) is
    // counted once and never retried by a re-arm or the recovery timer; a
    // new registration of the key is a new attempt.
    FakeNst fake;
    NstModule m(kCatalogue);
    m.setLibraryFactoryForTest(fake.factory());
    ASSERT_TRUE(initLoaded(m, "nsmd"));
    fake.addDeviceThrows = true;
    ASSERT_TRUE(m.registerTelemetry("/gpu0", "i", "Value", gpuMeta(m, kGpu0)));
    ASSERT_TRUE(waitFor([&] { return m.counters().failures == 1; }));
    EXPECT_EQ(m.counters().registrationsRefusedPermanent, 1u);
    EXPECT_EQ(m.statistics().at("nst.registrations_refused_permanent"), 1u);
    // A configuration change re-arms the module (registerLost): skipped.
    m.applyConfig(true, "udp://127.0.0.1:5000");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 1; }));
    m.runRecoveryNowForTest();
    ASSERT_TRUE(drained(m));
    EXPECT_EQ(m.counters().failures, 1u);
    EXPECT_EQ(m.counters().registrationsRefusedPermanent, 1u);
    EXPECT_EQ(m.counters().devices, 0u);
    // Withdrawn and registered again once the library takes it: streams.
    fake.addDeviceThrows = false;
    m.unregisterTelemetry("/gpu0", "i", "Value");
    ASSERT_TRUE(m.registerTelemetry("/gpu0", "i", "Value", gpuMeta(m, kGpu0)));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 1; }));
    EXPECT_EQ(m.counters().failures, 1u);
}

TEST(NstModuleRegistration, IdOffsetAboveTheLayoutCapIsRefused)
{
    NstModule m(kCatalogue);
    ASSERT_TRUE(initLoaded(m, "nsmd"));
    // The catalog has no such offset, so this is the unknown-definition
    // path; the slot cap is checked before the shift in the earlier test.
    auto meta = gpuMeta(m, "c6064bff-8abc-438e-9652-08b2d5e993c9");
    meta.definition.idOffset = NstModule::kMaxSensorId + 1;
    EXPECT_FALSE(m.registerTelemetry("/gpu0", "i", "P", meta));
    EXPECT_EQ(m.counters().unmapped, 1u);
}

// ------------------------------------------------------------------ values

TEST_F(SendFailure, UnusableValuesAreSkipped)
{
    std::vector<uint8_t> raw;
    nv::sensor_aggregation::DbusVariantType text = std::string("n/a");
    m.updateTelemetry("/gpu0", "i", "Value", raw, 1, 0, text);
    nv::sensor_aggregation::DbusVariantType nan =
        std::numeric_limits<double>::quiet_NaN();
    m.updateTelemetry("/gpu0", "i", "Value", raw, 1, 0, nan);
    nv::sensor_aggregation::DbusVariantType fine = 1.0;
    m.updateTelemetry("/gpu0", "i", "Value", raw, 1, -1, fine); // rc != 0
    EXPECT_EQ(m.counters().nanSkipped, 3u);
    EXPECT_EQ(m.counters().updates, 0u);
}

TEST_F(SendFailure, QueueOverflowDropsTheOldestValue)
{
    // Hold the worker so nothing is drained while the queue fills.
    std::promise<void> gate;
    auto released = gate.get_future().share();
    m.postForTest([released] { released.wait(); });
    std::vector<uint8_t> raw;
    for (size_t i = 0; i <= NstModule::kQueueCapacity; ++i)
    {
        nv::sensor_aggregation::DbusVariantType v = static_cast<double>(i);
        m.updateTelemetry("/gpu0", "i", "Value", raw, i, 0, v);
    }
    EXPECT_EQ(m.counters().updatesDropped, 1u);
    EXPECT_EQ(m.counters().updates, NstModule::kQueueCapacity + 1);
    gate.set_value();
    ASSERT_TRUE(waitFor([&] { return fake.adds == NstModule::kQueueCapacity; },
                        std::chrono::milliseconds(10000)));
}

TEST(NstModuleValues, IntegerSensorTypesSaturateAtTheirLimits)
{
    FakeNst fake;
    NstModule m(kCatalogue);
    m.setLibraryFactoryForTest(fake.factory());
    ASSERT_TRUE(initLoaded(m, "nsmd"));
    struct Case
    {
        const char* type;
        double tooHigh;
    };
    const Case cases[] = {{"uint16", 70000.0}, {"uint32", 5e9},
                          {"int16", 40000.0},  {"int32", 3e9},
                          {"byte", 300.0},     {"bool", 2.0},
                          {"float64", 1e300},  {"float32", 1e300}};
    unsigned registered = 0;
    unsigned expectSaturated = 0;
    for (const auto& c : cases)
    {
        const auto def = firstActiveOfValueType(m, c.type);
        if (!def)
        {
            continue; // the catalog has no sensor of this value type
        }
        SensorMeta meta;
        meta.identity = Identity{Identity::Tier::DeviceUuid,
                                 "c6064bff-8abc-438e-9652-08b2d5e993c9"};
        meta.definition = *def;
        const std::string path = std::string("/dev/") + c.type;
        ASSERT_TRUE(m.registerTelemetry(path, "i", "Value", meta)) << c.type;
        ++registered;
        const std::string t = c.type;
        if (t != "bool" && t != "float64" && t != "float32")
        {
            ++expectSaturated; // the high value, and below for the low one
        }
    }
    ASSERT_GT(registered, 0u);
    m.applyConfig(true, "udp://127.0.0.1:5000");
    ASSERT_TRUE(waitFor([&] {
        return m.counters().libraryRegistered == registered && m.streaming();
    }));
    std::vector<tal::TelemetryData> batch;
    for (const auto& c : cases)
    {
        if (!firstActiveOfValueType(m, c.type))
        {
            continue;
        }
        tal::TelemetryData d;
        d.devicePath = std::string("/dev/") + c.type;
        d.interface = "i";
        d.propName = "Value";
        d.rc = 0;
        d.timestamp = 1;
        d.value = c.tooHigh;
        batch.push_back(d);
        d.value = -1e12; // below every integer type's minimum
        batch.push_back(d);
    }
    m.updateAggregateTelemetry(batch);
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches == 1; }));
    EXPECT_EQ(m.counters().valuesAdded, batch.size());
    // Unsigned types saturate on both sides, signed ones too; bool and the
    // floating types never do.
    EXPECT_EQ(m.counters().valuesSaturated, 2u * expectSaturated);
}

TEST_F(SendFailure, ReleaseFailureDuringResetLeavesTheReadingUntilRearm)
{
    fake.dispatchOk = false;
    fake.releaseThrows = true;
    push();
    ASSERT_TRUE(waitFor([&] { return m.counters().valuesDropped == 1; }));
    // The re-acquire did not happen: no reading, values are not ready.
    EXPECT_EQ(fake.acquires, 1u);
    std::vector<uint8_t> raw;
    nv::sensor_aggregation::DbusVariantType v = 1.0;
    m.updateTelemetry("/gpu0", "i", "Value", raw, 2, 0, v);
    EXPECT_EQ(m.counters().updatesNotReady, 1u);
    // A configuration change re-arms the module: the sensor is registered
    // with the library again and values flow.
    fake.releaseThrows = false;
    fake.dispatchOk = true;
    m.applyConfig(false, "udp://127.0.0.1:5000");
    m.applyConfig(true, "udp://127.0.0.1:5000");
    ASSERT_TRUE(waitFor(
        [&] { return m.counters().configApplied == 3 && fake.acquires == 2; }));
    push();
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches == 1; }));
}

#ifdef NST_ENABLE_STATISTICS
TEST_F(SendFailure, LibraryStatisticsErrorIsCountedNotFatal)
{
    fake.statisticsThrow = true;
    push();
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches == 1; }));
    EXPECT_EQ(m.counters().failures, 1u);
    EXPECT_TRUE(m.streaming());
    EXPECT_EQ(m.statistics().count("nst.lib.packets_sent"), 0u);
}
#endif

// ------------------------------------------------------------------- knobs

struct Knobs : public ::testing::Test
{
    FakeNst fake;
    NstModule m{kCatalogue};
    std::atomic<int> appliedWatts{0};
    std::atomic<unsigned> applies{0};
    tal::nst::KnobStatus result = tal::nst::KnobStatus::Ok;
    std::atomic<bool> applyThrows{false};

    // An announced GPU knob (catalog announce: true); the mode is in the
    // name, the locator index is omitted by the module.
    static tal::nst::KnobMeta
        meta(const tal::nst::KnobDefinition& def =
                 tal::nst::gpu::knobs::base_power_limit_oneshot)
    {
        tal::nst::KnobMeta k;
        k.definition = &def;
        k.identity = kGpu0;
        return k;
    }
    tal::nst::KnobApply apply()
    {
        return [this](double watts, tal::nst::KnobDone done) {
            ++applies;
            if (applyThrows)
            {
                throw std::runtime_error("setter failed");
            }
            appliedWatts = static_cast<int>(watts);
            done(result);
        };
    }
    static tal::nst::LoopPost inlinePost()
    {
        // The test thread stands in for the producer's loop.
        return [](std::function<void()> job) { job(); };
    }
    void SetUp() override
    {
        m.setLibraryFactoryForTest(fake.factory());
        ASSERT_TRUE(initLoaded(m, "nsmd"));
    }
};

TEST_F(Knobs, RequestGoesThroughTheProducerSetterAndIsCounted)
{
    ASSERT_TRUE(m.registerKnob("/gpu0", "xyz.Control.Power.Cap", "PowerCap",
                               meta(), apply(), inlinePost()));
    ASSERT_TRUE(waitFor([&] { return fake.announceCount() == 1; }));
    auto a = fake.lastAnnounce();
    ASSERT_EQ(a.locators.size(), 1u);
    EXPECT_EQ(a.type, ::nst::KnobType::GPU_POWER);
    EXPECT_EQ(a.locators[0].index, tal::kLocatorIndexOmitted); // spec 14.6.1

    // As the library's actuation thread would: the callback posts Apply
    // onto the producer's loop and returns the device result.
    EXPECT_EQ(a.callback(a.locators[0], 300.0f), ::nst::ActuationStatus::OK);
    EXPECT_EQ(appliedWatts, 300);
    result = tal::nst::KnobStatus::InvalidValue;
    EXPECT_EQ(a.callback(a.locators[0], 1.0f),
              ::nst::ActuationStatus::INVALID_VALUE);
    applyThrows = true;
    EXPECT_EQ(a.callback(a.locators[0], 2.0f), ::nst::ActuationStatus::FAILED);
    ::nst::DeviceLocator unknown = a.locators[0];
    unknown.index = 9;
    EXPECT_EQ(a.callback(unknown, 3.0f), ::nst::ActuationStatus::INVALID_KNOB);
    EXPECT_EQ(applies, 3u);

    const auto k = m.knobCounters();
    ASSERT_TRUE(k.has_value());
    EXPECT_EQ(k->received, 4u);
    EXPECT_EQ(k->applied, 1u);
    EXPECT_EQ(k->unknownLocator, 1u);
    const auto stats = m.statistics();
    EXPECT_EQ(stats.at("nst.knobs.applied"), 1u);
    EXPECT_EQ(stats.at("nst.knobs.status.invalid_value"), 1u);
    EXPECT_EQ(stats.at("nst.knobs.status.failed"), 1u);
    EXPECT_EQ(stats.at("nst.knobs.status.invalid_knob"), 1u);

    // Withdrawn: the group is announced again without it.
    m.unregisterKnob("/gpu0", "xyz.Control.Power.Cap", "PowerCap");
    ASSERT_TRUE(waitFor([&] { return fake.announceCount() == 2; }));
    EXPECT_TRUE(fake.lastAnnounce().locators.empty());
}

TEST_F(Knobs, ActuationEndpointIsAppliedAndReannounces)
{
    ASSERT_TRUE(m.registerKnob("/gpu0", "xyz.Control.Power.Cap", "PowerCap",
                               meta(), apply(), inlinePost()));
    ASSERT_TRUE(waitFor([&] { return fake.announceCount() == 1; }));
    m.applyConfig(false, "", "tcp://10.0.0.1:7000");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 1; }));
    auto urls = fake.configValues(::nst::ConfigKey::ACTUATION_ENDPOINT_URL);
    ASSERT_EQ(urls.size(), 1u);
    EXPECT_EQ(std::get<std::string>(urls[0]), "tcp://10.0.0.1:7000");
    // libnst drops the knobs on an endpoint change: announced again.
    EXPECT_EQ(fake.announceCount(), 2u);
    EXPECT_EQ(m.counters().failures, 0u);

    // Not tcp://: refused, counted, the endpoint is cleared.
    m.applyConfig(false, "", "udp://10.0.0.1:7000");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 2; }));
    EXPECT_EQ(m.counters().failures, 1u);
    urls = fake.configValues(::nst::ConfigKey::ACTUATION_ENDPOINT_URL);
    ASSERT_EQ(urls.size(), 2u);
    EXPECT_EQ(std::get<std::string>(urls[1]), "");
    // Same value again: nothing to apply.
    m.applyConfig(false, "", "");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 3; }));
    EXPECT_EQ(
        fake.configValues(::nst::ConfigKey::ACTUATION_ENDPOINT_URL).size(), 2u);
}

TEST_F(Knobs, RefusalsAreCounted)
{
    static constexpr tal::nst::KnobDefinition bogus{
        0x0FFFFFFF, "bogus", tal::nst::KnobType::GPUPower, true, ""};
    auto unknownSchema = meta(bogus);
    EXPECT_FALSE(
        m.registerKnob("/x", "i", "P", unknownSchema, apply(), inlinePost()));
    EXPECT_EQ(m.counters().knobsRefused, 1u);
    EXPECT_FALSE(m.registerKnob("/x", "i", "P", meta(), {}, inlinePost()));
    EXPECT_FALSE(m.registerKnob("/x", "i", "P", meta(), apply(), {}));
    EXPECT_EQ(m.counters().knobsRefused, 3u);

    // Two keys for one (device, type, omitted index): the worker refuses the
    // second.
    ASSERT_TRUE(
        m.registerKnob("/gpu0", "i", "A", meta(), apply(), inlinePost()));
    ASSERT_TRUE(
        m.registerKnob("/gpu0", "i", "B", meta(), apply(), inlinePost()));
    ASSERT_TRUE(waitFor([&] { return m.counters().failures == 1; }));
    EXPECT_EQ(fake.announceCount(), 1u);
    EXPECT_EQ(m.counters().knobsRegistered, 2u);

    // A knob whose device cannot be added is a registration failure too.
    fake.addDeviceThrows = true;
    auto other = meta();
    other.identity = kGpu1;
    ASSERT_TRUE(
        m.registerKnob("/gpu1", "i", "A", other, apply(), inlinePost()));
    ASSERT_TRUE(waitFor([&] { return m.counters().failures == 2; }));
}

TEST_F(Knobs, ReRegisterUnderAnotherIdentityUnannouncesTheOldDevice)
{
    // The producer registers the same key again with another identity: the
    // old identity's knob is un-announced first and its device, now empty,
    // is removed; the new identity's device carries the knob.
    ASSERT_TRUE(m.registerKnob("/gpu0", "xyz.Control.Power.Cap", "PowerCap",
                               meta(), apply(), inlinePost()));
    ASSERT_TRUE(waitFor([&] { return fake.announceCount() == 1; }));
    EXPECT_EQ(m.counters().devices, 1u);
    auto moved = meta();
    moved.identity = kGpu1;
    ASSERT_TRUE(m.registerKnob("/gpu0", "xyz.Control.Power.Cap", "PowerCap",
                               moved, apply(), inlinePost()));
    ASSERT_TRUE(waitFor([&] { return m.counters().devicesRemoved == 1; }));
    ASSERT_TRUE(waitFor([&] { return m.counters().devices == 2; }));
    EXPECT_EQ(fake.removedDevices, 1u);
    EXPECT_EQ(m.counters().knobsRegistered, 2u);
    ASSERT_TRUE(waitFor([&] { return fake.announceCount() >= 3; }));
    // old device announced empty, new device announced with the knob
    EXPECT_EQ(fake.lastAnnounce().locators.size(), 1u);
    const auto views = readouts(m);
    ASSERT_EQ(views.size(), 1u);
    EXPECT_EQ(views.begin()->second.deviceId, kGpu1);
    EXPECT_EQ(views.begin()->second.knobs.size(), 1u);
}

TEST_F(Knobs, UnannouncedCatalogueKnobIsRegisteredButNotOffered)
{
    // The catalogue carries only announced knobs today (the Redfish-only
    // ones were removed), so the unannounced path is exercised with a
    // local definition of the GPU schema: announce false, same device.
    static constexpr tal::nst::KnobDefinition unannounced{
        tal::nst::gpu::schema_id, "unannounced_test_knob",
        tal::nst::KnobType::GPUPower, false, "test only, never offered"};
    ASSERT_TRUE(m.registerKnob("/gpu0", "i", "PowerCap", meta(unannounced),
                               apply(), inlinePost()));
    EXPECT_EQ(m.counters().knobsRegistered, 1u);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(fake.announceCount(), 0u);
    EXPECT_TRUE(readouts(m).empty()); // nothing announced, nothing reported
    // an announced one on the same device reaches the library
    ASSERT_TRUE(
        m.registerKnob("/gpu0", "i", "Base", meta(), apply(), inlinePost()));
    ASSERT_TRUE(waitFor([&] { return fake.announceCount() == 1; }));
    EXPECT_EQ(fake.lastAnnounce().locators.size(), 1u);
    const auto views = readouts(m);
    ASSERT_EQ(views.size(), 1u);
    const auto& v = views.begin()->second;
    EXPECT_EQ(v.schemaId, tal::nst::gpu::schema_id);
    ASSERT_EQ(v.knobs.size(), 1u);
    EXPECT_EQ(v.knobs[0].type, "GPUPower");
    EXPECT_EQ(v.knobs[0].locatorIndex, tal::kLocatorIndexOmitted);
}

// ------------------------------------------------- detail, identity, readouts

TEST(NstDetailRules, InitialDetailFallsBackFromNameToTypeToUnknown)
{
    using tal::nst::SchemaInfo;
    SchemaInfo named{1, "gpu", "GPU"};
    auto d = tal::nst_detail::initialDetail(named, "GPU_0");
    EXPECT_EQ(d.model_name, "gpu");
    EXPECT_EQ(d.type, "GPU");
    EXPECT_EQ(d.id, "GPU_0");

    SchemaInfo noName{1, nullptr, "GPU"};
    EXPECT_EQ(tal::nst_detail::initialDetail(noName, "x").model_name, "GPU");

    SchemaInfo emptyName{1, "", "GPU"};
    EXPECT_EQ(tal::nst_detail::initialDetail(emptyName, "x").model_name, "GPU");

    SchemaInfo nothing{1, nullptr, nullptr};
    auto u = tal::nst_detail::initialDetail(nothing, "x");
    EXPECT_EQ(u.type, "");
    EXPECT_EQ(u.model_name, "unknown");
}

TEST(NstDetailRules, SerialIsSentForTheSchemasRedfishHasNoUuidFor)
{
    using tal::nst::SchemaInfo;
    EXPECT_TRUE(tal::nst_detail::sendsSerial(SchemaInfo{2, "cpu", "CPU"}));
    EXPECT_TRUE(tal::nst_detail::sendsSerial(
        SchemaInfo{3, "processor_module", "Board"}));
    EXPECT_FALSE(tal::nst_detail::sendsSerial(SchemaInfo{1, "gpu", "GPU"}));
    EXPECT_FALSE(tal::nst_detail::sendsSerial(SchemaInfo{1, nullptr, "GPU"}));
}

TEST(NstIdentityRegistry, SameTextClaimsTheSameIdAndUnknownIdsAreEmpty)
{
    nst_identity::DeviceIdRegistry reg;
    const auto a = reg.claim("GPU_0");
    ASSERT_TRUE(a.has_value());
    EXPECT_EQ(reg.claim("GPU_0"), a); // the same text again is not a clash
    const auto b = reg.claim("GPU_1");
    ASSERT_TRUE(b.has_value());
    EXPECT_NE(*a, *b);
    EXPECT_EQ(reg.uuidOf(*a), std::optional<std::string>("GPU_0"));
    EXPECT_FALSE(reg.uuidOf(~uint64_t{0}).has_value());
    EXPECT_EQ(nst_identity::deviceIdHex(0x1234).size(), 18u);
    EXPECT_EQ(nst_identity::deviceIdHex(0), "0x0000000000000000");
}

TEST(NstReadoutTypes, EqualityCoversEveryField)
{
    using namespace tal::nst;
    KnobReadout k1{"GPUPower", 0}, k2{"GPUPower", 0};
    EXPECT_EQ(k1, k2);
    k2.locatorIndex = 1;
    EXPECT_NE(k1, k2);
    k2 = k1;
    k2.type = "CPUPower";
    EXPECT_NE(k1, k2);

    DeviceReadout d1, d2;
    d1.identity = d2.identity = "GPU_0";
    d1.schemaId = d2.schemaId = 1;
    EXPECT_EQ(d1, d2);
    d2.deviceUuidv8 = "x";
    EXPECT_NE(d1, d2);
    d2 = d1;
    d2.knobs.push_back(k1);
    EXPECT_NE(d1, d2);

    ParticipantReadout p1, p2;
    EXPECT_EQ(p1, p2);
    p2.connected = true;
    EXPECT_NE(p1, p2);
    p2 = p1;
    p2.state = ParticipantState::Running;
    EXPECT_NE(p1, p2);
    p2 = p1;
    p2.reason = ParticipantReason::LibraryNotReady;
    EXPECT_NE(p1, p2);
}

// ------------------------------------------------------- more fault paths

TEST(NstModuleValues, ConversionsCoverEveryPrecision)
{
    using P = ::nst::Nst::Precision;
    EXPECT_EQ(NstModule::precisionFor("float64"), P::FLOAT64);
    EXPECT_EQ(NstModule::precisionFor("int16"), P::INT16);
    EXPECT_EQ(NstModule::precisionFor("uint16"), P::UINT16);
    EXPECT_EQ(NstModule::precisionFor("int32"), P::INT32);
    EXPECT_EQ(NstModule::precisionFor("uint32"), P::UINT32);
    EXPECT_EQ(NstModule::precisionFor("byte"), P::BYTE);
    EXPECT_EQ(NstModule::precisionFor("bool"), P::BOOL);
    EXPECT_EQ(NstModule::precisionFor("float32"), P::FLOAT32);
    EXPECT_EQ(NstModule::precisionFor("anything-else"), P::FLOAT32);

    bool sat = false;
    EXPECT_EQ(std::get<int16_t>(NstModule::valueFor(P::INT16, -40000.0, sat)),
              std::numeric_limits<int16_t>::min());
    EXPECT_TRUE(sat);
    sat = false;
    EXPECT_EQ(std::get<int16_t>(NstModule::valueFor(P::INT16, 40000.0, sat)),
              std::numeric_limits<int16_t>::max());
    EXPECT_TRUE(sat);
    sat = false;
    EXPECT_EQ(std::get<int16_t>(NstModule::valueFor(P::INT16, 12.0, sat)), 12);
    EXPECT_FALSE(sat);
    EXPECT_EQ(std::get<uint16_t>(NstModule::valueFor(P::UINT16, -1.0, sat)),
              0u);
    EXPECT_TRUE(sat);
    sat = false;
    EXPECT_EQ(std::get<uint16_t>(NstModule::valueFor(P::UINT16, 70000.0, sat)),
              65535u);
    sat = false;
    EXPECT_EQ(std::get<uint16_t>(NstModule::valueFor(P::UINT16, 7.0, sat)), 7u);
    EXPECT_FALSE(sat);
    EXPECT_EQ(std::get<int32_t>(NstModule::valueFor(P::INT32, -3e9, sat)),
              std::numeric_limits<int32_t>::min());
    sat = false;
    EXPECT_EQ(std::get<int32_t>(NstModule::valueFor(P::INT32, 3e9, sat)),
              std::numeric_limits<int32_t>::max());
    sat = false;
    EXPECT_EQ(std::get<int32_t>(NstModule::valueFor(P::INT32, -5.0, sat)), -5);
    EXPECT_FALSE(sat);
    EXPECT_EQ(std::get<uint32_t>(NstModule::valueFor(P::UINT32, -1.0, sat)),
              0u);
    sat = false;
    EXPECT_EQ(std::get<uint32_t>(NstModule::valueFor(P::UINT32, 5e9, sat)),
              std::numeric_limits<uint32_t>::max());
    sat = false;
    EXPECT_EQ(std::get<uint32_t>(NstModule::valueFor(P::UINT32, 9.0, sat)), 9u);
    EXPECT_FALSE(sat);
    EXPECT_EQ(std::get<uint8_t>(NstModule::valueFor(P::BYTE, -1.0, sat)), 0u);
    sat = false;
    EXPECT_EQ(std::get<uint8_t>(NstModule::valueFor(P::BYTE, 300.0, sat)),
              255u);
    sat = false;
    EXPECT_EQ(std::get<uint8_t>(NstModule::valueFor(P::BYTE, 3.0, sat)), 3u);
    EXPECT_FALSE(sat);
    EXPECT_TRUE(std::get<bool>(NstModule::valueFor(P::BOOL, 2.0, sat)));
    EXPECT_FALSE(std::get<bool>(NstModule::valueFor(P::BOOL, 0.0, sat)));
    EXPECT_DOUBLE_EQ(
        std::get<double>(NstModule::valueFor(P::FLOAT64, 1.5, sat)), 1.5);
    EXPECT_FLOAT_EQ(std::get<float>(NstModule::valueFor(P::FLOAT32, 2.5, sat)),
                    2.5f);
    EXPECT_FALSE(sat); // bool and the floating types never saturate
}

TEST_F(SendFailure, WorkerJobThatThrowsIsLoggedNotFatal)
{
    m.postForTest([] { throw std::runtime_error("job failed"); });
    push();
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches == 1; }));
    EXPECT_TRUE(m.streaming());
    EXPECT_EQ(m.counters().failures, 0u);
}

TEST_F(SendFailure, RemoveSensorFailureIsCounted)
{
    fake.removeThrows = true;
    m.unregisterTelemetry("/gpu0", "i", "Value");
    ASSERT_TRUE(waitFor([&] { return m.counters().failures == 1; }));
    EXPECT_EQ(fake.releases, 1u); // released before the failing remove
    EXPECT_EQ(m.counters().libraryRegistered, 0u);
    EXPECT_EQ(m.size(), 0u);
}

TEST_F(SendFailure, AddValueFailureResetsTheReadings)
{
    fake.addValueThrows = true;
    push();
    ASSERT_TRUE(waitFor([&] { return m.counters().failures == 1; }));
    // The reading was released and acquired again; nothing was dispatched.
    ASSERT_TRUE(waitFor([&] { return fake.acquires == 2; }));
    EXPECT_EQ(fake.dispatches, 0u);
    EXPECT_EQ(m.counters().valuesAdded, 0u);
    fake.addValueThrows = false;
    push();
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches == 1; }));
}

TEST_F(SendFailure, SetConfigFailureLeavesTheModuleInactive)
{
    fake.setConfigThrows = true;
    m.applyConfig(true, "udp://127.0.0.1:5001");
    ASSERT_TRUE(waitFor([&] { return m.counters().failures == 1; }));
    ASSERT_TRUE(waitFor([&] { return !m.state().active; }));
    EXPECT_FALSE(m.streaming());
    EXPECT_EQ(m.counters().configApplied, 1u); // the failed apply is not one
    fake.setConfigThrows = false;
    m.applyConfig(true, "udp://127.0.0.1:5001");
    ASSERT_TRUE(waitFor([&] { return m.streaming(); }));
}

TEST_F(SendFailure, ManifestFailureIsCounted)
{
    m.runManifestDebounceNowForTest(); // the fixture's registration
    ASSERT_TRUE(drained(m));
    fake.manifestThrows = true;
    const auto before = m.counters().failures;
    const auto manifests = m.counters().manifests;
    m.applyConfig(true, "udp://127.0.0.1:5001"); // re-point: manifest now
    ASSERT_TRUE(waitFor([&] { return m.counters().failures == before + 1; }));
    EXPECT_TRUE(m.streaming()); // a manifest failure never suspends
    ASSERT_TRUE(drained(m));
    // The round with the refused part is not a completed one.
    EXPECT_EQ(m.counters().manifests, manifests);
    EXPECT_EQ(m.statistics().at("nst.manifests"), manifests);
}

TEST_F(SendFailure, RecoveryWhenNotSuspendedIsANoOp)
{
    m.runRecoveryNowForTest();
    push();
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches == 1; }));
    EXPECT_EQ(m.counters().recoveries, 0u);
}

TEST_F(SendFailure, RecoveryTimerDoesNothingOnceStreamingIsDisabled)
{
    suspend();
    m.applyConfig(false, "udp://127.0.0.1:5000"); // cancels the recovery
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 2; }));
    m.runRecoveryNowForTest(); // a late fire: suspended but disabled
    push();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    EXPECT_EQ(m.counters().recoveries, 0u);
    EXPECT_FALSE(m.streaming());
    // Enabling again is the fresh start.
    m.applyConfig(true, "udp://127.0.0.1:5000");
    ASSERT_TRUE(waitFor([&] { return m.streaming(); }));
    EXPECT_FALSE(m.suspendedForTest());
}

TEST_F(SendFailure, BatchEndWithoutValuesDispatchesThePendingBatch)
{
    std::vector<uint8_t> raw;
    nv::sensor_aggregation::DbusVariantType v = 7.0;
    m.updateTelemetry("/gpu0", "i", "Value", raw, 1, 0, v);
    ASSERT_TRUE(waitFor([&] { return fake.adds == 1; }));
    m.updateTelemetry("/gpu0", "i", "Value", raw, 2, 0, v); // timer armed
    ASSERT_TRUE(waitFor([&] { return fake.adds == 2; }));
    std::vector<tal::TelemetryData> none;
    m.updateAggregateTelemetry(none); // the producer's batch end, no values
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches == 1; }));
    // The fallback timer armed by the values then finds nothing pending.
    std::this_thread::sleep_for(NstModule::kDispatchFallback +
                                std::chrono::milliseconds(100));
    EXPECT_EQ(m.counters().dispatches, 1u);
}

TEST_F(SendFailure, ValueOfASensorUnregisteredMeanwhileIsSkipped)
{
    std::promise<void> gate;
    auto released = gate.get_future().share();
    m.postForTest([released] { released.wait(); });
    push(); // queued behind the gate
    m.unregisterTelemetry("/gpu0", "i", "Value");
    // A registration withdrawn before the worker ran it never reaches the
    // library either.
    ASSERT_TRUE(m.registerTelemetry(
        "/gpu1", "i", "Value",
        gpuMeta(m, "8dc46893-165c-4611-9d90-2bde4909b656")));
    m.unregisterTelemetry("/gpu1", "i", "Value");
    gate.set_value();
    ASSERT_TRUE(waitFor([&] { return fake.removes == 1; }));
    EXPECT_EQ(fake.adds, 0u);
    EXPECT_EQ(m.counters().updates, 1u);
    EXPECT_EQ(fake.acquires, 1u); // the fixture's sensor only
}

TEST_F(SendFailure, LostReadingIsReacquiredWithoutASuspension)
{
    fake.dispatchOk = false;
    fake.acquireFails = true;
    push();
    ASSERT_TRUE(waitFor([&] { return m.counters().valuesDropped == 1; }));
    EXPECT_EQ(fake.acquires, 2u); // the re-acquire was attempted and failed
    std::vector<uint8_t> raw;
    nv::sensor_aggregation::DbusVariantType v = 1.0;
    m.updateTelemetry("/gpu0", "i", "Value", raw, 2, 0, v);
    EXPECT_EQ(m.counters().updatesNotReady, 1u);
    // The lost reading left the count and is reported; not suspended: one
    // send failure is far from the threshold.
    EXPECT_EQ(m.counters().libraryRegistered, 0u);
    EXPECT_EQ(m.counters().failures, 2u);
    EXPECT_FALSE(m.suspendedForTest());

    // The recovery timer (fired now) retries while the library still
    // refuses: still lost, re-armed, no recovery counted.
    m.runRecoveryNowForTest();
    ASSERT_TRUE(waitFor([&] { return fake.acquires == 3; }));
    ASSERT_TRUE(waitFor([&] { return m.counters().failures == 3; }));
    EXPECT_EQ(m.counters().libraryRegistered, 0u);
    EXPECT_EQ(m.counters().recoveries, 0u);

    // The library hands readings back again: re-acquired on the next
    // retry, values flow, no configuration change was needed.
    fake.acquireFails = false;
    fake.dispatchOk = true;
    m.runRecoveryNowForTest();
    ASSERT_TRUE(waitFor([&] {
        return fake.acquires == 4 && m.counters().libraryRegistered == 1;
    }));
    EXPECT_EQ(m.counters().recoveries, 0u);
    push();
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches == 1; }));
    EXPECT_TRUE(m.streaming());
}

TEST_F(SendFailure, ValueStoredDuringAResetIsNotFlushedLater)
{
    // A failed send resets the readings. Between the release and the
    // re-acquire the registration is not streamable and a producer value
    // lands in its pending slot; the hook runs on the worker inside
    // AcquireReading, i.e. exactly in that window. The slot is cleared by
    // the reset: nothing flushes that value later as if it were current.
    std::atomic<unsigned> hooked{0};
    fake.onAcquire = [&] {
        if (hooked++ == 0)
        {
            std::vector<uint8_t> raw;
            nv::sensor_aggregation::DbusVariantType v = 7.0;
            m.updateTelemetry("/gpu0", "i", "Value", raw, 2, 0, v);
        }
    };
    fake.dispatchOk = false;
    push();
    ASSERT_TRUE(waitFor([&] { return m.counters().valuesDropped == 1; }));
    EXPECT_EQ(hooked, 1u);
    EXPECT_EQ(fake.acquires, 2u);
    EXPECT_EQ(m.counters().updatesNotReady, 1u); // stored in the window
    // Lose the reading at the next failed send, then let the retry
    // re-acquire it: the value stored during the first reset must not
    // surface as a pending flush.
    fake.acquireFails = true;
    push();
    ASSERT_TRUE(waitFor([&] { return m.counters().valuesDropped == 2; }));
    EXPECT_EQ(fake.acquires, 3u);
    EXPECT_EQ(m.counters().libraryRegistered, 0u);
    fake.acquireFails = false;
    fake.dispatchOk = true;
    m.runRecoveryNowForTest();
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 1; }));
    EXPECT_EQ(m.counters().pendingFlushed, 0u);
    EXPECT_EQ(fake.adds, 2u); // the two pushes only
    // A fresh value streams.
    push();
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches == 1; }));
    EXPECT_EQ(fake.adds, 3u);
    EXPECT_EQ(m.counters().pendingFlushed, 0u);
}

TEST_F(SendFailure, LostReadingRetryBacksOff)
{
    // A reading the library does not hand back is transient: retried on the
    // recovery timer at the same doubling backoff as a suspension, never
    // flat; it is not a permanent refusal.
    fake.dispatchOk = false;
    fake.acquireFails = true;
    push();
    ASSERT_TRUE(waitFor([&] { return m.counters().valuesDropped == 1; }));
    ASSERT_TRUE(waitFor([&] { return m.counters().failures == 2; }));
    EXPECT_EQ(fake.acquires, 2u);
    EXPECT_FALSE(m.suspendedForTest());
    EXPECT_EQ(m.counters().registrationsRefusedPermanent, 0u);
    // Armed at the initial delay; the next one is doubled.
    EXPECT_EQ(m.recoveryBackoffForTest(), NstModule::kRecoveryInitial * 2);
    m.runRecoveryNowForTest();
    ASSERT_TRUE(waitFor([&] { return m.counters().failures == 3; }));
    EXPECT_EQ(fake.acquires, 3u);
    EXPECT_EQ(m.recoveryBackoffForTest(), NstModule::kRecoveryInitial * 4);
    EXPECT_EQ(m.counters().recoveries, 0u);
    // Re-acquired on the next retry; a successful send resets the backoff.
    fake.acquireFails = false;
    fake.dispatchOk = true;
    m.runRecoveryNowForTest();
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 1; }));
    push();
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches == 1; }));
    EXPECT_EQ(m.recoveryBackoffForTest(), NstModule::kRecoveryInitial);
    EXPECT_EQ(m.counters().registrationsRefusedPermanent, 0u);
}

TEST(NstModuleRegistration, RevisionMismatchIsCountedOnce)
{
    NstModule m(kCatalogue);
    ASSERT_TRUE(initLoaded(m, "nsmd"));
    auto meta = gpuMeta(m, kGpu0);
    meta.definition.revision = "not-this-build"; // Definition carries it (A.2)
    EXPECT_TRUE(m.registerTelemetry("/gpu0", "i", "A", meta));
    meta.identity.value = kGpu1;                 // other GPU
    EXPECT_TRUE(m.registerTelemetry("/gpu1", "i", "A", meta)); // not again
    EXPECT_EQ(m.counters().revisionMismatch, 1u); // once per process (C.6)
    EXPECT_EQ(m.counters().registered, 2u);
    EXPECT_FALSE(m.registration({"/gpu0", "i", "C"}).has_value());
}

TEST(NstModuleRegistration, GeneratedRowUnitsMatchTheLoadedDatabase)
{
    // The generated rows (tal::nst::rows, from the NVIDIA catalog JSON)
    // and the compiled schema database (the libnst JSON) come from one
    // build; the PLDM unit of every active row is the one the database
    // resolves for that sensor.
    NstModule m(kCatalogue);
    ASSERT_TRUE(initLoaded(m, "nsmd"));
    const auto db = m.catalogue();
    ASSERT_TRUE(db);
    size_t checked = 0;
    for (const auto& row : tal::nst::rows)
    {
        if (!row.active)
        {
            continue;
        }
        const auto sensor = db->FindSensor(nst_identity::ianaNvidia,
                                           row.definition.schemaId, "",
                                           row.definition.name);
        ASSERT_TRUE(sensor) << row.definition.name;
        const auto* pldm = std::get_if<::nst::PLDMSensorUnits>(&sensor->unit);
        ASSERT_NE(pldm, nullptr) << row.definition.name;
        EXPECT_EQ(static_cast<unsigned>(*pldm), row.pldmUnit)
            << row.definition.name;
        ++checked;
    }
    EXPECT_GT(checked, 0u);
}

TEST(NstModuleRegistration, AddedRowsKeepTheirOffsetUnitAndValueType)
{
    // The rows added in catalog revision 2026.12.21a: a receiver decodes a
    // value by (schema id, offset), so the offset, the PLDM unit (DSP0251: 2
    // degrees C, 5 volts, 7 watts, 20 hertz) and the value type of each are
    // pinned here against the generated constants and the loaded database.
    struct Expected
    {
        const tal::nst::Definition* definition;
        uint32_t schemaId; // tal::nst::Definition::schemaId (wire type)
        size_t idOffset;
        uint16_t pldmUnit; // tal::nst::DefinitionRow::pldmUnit
    };
    namespace row = tal::nst;
    const Expected expected[] = {
        {&row::cpu::frequency, 2, 11, 20},
        {&row::cpu::cpu_rail_voltage, 2, 12, 5},
        {&row::cpu::soc_rail_voltage, 2, 13, 5},
        {&row::cpu::compute_overtemp, 2, 14, 2},
        {&row::cpu::system_overtemp, 2, 15, 2},
        {&row::cpu::edpp_enforced, 2, 16, 7},
        {&row::gpu::voltage, 1, 13, 5},
        {&row::gpu::operating_speed, 1, 14, 20},
        {&row::gpu::dram_operating_speed, 1, 15, 20},
        {&row::gpu_sma::hscc_temperature, 4, 2, 2},
        {&row::gpu_sma::hsc_temperature, 4, 3, 2},
        {&row::gpu_sma::hsc_power, 4, 4, 7},
        {&row::gpu_sma::hscc_power, 4, 5, 7},
        {&row::gpu_sma::hsc_output_voltage, 4, 6, 5},
        {&row::gpu_sma::hsc_input_voltage, 4, 7, 5},
        {&row::gpu_sma::hscc_output_voltage, 4, 8, 5},
        {&row::gpu_sma::hscc_input_voltage, 4, 9, 5},
        {&row::processor_module::busbar_temperature, 3, 4, 2},
        {&row::processor_module::cpu_die_temperature, 3, 5, 2},
        {&row::processor_module::cpu_soc_temperature, 3, 6, 2},
        {&row::processor_module::total_gpu_power, 3, 7, 7},
    };
    NstModule m(kCatalogue);
    ASSERT_TRUE(initLoaded(m, "nsmd"));
    const auto db = m.catalogue();
    ASSERT_TRUE(db);
    for (const auto& e : expected)
    {
        const std::string name = e.definition->name;
        EXPECT_EQ(e.definition->schemaId, e.schemaId) << name;
        EXPECT_EQ(e.definition->idOffset, e.idOffset) << name;
        const auto found = std::ranges::find_if(tal::nst::rows,
                                                [&e](const auto& r) {
            return r.definition.schemaId == e.schemaId &&
                   r.definition.idOffset == e.idOffset;
        });
        ASSERT_NE(found, std::ranges::end(tal::nst::rows)) << name;
        EXPECT_EQ(name, found->definition.name);
        EXPECT_TRUE(found->active) << name;
        EXPECT_EQ(found->pldmUnit, e.pldmUnit) << name;
        EXPECT_STREQ(found->valueType, "float32") << name;
        const auto sensor = db->FindSensor(nst_identity::ianaNvidia, e.schemaId,
                                           "", name);
        ASSERT_TRUE(sensor) << name;
        EXPECT_EQ(static_cast<size_t>(sensor->sensor_id), e.idOffset) << name;
    }
}

// ------------------------------------- contract v3: facts on the record

/** The module streaming to the fake library with nothing registered: every
 *  key comes from its first record. */
struct Feed : public ::testing::Test
{
    FakeNst fake;
    NstModule m{kCatalogue};
    const tal::nst::Definition* temp = &tal::nst::gpu::tavg;
    const tal::nst::Definition* power = &tal::nst::gpu::power;
    static constexpr const char* kCpu0 = "0a1b2c3d-0000-4000-8000-00000000c0de";
    static constexpr const char* kCpuSerial =
        "0100000081C1187800000014C0810508";
    static constexpr const char* kGpuGuid =
        "17736d8c-3c5e-4a8e-9d1a-5e0b4b5a7c21";
    static constexpr const char* kSensorIface =
        "xyz.openbmc_project.Sensor.Value";

    static constexpr const char* kModuleSerial = "1641026000247";
    static constexpr const char* kSma0 = "c1b591ca-0000-4000-8000-0000000005aa";
    static constexpr const char* kModule0 =
        "c84e74a1-0000-4000-8000-00000000d0d0";

    /** Run the worker's queue to the end (every job posted so far ran). */
    void settle()
    {
        ASSERT_TRUE(drained(m));
    }

    void SetUp() override
    {
        m.setLibraryFactoryForTest(fake.factory());
        m.setManifestClockForTest(frozenManifestClock());
        ASSERT_TRUE(initLoaded(m, "nsmd"));
        m.applyConfig(true, "udp://127.0.0.1:5000");
        ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 1; }));
        ASSERT_TRUE(m.streaming());
    }
};

/** A record under a D-Bus key of its own (not a Sensor.Value). */
static tal::TelemetryData
    propertyRecord(const std::string& path, const std::string& interface,
                   const std::string& property, const tal::nst::Definition* def,
                   std::string_view identity,
                   nv::sensor_aggregation::DbusVariantType value)
{
    tal::TelemetryData d = record(path, def, identity, 0.0);
    d.interface = interface;
    d.propName = property;
    d.value = std::move(value);
    return d;
}

// common/dbus_units.json states the unit of a D-Bus property that is not a
// unit of the wire: megahertz for the two GPU clock frequencies, whose
// catalog rows are in hertz. A record of such a property is converted for
// the stream; the producer hands the megahertz record over once.
TEST_F(Feed, RecordOfAPropertyInAnotherUnitIsConvertedToTheRowUnit)
{
    const auto* speed = &tal::nst::gpu::operating_speed;
    const auto* dram = &tal::nst::gpu::dram_operating_speed;
    feed(m,
         propertyRecord(
             "/gpu0", "xyz.openbmc_project.Inventory.Item.Cpu.OperatingConfig",
             "OperatingSpeed", speed, kGpu0, uint32_t{120}));
    feed(m, propertyRecord(
                "/gpu0/dimm", "xyz.openbmc_project.Inventory.Item.Dimm",
                "MemoryConfiguredSpeedInMhz", dram, kGpu0, uint16_t{4752}));
    ASSERT_TRUE(waitFor([&] { return m.counters().valuesAdded == 2; }));
    {
        std::lock_guard<std::mutex> lock(fake.mutex);
        // the first values waited for their readings (C.5)
        ASSERT_EQ(fake.values.size(), 2u);
        EXPECT_DOUBLE_EQ(fake.values[0], 120e6);
        EXPECT_DOUBLE_EQ(fake.values[1], 4752e6);
        fake.values.clear();
    }
    // the steady path (the batch queue) converts as well
    feed(m,
         propertyRecord(
             "/gpu0", "xyz.openbmc_project.Inventory.Item.Cpu.OperatingConfig",
             "OperatingSpeed", speed, kGpu0, uint32_t{3000}));
    ASSERT_TRUE(waitFor([&] { return m.counters().valuesAdded == 3; }));
    {
        std::lock_guard<std::mutex> lock(fake.mutex);
        ASSERT_EQ(fake.values.size(), 1u);
        EXPECT_DOUBLE_EQ(fake.values[0], 3e9);
    }
}

// A property that is not in the table is in the unit of its row: no
// conversion, whatever the row. A listed property whose unit does not
// convert to the unit of the row it is handed over with (megahertz for a
// row in watts) is streamed as it is.
TEST_F(Feed, OtherPropertiesAndUnitsThatDoNotConvertAreStreamedAsTheyAre)
{
    const auto* speed = &tal::nst::gpu::operating_speed;
    feed(m,
         propertyRecord(
             "/gpu0", "xyz.openbmc_project.Inventory.Item.Cpu.OperatingConfig",
             "OperatingSpeedHz", speed, kGpu0, 120e6));
    feed(m, record("/gpu0/temp", temp, kGpu0, 42.0));
    feed(m, propertyRecord(
                "/gpu0/odd",
                "xyz.openbmc_project.Inventory.Item.Cpu.OperatingConfig",
                "OperatingSpeed", power, kGpu0, uint32_t{120}));
    ASSERT_TRUE(waitFor([&] { return m.counters().valuesAdded == 3; }));
    std::lock_guard<std::mutex> lock(fake.mutex);
    ASSERT_EQ(fake.values.size(), 3u);
    EXPECT_DOUBLE_EQ(fake.values[0], 120e6);
    EXPECT_DOUBLE_EQ(fake.values[1], 42.0);
    EXPECT_DOUBLE_EQ(fake.values[2], 120.0);
}

// The generated unit table, in the order of common/dbus_units.json: the two
// clock properties in megahertz, converting to hertz (DSP0251 unit 20) by a
// factor of a million, and the two accumulated utilization durations in
// nanoseconds, converting to seconds (unit 21) by a factor of a billionth.
TEST(NstModuleRegistration, GeneratedDbusUnitTableHasTheListedProperties)
{
    ASSERT_EQ(tal::nst::dbus_units.size(), 4u);
    for (size_t i = 0; i < 2; ++i)
    {
        const auto& unit = tal::nst::dbus_units[i];
        EXPECT_EQ(std::string_view(unit.unit), "megahertz") << unit.property;
        EXPECT_EQ(unit.pldmUnit, 20) << unit.property;
        EXPECT_DOUBLE_EQ(unit.scale, 1e6) << unit.property;
    }
    for (size_t i = 2; i < 4; ++i)
    {
        const auto& unit = tal::nst::dbus_units[i];
        EXPECT_EQ(std::string_view(unit.unit), "nanoseconds") << unit.property;
        EXPECT_EQ(unit.pldmUnit, 21) << unit.property;
        EXPECT_DOUBLE_EQ(unit.scale, 1e-9) << unit.property;
        EXPECT_EQ(std::string_view(unit.interface),
                  "xyz.openbmc_project.State.ProcessorPerformance");
    }
    EXPECT_EQ(std::string_view(tal::nst::dbus_units[0].interface),
              "xyz.openbmc_project.Inventory.Item.Cpu.OperatingConfig");
    EXPECT_EQ(std::string_view(tal::nst::dbus_units[0].property),
              "OperatingSpeed");
    EXPECT_EQ(std::string_view(tal::nst::dbus_units[1].interface),
              "xyz.openbmc_project.Inventory.Item.Dimm");
    EXPECT_EQ(std::string_view(tal::nst::dbus_units[1].property),
              "MemoryConfiguredSpeedInMhz");
    EXPECT_EQ(std::string_view(tal::nst::dbus_units[2].property),
              "AccumulatedGPUContextUtilizationDuration");
    EXPECT_EQ(std::string_view(tal::nst::dbus_units[3].property),
              "AccumulatedSMUtilizationDuration");
}

// A duration nsmd publishes in nanoseconds (a 64-bit count) is converted to
// the seconds of its catalog row; the producer hands the record over once.
TEST_F(Feed, NanosecondRecordIsConvertedToTheSecondsOfItsRow)
{
    const auto* context = &tal::nst::gpu::accumulated_gpu_context_util_duration;
    feed(m, propertyRecord("/gpu0",
                           "xyz.openbmc_project.State.ProcessorPerformance",
                           "AccumulatedGPUContextUtilizationDuration", context,
                           kGpu0, uint64_t{2500000000}));
    ASSERT_TRUE(waitFor([&] { return m.counters().valuesAdded == 1; }));
    std::lock_guard<std::mutex> lock(fake.mutex);
    ASSERT_EQ(fake.values.size(), 1u);
    EXPECT_DOUBLE_EQ(fake.values[0], 2.5);
}

TEST_F(Feed, FirstRecordWithDefinitionAndIdentityRegistersAndStreamsItsValue)
{
    feed(m, record("/gpu0/temp", temp, kGpu0, 42.0));
    // Registered by the record; its value waited for the reading (C.5) and
    // was flushed by the worker: one AddValue, one Dispatch.
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches == 1; }));
    const auto c = m.counters();
    EXPECT_EQ(c.firstSightRegistered, 1u);
    EXPECT_EQ(c.registered, 1u);
    EXPECT_EQ(c.updatesNotReady, 1u);
    EXPECT_EQ(c.pendingFlushed, 1u);
    EXPECT_EQ(c.valuesAdded, 1u);
    EXPECT_EQ(c.devices, 1u);
    EXPECT_EQ(fake.adds, 1u);
    const auto reg = m.registration(
        {"/gpu0/temp", "xyz.openbmc_project.Sensor.Value", "Value"});
    ASSERT_TRUE(reg.has_value());
    EXPECT_EQ(reg->identity.value, kGpu0);
    EXPECT_EQ(reg->definition.idOffset, temp->idOffset);
    // The next record of the key is a plain update.
    feed(m, record("/gpu0/temp", temp, kGpu0, 43.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches == 2; }));
    EXPECT_EQ(m.counters().updates, 1u);
    EXPECT_EQ(m.counters().firstSightRegistered, 1u);
}

TEST_F(Feed, NaNFirstRecordRegistersWithoutAValue)
{
    feed(m, record("/gpu0/temp", temp, kGpu0, 0.0, /*rc=*/1));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 1; }));
    EXPECT_EQ(m.counters().firstSightRegistered, 1u);
    EXPECT_EQ(m.counters().nanSkipped, 1u);
    EXPECT_EQ(m.counters().updatesNotReady, 0u);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(fake.adds, 0u);
    EXPECT_EQ(m.counters().pendingFlushed, 0u);
    EXPECT_EQ(m.counters().dispatches, 0u);
    // A NaN value registers as well.
    feed(m, record("/gpu0/power", power, kGpu0,
                   std::numeric_limits<double>::quiet_NaN()));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 2; }));
    EXPECT_EQ(m.counters().nanSkipped, 2u);
}

TEST_F(Feed, RecordWithoutDefinitionForUnknownKeyIsCountedUnregistered)
{
    feed(m, record("/gpu0/temp", nullptr, kGpu0, 42.0));
    EXPECT_EQ(m.counters().updatesUnregistered, 1u);
    EXPECT_EQ(m.counters().registered, 0u);
    EXPECT_EQ(m.size(), 0u);
    // ... while a hand-registered key takes a record without a definition.
    ASSERT_TRUE(m.registerTelemetry("/gpu1", "xyz.openbmc_project.Sensor.Value",
                                    "Value", gpuMeta(m, kGpu1)));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 1; }));
    feed(m, record("/gpu1", nullptr, {}, 1.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches == 1; }));
    EXPECT_EQ(m.counters().updates, 1u);
}

TEST_F(Feed, RecordWithEmptyIdentityIsDroppedBeforeLookup)
{
    feed(m, record("/gpu0/temp", temp, {}, 42.0));
    feed(m, record("/gpu0/temp", temp, "", 43.0));
    EXPECT_EQ(m.counters().updatesNoIdentity, 2u);
    EXPECT_EQ(m.counters().updatesUnregistered, 0u);
    EXPECT_EQ(m.counters().registered, 0u);
    EXPECT_EQ(m.size(), 0u);
    // The device gets discovered: the next record registers (edge case D.1).
    feed(m, record("/gpu0/temp", temp, kGpu0, 44.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches == 1; }));
    EXPECT_EQ(m.counters().firstSightRegistered, 1u);
}

TEST_F(Feed, SameIdentityInAnotherBufferIsNotARebind)
{
    const std::string a = kGpu0;
    const std::string b = kGpu0; // equal content, another buffer
    ASSERT_NE(a.data(), b.data());
    feed(m, record("/gpu0/temp", temp, a, 1.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 1; }));
    feed(m, record("/gpu0/temp", temp, b, 2.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches == 2; }));
    EXPECT_EQ(m.counters().rebinds, 0u);
    EXPECT_EQ(m.counters().registered, 1u);
    EXPECT_EQ(fake.acquires, 1u);
}

TEST_F(Feed, SameBufferWithChangedContentIsARebind)
{
    // nsmd reassigns its uuid string in place: the view's data pointer
    // does not change, the content does.
    std::string id = kGpu0;
    const char* buffer = id.data();
    feed(m, record("/gpu0/temp", temp, id, 1.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 1; }));
    id.assign(kGpu1);
    ASSERT_EQ(id.data(), buffer);
    feed(m, record("/gpu0/temp", temp, id, 2.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().devicesRemoved == 1; }));
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches >= 2; }));
    const auto c = m.counters();
    EXPECT_EQ(c.rebinds, 1u);
    EXPECT_EQ(c.registered, 2u);
    EXPECT_EQ(c.devices, 2u);
    EXPECT_EQ(c.libraryRegistered, 1u);
    EXPECT_EQ(fake.removes, 1u);
    EXPECT_EQ(fake.removedDevices, 1u);
    EXPECT_EQ(fake.acquires, 2u);
    const auto reg = m.registration(
        {"/gpu0/temp", "xyz.openbmc_project.Sensor.Value", "Value"});
    ASSERT_TRUE(reg.has_value());
    EXPECT_EQ(reg->identity.value, kGpu1);
}

TEST_F(Feed, IdentityChangeRebindsKeyAndRemovesTheEmptiedDevice)
{
    feed(m, record("/gpu0/temp", temp, kGpu0, 1.0));
    feed(m, record("/gpu0/power", power, kGpu0, 2.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 2; }));
    EXPECT_EQ(m.counters().devices, 1u);
    // One key moves to another device: the old device still has a sensor.
    feed(m, record("/gpu0/temp", temp, kGpu1, 3.0));
    ASSERT_TRUE(waitFor([&] { return fake.acquires == 3; }));
    ASSERT_TRUE(waitFor([&] { return m.counters().rebinds == 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(m.counters().devicesRemoved, 0u);
    EXPECT_EQ(m.counters().devices, 2u);
    // The second key follows: the old device is empty and removed.
    feed(m, record("/gpu0/power", power, kGpu1, 4.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().devicesRemoved == 1; }));
    EXPECT_EQ(m.counters().rebinds, 2u);
    EXPECT_EQ(fake.removedDevices, 1u);
    EXPECT_EQ(fake.removes, 2u);
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 2; }));
    const auto views = readouts(m);
    ASSERT_EQ(views.size(), 1u);
    EXPECT_EQ(views.begin()->second.deviceId, kGpu1);
    EXPECT_EQ(views.begin()->second.sensorIds.size(), 2u);
}

TEST(NstModuleFeed, FirstSightWhileCatalogueLoadingIsHeldWithItsValue)
{
    FakeNst fake;
    NstModule m(kCatalogue);
    Gate gate; // after the module: destroyed first
    m.setLibraryFactoryForTest(fake.factory());
    m.setCatalogueLoaderForTest(
        [released = gate.released](const std::filesystem::path& p) {
        released.wait();
        return ::nst::SchemaDatabase::Load(p.string());
    });
    ASSERT_TRUE(m.namespaceInit("nsmd"));
    ASSERT_EQ(m.catalogueState(), NstModule::CatalogueState::Loading);
    const auto* temp = &tal::nst::gpu::tavg;
    feed(m, record("/gpu0/temp", temp, kGpu0, 7.0));
    EXPECT_EQ(m.counters().acceptedBeforeCatalogue, 1u);
    EXPECT_EQ(m.counters().updatesNotReady, 0u);
    feed(m, record("/gpu0/temp", temp, kGpu0, 8.0)); // latest wins
    EXPECT_EQ(m.counters().acceptedBeforeCatalogue, 1u);
    EXPECT_EQ(m.counters().updatesNotReady, 1u);
    EXPECT_EQ(m.counters().registered, 0u);
    // Streaming is configured before the catalog is in: the held value
    // goes out once the sensor exists in the library.
    m.applyConfig(true, "udp://127.0.0.1:5000");
    gate.open();
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches == 1; }));
    const auto c = m.counters();
    EXPECT_EQ(c.firstSightRegistered, 1u);
    EXPECT_EQ(c.registered, 1u);
    EXPECT_EQ(c.pendingFlushed, 1u);
    EXPECT_EQ(fake.adds, 1u);
}

TEST_F(Feed, HeldKnobBindsOnFirstRecordOfItsAnchor)
{
    // nsmd declares the knob at EM configuration time, before discovery:
    // no identity, no anchor (its own path carries fed power-limit values).
    tal::nst::KnobMeta k{
        &tal::nst::gpu::knobs::base_power_limit_oneshot, {}, {}};
    auto apply = [](double, tal::nst::KnobDone done) {
        done(tal::nst::KnobStatus::Ok);
    };
    auto post = [](std::function<void()> job) { job(); };
    ASSERT_TRUE(m.registerKnob("/gpu0/power", "xyz.Control.Power.Cap",
                               "PowerCap", k, apply, post));
    EXPECT_EQ(m.counters().knobsHeld, 1u);
    EXPECT_EQ(m.counters().knobsRegistered, 0u);
    EXPECT_EQ(m.heldKnobs(), 1u);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(fake.announceCount(), 0u);
    // The first record of the anchor path carries the identity: bound.
    feed(m, record("/gpu0/power", power, kGpu0, 300.0));
    ASSERT_TRUE(waitFor([&] { return fake.announceCount() == 1; }));
    EXPECT_EQ(m.heldKnobs(), 0u);
    EXPECT_EQ(m.counters().knobsRegistered, 1u);
    const auto a = fake.lastAnnounce();
    ASSERT_EQ(a.locators.size(), 1u);
    EXPECT_EQ(a.locators[0].index, tal::kLocatorIndexOmitted);
    EXPECT_EQ(a.locators[0].uuid[0], 0xc6); // kGpu0 as RFC 4122 bytes
    const auto views = readouts(m);
    ASSERT_EQ(views.size(), 1u);
    EXPECT_EQ(views.begin()->second.knobs.size(), 1u);
    EXPECT_EQ(views.begin()->second.deviceId, kGpu0);
}

TEST_F(Feed, HeldKnobOnAnotherPathBindsThroughAnchorPath)
{
    // The base power knob's own path is never fed; its anchor is the
    // inventory object whose records carry the identity.
    tal::nst::KnobMeta k{&tal::nst::gpu::knobs::base_power_limit_oneshot,
                         {},
                         "/inventory/GPU_0"};
    auto apply = [](double, tal::nst::KnobDone done) {
        done(tal::nst::KnobStatus::Ok);
    };
    auto post = [](std::function<void()> job) { job(); };
    ASSERT_TRUE(m.registerKnob("/control/GPU_0/Base", "xyz.Control.Power.Cap",
                               "PowerCap", k, apply, post));
    EXPECT_EQ(m.heldKnobs(), 1u);
    feed(m, record("/control/GPU_0/Base", power, kGpu0, 1.0)); // not the anchor
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 1; }));
    EXPECT_EQ(m.heldKnobs(), 1u);
    feed(m, record("/inventory/GPU_0", temp, kGpu0, 40.0));
    ASSERT_TRUE(waitFor([&] { return fake.announceCount() == 1; }));
    EXPECT_EQ(m.heldKnobs(), 0u);
    // The anchor's identity changes (swap): the knob follows it.
    feed(m, record("/inventory/GPU_0", temp, kGpu1, 41.0));
    ASSERT_TRUE(waitFor([&] { return fake.announceCount() >= 3; }));
    ASSERT_TRUE(waitFor([&] { return m.counters().rebinds == 1; }));
    ASSERT_TRUE(waitFor([&] {
        const auto views = readouts(m);
        for (const auto& [uuid, v] : views)
        {
            if (v.deviceId == kGpu1 && v.knobs.size() == 1)
            {
                return true;
            }
        }
        return false;
    }));
    for (const auto& [uuid, v] : readouts(m))
    {
        if (v.deviceId == kGpu0)
        {
            EXPECT_TRUE(v.knobs.empty());
        }
    }
}

TEST_F(Feed, HeldKnobNeverAnchoredIsCountedNotAnnounced)
{
    tal::nst::KnobMeta k{
        &tal::nst::gpu::knobs::base_power_limit_oneshot, {}, {}};
    auto apply = [](double, tal::nst::KnobDone done) {
        done(tal::nst::KnobStatus::Ok);
    };
    auto post = [](std::function<void()> job) { job(); };
    ASSERT_TRUE(m.registerKnob("/control/GPU_0/Base", "xyz.Control.Power.Cap",
                               "PowerCap", k, apply, post));
    feed(m, record("/gpu0/temp", temp, kGpu0, 40.0)); // another path
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches == 1; }));
    EXPECT_EQ(fake.announceCount(), 0u);
    EXPECT_EQ(m.counters().knobsHeld, 1u);
    EXPECT_EQ(m.counters().knobsRegistered, 0u);
    EXPECT_EQ(m.heldKnobs(), 1u);
    EXPECT_TRUE(readouts(m).begin()->second.knobs.empty());
    EXPECT_EQ(m.statistics().at("nst.knobs_held"), 1u);
    m.unregisterKnob("/control/GPU_0/Base", "xyz.Control.Power.Cap",
                     "PowerCap");
    EXPECT_EQ(m.heldKnobs(), 0u);
}

TEST_F(Feed, KnobWithIdentityBindsAtOnce)
{
    // pldmd knows the MCTP UUID at terminus creation: no hold.
    const std::string cpu = "0a1b2c3d-0000-4000-8000-00000000c0de";
    tal::nst::KnobMeta k{&tal::nst::cpu::knobs::tdp_limit_oneshot, cpu, {}};
    auto apply = [](double, tal::nst::KnobDone done) {
        done(tal::nst::KnobStatus::Ok);
    };
    auto post = [](std::function<void()> job) { job(); };
    ASSERT_TRUE(m.registerKnob("/cpu0/tdp", "xyz.Control.Power.Cap", "PowerCap",
                               k, apply, post));
    ASSERT_TRUE(waitFor([&] { return fake.announceCount() == 1; }));
    EXPECT_EQ(m.counters().knobsHeld, 0u);
    EXPECT_EQ(m.heldKnobs(), 0u);
    EXPECT_EQ(fake.lastAnnounce().type, ::nst::KnobType::CPU_POWER);
    // The knob alone keeps the device; the sensor coming and going does not
    // remove it.
    feed(m,
         record("/cpu0/temp", &tal::nst::cpu::die_temperature_avg, cpu, 50.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 1; }));
    m.unregisterTelemetry("/cpu0/temp", "xyz.openbmc_project.Sensor.Value",
                          "Value");
    ASSERT_TRUE(waitFor([&] { return fake.removes == 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(m.counters().devicesRemoved, 0u);
    EXPECT_EQ(m.counters().devices, 1u);
    // Withdrawing the knob empties the device: removed.
    m.unregisterKnob("/cpu0/tdp", "xyz.Control.Power.Cap", "PowerCap");
    ASSERT_TRUE(waitFor([&] { return m.counters().devicesRemoved == 1; }));
    EXPECT_EQ(fake.removedDevices, 1u);
}

TEST_F(Feed, RevisionFromTheDefinitionIsCheckedOnce)
{
    // A producer hot-swapped from another image carries another revision in
    // its generated constants; counted and logged once per process (C.6).
    tal::nst::Definition stale = *temp;
    stale.revision = "not-this-build";
    tal::nst::Definition stale2 = *power;
    stale2.revision = "not-this-build";
    feed(m, record("/gpu0/temp", &stale, kGpu0, 1.0));
    feed(m, record("/gpu0/power", &stale2, kGpu0, 2.0));
    feed(m, record("/gpu1/temp", &stale, kGpu1, 3.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 3; }));
    EXPECT_EQ(m.counters().revisionMismatch, 1u);
    EXPECT_EQ(m.counters().firstSightRegistered, 3u); // still streamed
    EXPECT_EQ(m.statistics().at("nst.revision_mismatch"), 1u);
}

TEST_F(Feed, MatchingRevisionIsNotAMismatch)
{
    // The generated constants carry this build's revision.
    ASSERT_NE(temp->revision, nullptr);
    feed(m, record("/gpu0/temp", temp, kGpu0, 1.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 1; }));
    EXPECT_EQ(m.counters().revisionMismatch, 0u);
}

TEST_F(Feed, UnregisterThenFirstSightOfTheSameKeyKeepsOneWireIdentity)
{
    // pldmd rebuild (D.3): destructors unregister, the same path registers
    // again under the same identity: identical wire id, no duplicate.
    feed(m,
         record("/cpu0/temp", &tal::nst::cpu::die_temperature_avg, kGpu1, 1.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches == 1; }));
    m.unregisterTelemetry("/cpu0/temp", "xyz.openbmc_project.Sensor.Value",
                          "Value");
    ASSERT_TRUE(waitFor([&] { return m.counters().devicesRemoved == 1; }));
    EXPECT_EQ(fake.removes, 1u);
    EXPECT_EQ(m.size(), 0u);
    feed(m,
         record("/cpu0/temp", &tal::nst::cpu::die_temperature_avg, kGpu1, 2.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches == 2; }));
    const auto c = m.counters();
    EXPECT_EQ(c.duplicateIdentity, 0u);
    EXPECT_EQ(c.registered, 2u);
    EXPECT_EQ(c.firstSightRegistered, 2u);
    EXPECT_EQ(c.devices, 2u); // removed and added again
    EXPECT_EQ(c.libraryRegistered, 1u);
    EXPECT_EQ(fake.acquires, 2u);
    const auto views = readouts(m);
    ASSERT_EQ(views.size(), 1u);
    EXPECT_EQ(views.begin()->second.sensorIds.size(), 1u);
}

TEST_F(Feed, LastRegistrationOfADeviceRemovesIt)
{
    feed(m, record("/gpu0/temp", temp, kGpu0, 1.0));
    feed(m, record("/gpu0/power", power, kGpu0, 2.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 2; }));
    m.unregisterTelemetry("/gpu0/temp", "xyz.openbmc_project.Sensor.Value",
                          "Value");
    ASSERT_TRUE(waitFor([&] { return fake.removes == 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(m.counters().devicesRemoved, 0u);
    EXPECT_EQ(fake.removedDevices, 0u);
    m.unregisterTelemetry("/gpu0/power", "xyz.openbmc_project.Sensor.Value",
                          "Value");
    ASSERT_TRUE(waitFor([&] { return m.counters().devicesRemoved == 1; }));
    EXPECT_EQ(fake.removedDevices, 1u);
    EXPECT_EQ(fake.removes, 2u);
    EXPECT_TRUE(readouts(m).empty());
    EXPECT_EQ(m.statistics().at("nst.devices_removed"), 1u);
}

TEST_F(Feed, RefusedFirstSightIsCountedOncePerKeyAndIdentity)
{
    // A definition the loaded database does not know: refused once, then
    // every later record of that key is a plain unregistered update (no
    // second catalog lookup, no log per record).
    tal::nst::Definition unknown = *temp;
    unknown.idOffset = 0xFFFF;
    feed(m, record("/gpu0/x", &unknown, kGpu0, 1.0));
    feed(m, record("/gpu0/x", &unknown, kGpu0, 2.0));
    EXPECT_EQ(m.counters().unmapped, 1u);
    EXPECT_EQ(m.counters().updatesUnregistered, 1u);
    // Another identity on the same key tries again.
    feed(m, record("/gpu0/x", &unknown, kGpu1, 3.0));
    EXPECT_EQ(m.counters().unmapped, 2u);
    EXPECT_EQ(m.size(), 0u);
}

// -------------------------------------- device detail per device type

// Every device's detail comes from its producer through describeDevice:
// nsmd for the GPU, SMA and processor module, pldmd for the CPU. The module
// reads nothing from D-Bus for any of them.

TEST_F(Feed, RefusedRebindLeavesTheOldRegistrationIntact)
{
    // The producer-facing calls never throw into the producer's loop.
    static_assert(noexcept(std::declval<NstModule&>().updateAggregateTelemetry(
        std::declval<std::vector<tal::TelemetryData>&>())));
    static_assert(noexcept(std::declval<NstModule&>().updateTelemetry(
        std::declval<const std::string&>(), std::declval<const std::string&>(),
        std::declval<const std::string&>(),
        std::declval<std::vector<uint8_t>&>(), uint64_t{}, 0,
        std::declval<nv::sensor_aggregation::DbusVariantType&>(),
        std::string{})));
    static_assert(noexcept(std::declval<NstModule&>().unregisterTelemetry(
        std::declval<const std::string&>(), std::declval<const std::string&>(),
        std::declval<const std::string&>())));
    static_assert(noexcept(std::declval<NstModule&>().describeDevice(
        std::string_view{}, std::declval<const tal::nst::DeviceInfo&>())));
    static_assert(noexcept(std::declval<NstModule&>().registerKnob(
        std::declval<const std::string&>(), std::declval<const std::string&>(),
        std::declval<const std::string&>(),
        std::declval<const tal::nst::KnobMeta&>(),
        std::declval<tal::nst::KnobApply>(),
        std::declval<tal::nst::LoopPost>())));
    static_assert(noexcept(std::declval<NstModule&>().unregisterKnob(
        std::declval<const std::string&>(), std::declval<const std::string&>(),
        std::declval<const std::string&>())));

    // Two keys, two devices; then the first key claims the second device's
    // identity: its wire identity is owned by the second key, so the
    // rebind is refused. The old registration stays intact (never half:
    // not erased, still streaming its own identity), the refusal is counted
    // once, and later records with the refused identity are plain drops.
    feed(m, record("/gpu0/temp", temp, kGpu0, 1.0));
    feed(m, record("/gpu1/temp", temp, kGpu1, 2.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 2; }));
    ASSERT_TRUE(waitFor([&] { return fake.adds == 2; }));
    feed(m, record("/gpu0/temp", temp, kGpu1, 3.0));
    EXPECT_EQ(m.counters().duplicateIdentity, 1u);
    EXPECT_EQ(m.counters().rebinds, 0u);
    EXPECT_EQ(m.counters().registered, 2u);
    EXPECT_EQ(m.counters().unregistered, 0u);
    EXPECT_EQ(m.size(), 2u);
    const auto reg = m.registration({"/gpu0/temp", kSensorIface, "Value"});
    ASSERT_TRUE(reg.has_value());
    EXPECT_EQ(reg->identity.value, kGpu0);
    feed(m, record("/gpu0/temp", temp, kGpu1, 4.0));
    EXPECT_EQ(m.counters().duplicateIdentity, 1u); // no second attempt
    EXPECT_EQ(m.counters().updatesUnregistered, 1u);
    // The bound identity keeps streaming through the intact registration.
    feed(m, record("/gpu0/temp", temp, kGpu0, 5.0));
    ASSERT_TRUE(waitFor([&] { return fake.adds == 3; }));
    EXPECT_EQ(m.counters().updates, 1u);
    EXPECT_EQ(m.counters().callerExceptions, 0u);
    EXPECT_EQ(fake.removes, 0u);
    EXPECT_EQ(m.counters().devicesRemoved, 0u);
}

TEST_F(Feed, LookupProbesTheRegistryWithoutCopyingTheKey)
{
    // The Key-keyed maps take a KeyView probe (heterogeneous lookup): the
    // comparator is transparent and orders a Key and a KeyView alike.
    static_assert(std::is_same_v<NstModule::KeyLess::is_transparent, void>);
    const NstModule::Key key{"/gpu0/temp", kSensorIface, "Value"};
    const NstModule::KeyView same{"/gpu0/temp", kSensorIface, "Value"};
    const NstModule::KeyView later{"/gpu0/temp", kSensorIface, "Value2"};
    const NstModule::KeyLess less;
    EXPECT_FALSE(less(key, same));
    EXPECT_FALSE(less(same, key));
    EXPECT_TRUE(less(key, later));
    EXPECT_FALSE(less(later, key));
    // Behavior: a record whose three strings are fresh buffers with equal
    // content hits the registration made by the first record.
    feed(m, record("/gpu0/temp", temp, kGpu0, 1.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 1; }));
    const std::string path = std::string("/gpu0") + "/temp";
    const std::string identity = std::string(kGpu0);
    feed(m, record(path, temp, identity, 2.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().updates == 1; }));
    EXPECT_EQ(m.counters().registered, 1u);
    EXPECT_EQ(m.counters().firstSightRegistered, 1u);
    EXPECT_EQ(m.counters().rebinds, 0u);
    EXPECT_EQ(m.size(), 1u);
}

TEST_F(Feed, DescribeBeforeFirstBindMakesTheFirstManifestCarryTheDetail)
{
    // nsmd hands the GUID and Model over after updateNsmDevice, before the
    // device goes online: the first record binds with them.
    m.describeDevice(kGpu0, tal::nst::DeviceInfo{kGpuGuid, "TBD", {}});
    feed(m, record("/gpu0/temp", temp, kGpu0, 40.0, 0, "/inv/chassis/GPU_0"));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 1; }));
    const auto d = fake.lastDetail();
    ASSERT_TRUE(d.has_value());
    EXPECT_EQ(d->type, "GPU");
    EXPECT_EQ(d->id, kGpuGuid);            // the NSM GUID, not the MCTP UUID
    EXPECT_EQ(d->model_name, "TBD");
    EXPECT_TRUE(d->serial_number.empty()); // not sent for a GPU
    EXPECT_TRUE(d->manufacturer.empty());
    EXPECT_TRUE(d->model_version.empty());
    EXPECT_TRUE(d->hw_revision.empty());
    EXPECT_EQ(fake.addSensors, 1u); // in the manifest at bind: no re-add
    EXPECT_EQ(m.counters().devicesDescribed, 1u);
    EXPECT_EQ(m.counters().detailUpdates, 0u);
    EXPECT_EQ(readouts(m).begin()->second.deviceId, kGpuGuid);
    EXPECT_EQ(m.statistics().at("nst.devices_described"), 1u);
}

TEST_F(Feed, DescribeAfterBindReAddsTheSensorsOnceAndSendsOneManifest)
{
    feed(m, record("/gpu0/temp", temp, kGpu0, 40.0));
    feed(m, record("/gpu0/power", power, kGpu0, 300.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 2; }));
    EXPECT_EQ(fake.lastDetail()->id, kGpu0); // fallback until described
    EXPECT_EQ(fake.lastDetail()->model_name, "gpu");
    // Let the registration manifest go out (its debounce handled now),
    // then count: the round at switch-on and the registration's.
    m.runManifestDebounceNowForTest();
    ASSERT_TRUE(waitFor([&] { return m.counters().manifests == 2; }));
    const auto manifestsBefore = m.counters().manifests;
    const auto addsBefore = fake.addSensors.load();
    m.describeDevice(kGpu0, tal::nst::DeviceInfo{kGpuGuid, "TBD", {}});
    ASSERT_TRUE(waitFor([&] { return m.counters().detailUpdates == 1; }));
    // Every bound sensor of the device re-added once (manifest entry
    // replaced), readings untouched ...
    EXPECT_EQ(fake.addSensors, addsBefore + 2);
    EXPECT_EQ(fake.acquires, 2u);
    EXPECT_EQ(fake.lastDetail()->id, kGpuGuid);
    EXPECT_EQ(fake.lastDetail()->model_name, "TBD");
    // ... and one manifest for the change, not one per sensor: the
    // pending debounce handled now gives one round, and nothing is
    // pending after it.
    m.runManifestDebounceNowForTest();
    ASSERT_TRUE(
        waitFor([&] { return m.counters().manifests == manifestsBefore + 1; }));
    m.runManifestDebounceNowForTest();
    ASSERT_TRUE(drained(m));
    EXPECT_EQ(m.counters().manifests, manifestsBefore + 1);
    // Both sensors in one part, carrying the described detail.
    const auto log = fake.partLog();
    ASSERT_FALSE(log.empty());
    EXPECT_EQ(log.back().ids.size(), 2u);
    EXPECT_EQ(readouts(m).begin()->second.deviceId, kGpuGuid);
}

TEST_F(Feed, DescribeWithEmptyFieldsKeepsTheCurrentValues)
{
    m.describeDevice(kModule0, tal::nst::DeviceInfo{kModule0, "PG558", {}});
    feed(m, record("/module0/temp",
                   &tal::nst::processor_module::sma_die_temperature, kModule0,
                   40.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 1; }));
    EXPECT_EQ(fake.lastDetail()->type, "Board");
    EXPECT_EQ(fake.lastDetail()->model_name, "PG558");
    // The serial alone: id and model stay.
    m.describeDevice(kModule0, tal::nst::DeviceInfo{{}, {}, kModuleSerial});
    ASSERT_TRUE(waitFor([&] { return m.counters().detailUpdates == 1; }));
    EXPECT_EQ(fake.lastDetail()->id, kModule0);
    EXPECT_EQ(fake.lastDetail()->model_name, "PG558");
    EXPECT_EQ(fake.lastDetail()->serial_number, kModuleSerial);
    // The same values again, and nothing at all: taken, nothing
    // re-announced.
    m.describeDevice(kModule0,
                     tal::nst::DeviceInfo{kModule0, "PG558", kModuleSerial});
    m.describeDevice(kModule0, tal::nst::DeviceInfo{});
    settle();
    EXPECT_EQ(m.counters().devicesDescribed, 4u);
    EXPECT_EQ(m.counters().detailUpdates, 1u);
    // A changed value re-applies.
    m.describeDevice(kModule0, tal::nst::DeviceInfo{{}, "PG558-B", {}});
    ASSERT_TRUE(waitFor([&] { return m.counters().detailUpdates == 2; }));
    EXPECT_EQ(fake.lastDetail()->model_name, "PG558-B");
    EXPECT_EQ(fake.lastDetail()->serial_number, kModuleSerial);
    // An empty identity is ignored and counted.
    m.describeDevice("", tal::nst::DeviceInfo{kGpuGuid, "TBD", {}});
    settle();
    EXPECT_EQ(m.counters().identityRefused, 1u);
    EXPECT_EQ(m.counters().devicesDescribed, 5u);
    const auto views = readouts(m);
    ASSERT_EQ(views.size(), 1u);
    EXPECT_EQ(views.begin()->second.deviceId, kModule0);
    EXPECT_EQ(views.begin()->second.serialNumber, kModuleSerial);
}

TEST_F(Feed, GpuSerialHandedOverIsNotSent)
{
    // Section 10: the GPU serial is the module serial, shared by two GPUs,
    // so it is not sent even when the producer hands it over; id and model
    // are. The processor module keeps its serial (previous test).
    m.describeDevice(kGpu0,
                     tal::nst::DeviceInfo{kGpuGuid, "TBD", "1641026000247"});
    feed(m, record("/gpu0/temp", &tal::nst::gpu::tavg, kGpu0, 42.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 1; }));
    EXPECT_EQ(fake.lastDetail()->id, kGpuGuid);
    EXPECT_EQ(fake.lastDetail()->model_name, "TBD");
    EXPECT_TRUE(fake.lastDetail()->serial_number.empty());
    // A later description with a serial changes nothing on the wire.
    m.describeDevice(kGpu0, tal::nst::DeviceInfo{{}, {}, "1641026000247"});
    settle();
    EXPECT_EQ(m.counters().detailUpdates, 0u);
    const auto views = readouts(m);
    ASSERT_EQ(views.size(), 1u);
    EXPECT_EQ(views.begin()->second.deviceId, kGpuGuid);
    EXPECT_TRUE(views.begin()->second.serialNumber.empty());
}

TEST_F(Feed, UndescribedDevicesKeepTheFallbackDetail)
{
    // Records with entity paths for every non-CPU schema and no
    // describeDevice: the fallback detail (schema name as model, identity
    // as id, no serial); the entity path is not used for anything.
    feed(m, record("/gpu0/temp", temp, kGpu0, 40.0, 0, "/inv/chassis/GPU_0"));
    feed(m, record("/sma0/temp", &tal::nst::gpu_sma::die_temperature, kSma0,
                   41.0, 0, "/inv/chassis/SMA_0"));
    feed(m, record("/module0/temp",
                   &tal::nst::processor_module::sma_die_temperature, kModule0,
                   42.0, 0, "/inv/chassis/ProcessorModule_0"));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 3; }));
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches >= 1; }));
    EXPECT_EQ(m.counters().detailUpdates, 0u);
    const auto d = fake.lastDetail(); // the module, added last
    ASSERT_TRUE(d.has_value());
    EXPECT_EQ(d->type, "Board");
    EXPECT_EQ(d->model_name, "processor_module");
    EXPECT_EQ(d->id, kModule0);
    EXPECT_TRUE(d->serial_number.empty());
    const auto views = readouts(m);
    ASSERT_EQ(views.size(), 3u);
    for (const auto& [path, view] : views)
    {
        EXPECT_TRUE(view.serialNumber.empty()) << path;
    }
}

TEST(NstModuleDetail, DescribeBeforeInitIsKeptForTheFirstBind)
{
    FakeNst fake;
    NstModule m(kCatalogue);
    m.setLibraryFactoryForTest(fake.factory());
    // Before namespaceInit there is no worker: the call is kept.
    m.describeDevice(kGpu0, tal::nst::DeviceInfo{Feed::kGpuGuid, "TBD", {}});
    EXPECT_EQ(m.counters().devicesDescribed, 1u);
    ASSERT_TRUE(initLoaded(m, "nsmd"));
    feed(m, record("/gpu0/temp", &tal::nst::gpu::tavg, kGpu0, 40.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 1; }));
    EXPECT_EQ(fake.lastDetail()->id, Feed::kGpuGuid);
    EXPECT_EQ(fake.lastDetail()->model_name, "TBD");
    EXPECT_EQ(fake.addSensors, 1u);
    EXPECT_EQ(m.counters().detailUpdates, 0u);
}

// CPU: pldmd hands the detail over like every other producer.

TEST_F(Feed, CpuDescribedByTheProducerCarriesIdSerialAndModel)
{
    // The identity is the MCTP UUID; the CPU has no Redfish UUID, so pldmd
    // hands the serial over as the id too (the amended identity rule), and
    // the serial is sent for the CPU (section 10).
    feed(m, record("/cpu0/temp", &tal::nst::cpu::die_temperature_avg, kCpu0,
                   50.0, 0, "/inv/cpu/CPU_0"));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 1; }));
    EXPECT_EQ(fake.lastDetail()->id, kCpu0); // fallback until described
    EXPECT_EQ(fake.lastDetail()->model_name, "cpu");
    EXPECT_TRUE(fake.lastDetail()->serial_number.empty());
    m.describeDevice(kCpu0,
                     tal::nst::DeviceInfo{kCpuSerial, "Vera", kCpuSerial});
    ASSERT_TRUE(waitFor([&] { return m.counters().detailUpdates == 1; }));
    const auto d = fake.lastDetail();
    ASSERT_TRUE(d.has_value());
    EXPECT_EQ(d->type, "CPU");
    EXPECT_EQ(d->model_name, "Vera");
    EXPECT_EQ(d->id, kCpuSerial);
    EXPECT_EQ(d->serial_number, kCpuSerial);
    EXPECT_TRUE(d->manufacturer.empty());
    EXPECT_TRUE(d->model_version.empty());
    EXPECT_TRUE(d->hw_revision.empty());
    const auto views = readouts(m);
    ASSERT_EQ(views.size(), 1u);
    EXPECT_EQ(views.begin()->second.deviceId, kCpuSerial);
    EXPECT_EQ(views.begin()->second.serialNumber, kCpuSerial);
    EXPECT_EQ(m.counters().devicesDescribed, 1u);
    // The second sensor of the device is added with the described detail.
    feed(m, record("/cpu0/power", &tal::nst::cpu::power, kCpu0, 90.0, 0,
                   "/inv/cpu/CPU_0"));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 2; }));
    EXPECT_EQ(fake.lastDetail()->id, kCpuSerial);
    EXPECT_EQ(fake.lastDetail()->serial_number, kCpuSerial);
    EXPECT_EQ(m.counters().detailUpdates, 1u);
}

TEST(NstModuleDetail, CpuDetailSurvivesTheDeviceAcrossARebuild)
{
    // pldmd rebuild (D.3): the device is removed with its last sensor and
    // added again; the cached detail makes the second manifest full at once
    // without a second describeDevice.
    FakeNst fake;
    NstModule m(kCatalogue);
    m.setLibraryFactoryForTest(fake.factory());
    ASSERT_TRUE(initLoaded(m, "pldmd"));
    m.describeDevice(Feed::kCpu0, tal::nst::DeviceInfo{Feed::kCpuSerial, "Vera",
                                                       Feed::kCpuSerial});
    feed(m, record("/cpu0/temp", &tal::nst::cpu::die_temperature_avg,
                   Feed::kCpu0, 50.0, 0, "/inv/cpu/CPU_0"));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 1; }));
    EXPECT_EQ(fake.lastDetail()->id, Feed::kCpuSerial);
    m.unregisterTelemetry("/cpu0/temp", Feed::kSensorIface, "Value");
    ASSERT_TRUE(waitFor([&] { return m.counters().devicesRemoved == 1; }));
    // libraryRegistered counts live readings: back to 0 after the withdrawal
    // and 1 again after the rebuild; the library saw two acquisitions.
    feed(m, record("/cpu0/temp", &tal::nst::cpu::die_temperature_avg,
                   Feed::kCpu0, 51.0, 0, "/inv/cpu/CPU_0"));
    ASSERT_TRUE(waitFor([&] { return fake.acquires == 2; }));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 1; }));
    EXPECT_EQ(m.counters().registered, 2u);
    EXPECT_EQ(fake.lastDetail()->id, Feed::kCpuSerial); // from the cache
    EXPECT_EQ(fake.lastDetail()->serial_number, Feed::kCpuSerial);
    EXPECT_EQ(fake.lastDetail()->model_name, "Vera");
    EXPECT_EQ(fake.lastDetail()->type, "CPU");
    EXPECT_EQ(readouts(m).begin()->second.deviceId, Feed::kCpuSerial);
    EXPECT_EQ(m.counters().devicesDescribed, 1u);
    EXPECT_EQ(m.counters().detailUpdates, 0u); // never re-announced
}

TEST(ProducerCost, BatchTimesAreCountedPerCall) // not Feed: TEST_F suite
{
    FakeNst fake;
    NstModule m(kCatalogue);
    m.setLibraryFactoryForTest(fake.factory());
    ASSERT_TRUE(initLoaded(m, "batches"));
    // Batches are timed while streaming only (see the next test).
    m.applyConfig(true, "udp://127.0.0.1:5000");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 1; }));
    ASSERT_TRUE(m.streaming());
    std::vector<tal::TelemetryData> batch;
    for (int i = 0; i < 20; ++i)
    {
        batch.push_back(record("/xyz/b" + std::to_string(i),
                               &tal::nst::gpu::tavg,
                               "c6064bff-8abc-438e-9652-08b2d5e993c9", 1.0));
    }
    for (int i = 0; i < 7; ++i)
    {
        m.updateAggregateTelemetry(batch);
    }
    const auto s = m.statistics();
    EXPECT_EQ(s.at("nst.batches"), 7u);
    EXPECT_EQ(s.at("nst.batch_time.le_100us") + s.at("nst.batch_time.le_1ms") +
                  s.at("nst.batch_time.le_10ms") +
                  s.at("nst.batch_time.le_100ms") +
                  s.at("nst.batch_time.gt_100ms"),
              7u);
    EXPECT_GT(s.at("nst.batch_time.max_us"), 0u);
    // A seven-batch run on an idle host sits in the first two buckets.
    EXPECT_GE(s.at("nst.batch_time.le_100us") + s.at("nst.batch_time.le_1ms"),
              1u);
    // The CPU-time histogram counts the same seven batches; a batch of 20
    // map lookups costs far less than 10 ms of CPU on any host.
    EXPECT_EQ(s.at("nst.batch_cpu.le_100us") + s.at("nst.batch_cpu.le_1ms") +
                  s.at("nst.batch_cpu.le_10ms") +
                  s.at("nst.batch_cpu.le_100ms") +
                  s.at("nst.batch_cpu.gt_100ms"),
              7u);
    EXPECT_EQ(s.at("nst.batch_cpu.le_100ms") + s.at("nst.batch_cpu.gt_100ms"),
              0u);
    EXPECT_LE(s.at("nst.batch_cpu.max_us"),
              s.at("nst.batch_time.max_us") + 100);
}

TEST(NstModuleDetail, NoDbusReadIsIssuedForAnyDevice)
{
    // The module opens one connection of its own, for the settings
    // (the only source it takes); no device detail is read from D-Bus and
    // nothing is served (the producer publishes the read-out). The
    // settings source is the only place the module accepts a bus opener,
    // so a counting opener sees every connection the module asks for.
    static_assert(
        std::is_constructible_v<NstModule, std::filesystem::path,
                                std::unique_ptr<tal::nst_settings::Source>>);
    static_assert(
        !std::is_constructible_v<NstModule, std::filesystem::path,
                                 std::unique_ptr<tal::nst_settings::Source>,
                                 std::nullptr_t>);
    FakeNst fake;
    std::atomic<unsigned> opens{0};
    NstModule m(kCatalogue,
                tal::nst_settings::makeSdbusSource([&]() -> sdbusplus::bus_t {
        ++opens;
        throw std::runtime_error("no system bus");
    }));
    m.setLibraryFactoryForTest(fake.factory());
    ASSERT_TRUE(initLoaded(m, "pldmd"));
    m.applyConfig(true, "udp://127.0.0.1:5000");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 1; }));
    // Records with entity paths for every schema, the CPU included.
    feed(m, record("/cpu0/temp", &tal::nst::cpu::die_temperature_avg,
                   Feed::kCpu0, 50.0, 0, "/inv/cpu/CPU_0"));
    feed(m, record("/cpu0/rail", &tal::nst::cpu::cpu_rail_power, Feed::kCpu0,
                   90.0, 0, "/inv/vr/VR_0"));
    feed(m, record("/gpu0/temp", &tal::nst::gpu::tavg, kGpu0, 40.0, 0,
                   "/inv/chassis/GPU_0"));
    feed(m, record("/sma0/temp", &tal::nst::gpu_sma::die_temperature,
                   Feed::kSma0, 41.0, 0, "/inv/chassis/SMA_0"));
    feed(m, record("/module0/temp",
                   &tal::nst::processor_module::sma_die_temperature,
                   Feed::kModule0, 42.0, 0, "/inv/chassis/ProcessorModule_0"));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 5; }));
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches >= 1; }));
    EXPECT_EQ(opens, 1u); // the settings source, once, at attach
    const auto stats = m.statistics();
    EXPECT_EQ(stats.count("nst.detail_reads"), 0u);
    EXPECT_EQ(stats.count("nst.detail_resolved"), 0u);
    EXPECT_EQ(stats.count("nst.detail_unresolved"), 0u);
    EXPECT_EQ(m.counters().detailUpdates, 0u);
    // Every device at its fallback detail: identity as id, no serial.
    for (const auto& [path, view] : readouts(m))
    {
        EXPECT_TRUE(view.serialNumber.empty()) << path;
        EXPECT_FALSE(view.deviceId.empty()) << path;
    }
}

// ------------------------------------------------------------ adversarial

namespace
{
/** Installs a log sink for the test and restores lg2 when the test ends,
 *  pass or fail (the sink is process-wide). */
struct LogSinkGuard
{
    explicit LogSinkGuard(NstModule::LogSink sink)
    {
        NstModule::setLogSinkForTest(std::move(sink));
    }
    ~LogSinkGuard()
    {
        NstModule::setLogSinkForTest({});
    }
};

/** The first `n` active gpu definitions: `n` distinct wire ids under one
 *  identity, so ten keys of one device never collide. */
static std::vector<const Definition*> gpuDefinitions(size_t n)
{
    std::vector<const Definition*> out;
    for (const auto& row : tal::nst::rows)
    {
        if (row.active &&
            row.definition.schemaId == tal::nst::gpu::info.schemaId)
        {
            out.push_back(&row.definition);
            if (out.size() == n)
            {
                break;
            }
        }
    }
    return out;
}

/** A producer thread feeding updateAggregateTelemetry at full speed:
 *  batches of 50 records over 8 keys and 3 identities, every 7th record
 *  rc != 0, every 11th with an empty identity, key 0 moving to the third
 *  identity once `swap` is set. Each call's wall time is measured; any
 *  exception that escapes the (noexcept) call is counted. */
struct AdversarialProducer
{
    // The GPU schema has seven active rows: one key per row.
    static constexpr size_t kKeys = 7;
    static constexpr size_t kBatch = 50;
    static constexpr const char* kThird =
        "3a1f4e9c-1111-4000-8000-0000000000aa";

    NstModule& m;
    std::vector<const Definition*> defs = gpuDefinitions(kKeys);
    std::vector<std::string> paths;
    std::atomic<bool> stop{false};
    std::atomic<bool> swap{false};
    std::atomic<uint64_t> fed{0};
    std::atomic<uint64_t> calls{0};
    std::atomic<uint64_t> exceptions{0};
    std::atomic<int64_t> maxCallUs{0};
    std::thread thread;
    /** True on a producer thread only: lets a log sink tell the producer
     *  from the module's worker. */
    static inline thread_local bool onProducerThread = false;

    explicit AdversarialProducer(NstModule& module) : m(module)
    {
        for (size_t k = 0; k < kKeys; ++k)
        {
            paths.push_back("/adv/k" + std::to_string(k));
        }
    }
    ~AdversarialProducer()
    {
        join();
    }
    void start()
    {
        thread = std::thread([this] { run(); });
    }
    void join()
    {
        stop = true;
        if (thread.joinable())
        {
            thread.join();
        }
    }
    std::chrono::milliseconds maxCall() const
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::microseconds(maxCallUs.load()));
    }

  private:
    void run()
    {
        onProducerThread = true;
        const std::array<const char*, 3> ids{kGpu0, kGpu1, kThird};
        std::vector<tal::TelemetryData> batch;
        uint64_t n = 0;
        while (!stop)
        {
            batch.clear();
            for (size_t i = 0; i < kBatch; ++i, ++n)
            {
                const size_t k = n % kKeys;
                size_t idx = k % 3;
                if (k == 0 && swap)
                {
                    idx = 2;
                }
                std::string_view id = ids[idx];
                if (n % 11 == 0)
                {
                    id = {};
                }
                batch.push_back(record(paths[k], defs[k], id,
                                       static_cast<double>(n),
                                       n % 7 == 0 ? 1 : 0));
            }
            const auto t0 = std::chrono::steady_clock::now();
            try
            {
                m.updateAggregateTelemetry(batch);
            }
            catch (...)
            {
                ++exceptions;
            }
            const auto us =
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0)
                    .count();
            int64_t seen = maxCallUs.load();
            while (us > seen && !maxCallUs.compare_exchange_weak(seen, us))
            {}
            fed += batch.size();
            ++calls;
        }
    }
};

/** Every outcome a record can have in updateRecord, summed: each record
 *  ends in exactly one of these counters (a refused first sight or rebind
 *  is counted by the refusal counters). */
static uint64_t recordOutcomes(const NstModule::Counters& c)
{
    return c.updates + c.updatesNotReady + c.updatesUnregistered +
           c.nanSkipped + c.updatesNoIdentity + c.acceptedBeforeCatalogue +
           c.callerExceptions + c.duplicateIdentity + c.unmapped +
           c.identityRefused;
}
} // namespace

TEST(Adversarial, ProducerIsNeverBlockedOrThrownAtByALibraryThatMisbehaves)
{
    // The library throws, refuses and hangs (200 ms inside the call, on
    // the worker) while a producer feeds at full speed: no exception reaches
    // the producer, no call waits on the library, and the counters account
    // for every record fed. The "never waits" proof is deterministic: with
    // the fake holding the worker inside a library call, a producer call
    // made from this thread returns while the worker is still held. The
    // slowest call is recorded as a diagnostic, not asserted: a healthy
    // thread can be descheduled for longer than any bound on a loaded box.
    constexpr int kHangMs = 200;
    FakeNst fake; // before the module: outlives it
    NstModule m(kCatalogue);
    m.setLibraryFactoryForTest(fake.factory());
    ASSERT_TRUE(initLoaded(m, "nsmd"));
    m.applyConfig(true, "udp://127.0.0.1:5000");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 1; }));
    ASSERT_TRUE(m.streaming());

    AdversarialProducer producer(m);
    ASSERT_EQ(producer.defs.size(), AdversarialProducer::kKeys);
    producer.start();
    const auto phase = [](int ms) {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    };
    phase(60); // healthy: the eight keys register and stream
    // throws
    fake.addSensorThrows = true;
    fake.acquireThrows = true;
    fake.addValueThrows = true;
    fake.dispatchThrows = true;
    phase(50);
    fake.addSensorThrows = false;
    fake.acquireThrows = false;
    fake.addValueThrows = false;
    fake.dispatchThrows = false;
    // refusals (null / false)
    fake.acquireFails = true;
    fake.dispatchOk = false;
    phase(40);
    producer.swap = true; // key 0 moves to another device mid-run
    fake.acquireFails = false;
    fake.dispatchOk = true;
    // hangs on the worker
    fake.addSensorHangMs = kHangMs;
    fake.acquireHangMs = kHangMs;
    fake.addValueHangMs = kHangMs;
    fake.dispatchHangMs = kHangMs;
    // The worker is held inside the library; a producer call completes
    // meanwhile and the worker is still inside when it returns.
    fake.hold = true;
    ClearOnExit unhold{fake.hold};
    ASSERT_TRUE(waitFor([&] { return fake.inHang.load() > 0; }));
    {
        std::vector<tal::TelemetryData> batch{
            record("/adv/k1", producer.defs[1], kGpu1, 1.0)};
        m.updateAggregateTelemetry(batch);
    }
    EXPECT_GT(fake.inHang.load(), 0u);
    fake.hold = false;
    phase(100);
    fake.addSensorHangMs = 0;
    fake.acquireHangMs = 0;
    fake.addValueHangMs = 0;
    fake.dispatchHangMs = 0;
    phase(50); // healthy again
    producer.join();

    EXPECT_EQ(producer.exceptions, 0u);
    EXPECT_GT(producer.calls, 10u);
    RecordProperty("slowest_call_ms", producer.maxCall().count());
    RecordProperty("calls", static_cast<int64_t>(producer.calls.load()));
    // Let the worker finish what the hang left queued (it may still be
    // inside a 200 ms sleep), then the module must be whole: every record
    // fed is accounted for, nothing was refused at registration, the
    // statistics snapshot is readable.
    ASSERT_TRUE(drained(m, std::chrono::seconds(5)));
    const auto c = m.counters();
    // + the one record fed from this thread while the worker was held
    EXPECT_EQ(recordOutcomes(c), producer.fed.load() + 1u);
    EXPECT_EQ(c.duplicateIdentity + c.unmapped + c.identityRefused, 0u);
    EXPECT_EQ(c.callerExceptions, 0u);
    EXPECT_GE(c.registered, AdversarialProducer::kKeys);
    EXPECT_EQ(c.rebinds, 1u);
    EXPECT_GT(c.updatesNoIdentity, 0u);
    EXPECT_GT(c.nanSkipped, 0u);
    EXPECT_GT(c.updates, 0u);
    const auto stats = m.statistics();
    EXPECT_EQ(stats.at("nst.caller_exceptions"), 0u);
    EXPECT_EQ(stats.at("nst.updates") + stats.at("nst.updates_not_ready") +
                  stats.at("nst.updates_unregistered") +
                  stats.at("nst.nan_skipped") +
                  stats.at("nst.updates_no_identity") +
                  stats.at("nst.accepted_before_catalogue") +
                  stats.at("nst.caller_exceptions") +
                  stats.at("nst.duplicate_identity") +
                  stats.at("nst.unmapped") + stats.at("nst.identity_refused"),
              producer.fed.load() + 1u);
    EXPECT_FALSE(readouts(m).empty());
    // The hang modes are off: the destructor's join completes below.
}

TEST(Adversarial, BlockedLoggingNeverHoldsTheProducerLock)
{
    // Every log line the worker writes (catalog loaded, a held
    // registration refused, libnst ready, config applied, device
    // registered, sensor registered, device described) goes through a sink
    // that blocks 150 ms. A producer feeding meanwhile must never wait on
    // one: its own refusal lines are composed under the lock and written
    // after it, and the worker never logs under mutex_. The proof is
    // deterministic: the sink holds the worker's first line until the test
    // releases it, and a producer call from this thread returns while the
    // worker is still inside the sink. The sink blocks fully for the first
    // eight lines and briefly afterwards to keep the test short; the
    // slowest producer call is recorded as a diagnostic, not asserted.
    constexpr auto kBlock = std::chrono::milliseconds(150);
    const std::thread::id testThread = std::this_thread::get_id();
    std::atomic<bool> holdSink{true};
    std::atomic<unsigned> inSink{0};
    std::atomic<unsigned> sunk{0};
    std::atomic<unsigned> errors{0};
    LogSinkGuard guard([&](bool error, std::string_view) {
        const unsigned n = ++sunk;
        errors += error ? 1 : 0;
        // Only the worker is held and counted: a line the producer thread
        // writes (a refusal, after its lock) must not stand in for it.
        if (std::this_thread::get_id() != testThread &&
            !AdversarialProducer::onProducerThread)
        {
            ++inSink;
            while (holdSink)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            --inSink;
        }
        std::this_thread::sleep_for(n <= 8 ? kBlock
                                           : std::chrono::milliseconds(5));
    });
    FakeNst fake;
    NstModule m(kCatalogue);
    Gate gate; // after the module: destroyed first
    AdversarialProducer producer(m);
    // After the module and the producer, so it goes first on any exit:
    // the sink is released before they join threads that may be held in it.
    ClearOnExit unhold{holdSink};
    m.setLibraryFactoryForTest(fake.factory());
    m.setCatalogueLoaderForTest(
        [released = gate.released](const std::filesystem::path& p) {
        released.wait();
        return ::nst::SchemaDatabase::Load(p.string());
    });
    ASSERT_TRUE(m.namespaceInit("nsmd"));
    ASSERT_EQ(m.catalogueState(), NstModule::CatalogueState::Loading);
    // Held while the catalog loads and refused by it (unknown schema):
    // the worker emits that deferred warning after its lock.
    SensorMeta bad;
    bad.identity = Identity{Identity::Tier::DeviceUuid, kGpu1};
    bad.definition = Definition{0x0FFFFFFEu, 1};
    ASSERT_TRUE(m.registerTelemetry("/held/bad", "i", "Value", bad));
    EXPECT_EQ(m.counters().acceptedBeforeCatalogue, 1u);

    producer.start();
    gate.open(); // the worker loads, maps, logs (held in the sink)
    ASSERT_TRUE(waitFor([&] { return inSink.load() > 0; }));
    // The worker is inside a log line; a producer call from this thread
    // completes meanwhile and the worker is still inside when it returns.
    feed(m, record("/held/live", producer.defs[1], AdversarialProducer::kThird,
                   1.0));
    EXPECT_GT(inSink.load(), 0u);
    holdSink = false;
    ASSERT_TRUE(waitFor([&] {
        return m.catalogueState() == NstModule::CatalogueState::Loaded;
    }, std::chrono::seconds(5)));
    m.applyConfig(true, "udp://127.0.0.1:5000"); // config applied (blocked)
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 1; },
                        std::chrono::seconds(10)));
    // devices registered, sensors registered: one blocked line each
    ASSERT_TRUE(waitFor([&] {
        return m.counters().libraryRegistered >= AdversarialProducer::kKeys;
    }, std::chrono::seconds(15)));
    m.describeDevice(kGpu0, tal::nst::DeviceInfo{Feed::kGpuGuid, "TBD", {}});
    ASSERT_TRUE(waitFor([&] { return m.counters().detailUpdates == 1; },
                        std::chrono::seconds(10)));
    producer.join();

    EXPECT_GE(sunk, 8u);
    EXPECT_EQ(errors, 0u); // the refusal is a warning, nothing failed
    EXPECT_EQ(producer.exceptions, 0u);
    EXPECT_GT(producer.calls, 10u);
    RecordProperty("slowest_call_ms", producer.maxCall().count());
    RecordProperty("blocked_lines", static_cast<int64_t>(sunk.load()));
    const auto c = m.counters();
    EXPECT_EQ(c.unmapped, 1u); // the held registration, refused at the load
    EXPECT_EQ(c.callerExceptions, 0u);
    // + the bad registration: held (accepted_before_catalogue) and refused
    // at the load (unmapped), + the one record fed from this thread
    EXPECT_EQ(recordOutcomes(c), producer.fed.load() + 3u);
    EXPECT_EQ(c.registered, AdversarialProducer::kKeys + 1u);
}

// ------------------------------------------- knob refusals, one per reason

/** Every module log line while the test runs (the sink is process-wide):
 *  a refusal writes "knob <path> <interface> <property> refused: <reason>"
 *  on the worker thread, or on the caller's thread when there is no worker
 *  yet (Unloaded). */
struct KnobRefusalLog
{
    std::mutex mutex;
    std::vector<std::string> lines;
    LogSinkGuard guard{[this](bool, std::string_view text) {
        std::lock_guard<std::mutex> lock(mutex);
        lines.emplace_back(text);
    }};
    bool has(std::string_view needle)
    {
        std::lock_guard<std::mutex> lock(mutex);
        for (const auto& l : lines)
        {
            if (l.find(needle) != std::string::npos)
            {
                return true;
            }
        }
        return false;
    }
    bool seen(std::string_view needle)
    {
        return waitFor([&] { return has(needle); });
    }
};

TEST_F(Knobs, RefusalNoApplyIsCountedAndLoggedByReason)
{
    KnobRefusalLog log;
    EXPECT_FALSE(m.registerKnob("/gpu0", "i", "P", meta(), {}, inlinePost()));
    const auto c = m.counters();
    EXPECT_EQ(c.knobsRefusedNoApply, 1u);
    EXPECT_EQ(c.knobsRefused, 1u);
    EXPECT_EQ(m.statistics().at("nst.knobs_refused.no_apply"), 1u);
    EXPECT_TRUE(log.seen("knob /gpu0 i P refused: no_apply"));
    EXPECT_EQ(c.knobsRegistered, 0u);
}

TEST_F(Knobs, RefusalNoPostIsCountedAndLoggedByReason)
{
    KnobRefusalLog log;
    EXPECT_FALSE(m.registerKnob("/gpu0", "i", "P", meta(), apply(), {}));
    const auto c = m.counters();
    EXPECT_EQ(c.knobsRefusedNoPost, 1u);
    EXPECT_EQ(c.knobsRefused, 1u);
    EXPECT_EQ(m.statistics().at("nst.knobs_refused.no_post"), 1u);
    EXPECT_TRUE(log.seen("knob /gpu0 i P refused: no_post"));
}

TEST_F(Knobs, RefusalNoDefinitionIsCountedAndLoggedByReason)
{
    KnobRefusalLog log;
    tal::nst::KnobMeta noDefinition;
    noDefinition.identity = kGpu0;
    EXPECT_FALSE(
        m.registerKnob("/gpu0", "i", "P", noDefinition, apply(), inlinePost()));
    const auto c = m.counters();
    EXPECT_EQ(c.knobsRefusedNoDefinition, 1u);
    EXPECT_EQ(c.knobsRefused, 1u);
    EXPECT_EQ(m.statistics().at("nst.knobs_refused.no_definition"), 1u);
    EXPECT_TRUE(log.seen("knob /gpu0 i P refused: no_definition"));
}

TEST(NstModuleKnobRefusals, NoCatalogueIsCountedAndLoggedByReason)
{
    KnobRefusalLog log;
    tal::nst::KnobMeta meta;
    meta.definition = &tal::nst::gpu::knobs::base_power_limit_oneshot;
    meta.identity = kGpu0;
    const auto apply = [](double, tal::nst::KnobDone done) {
        done(tal::nst::KnobStatus::Ok);
    };
    const auto post = [](std::function<void()> job) { job(); };

    // Unloaded: before namespaceInit there is no worker; the line is
    // written by the caller after the lock, so it is there at once.
    NstModule unloaded(kCatalogue);
    EXPECT_FALSE(unloaded.registerKnob("/gpu0", "i", "P", meta, apply, post));
    EXPECT_EQ(unloaded.counters().knobsRefusedNoCatalogue, 1u);
    EXPECT_EQ(unloaded.counters().knobsRefused, 1u);
    EXPECT_TRUE(log.has("knob /gpu0 i P refused: no_catalogue"));

    // Missing: the worker could not read the file; the line is written on
    // the worker.
    NstModule missing("fixtures/does-not-exist.json");
    ASSERT_TRUE(missing.namespaceInit("nsmd"));
    ASSERT_TRUE(waitFor([&] {
        return missing.catalogueState() == NstModule::CatalogueState::Missing;
    }));
    EXPECT_FALSE(missing.registerKnob("/gpu1", "i", "Q", meta, apply, post));
    EXPECT_EQ(missing.counters().knobsRefusedNoCatalogue, 1u);
    EXPECT_EQ(missing.statistics().at("nst.knobs_refused.no_catalogue"), 1u);
    EXPECT_TRUE(log.seen("knob /gpu1 i Q refused: no_catalogue"));
}

TEST_F(Knobs, RefusalSchemaUnknownIsCountedAndLoggedByReason)
{
    KnobRefusalLog log;
    static constexpr tal::nst::KnobDefinition bogus{
        0x0FFFFFFF, "bogus", tal::nst::KnobType::GPUPower, true, ""};
    EXPECT_FALSE(
        m.registerKnob("/gpu0", "i", "P", meta(bogus), apply(), inlinePost()));
    const auto c = m.counters();
    EXPECT_EQ(c.knobsRefusedSchemaUnknown, 1u);
    EXPECT_EQ(c.knobsRefused, 1u);
    EXPECT_EQ(m.statistics().at("nst.knobs_refused.schema_unknown"), 1u);
    EXPECT_TRUE(log.seen("knob /gpu0 i P refused: schema_unknown"));
    EXPECT_EQ(c.knobsRegistered, 0u);
}

// IdentityCollision (a second identity whose 62-bit SHA-256 digest equals a
// claimed one) cannot be constructed in a test; its counter and statistics
// name are covered by StatisticsSnapshotNamesEveryCounter, the path by
// mapKnobLocked.

TEST_F(Knobs, RefusalLocatorTakenIsCountedAndLoggedByReason)
{
    KnobRefusalLog log;
    // Two keys for one (device, type, omitted index): the module maps both,
    // the knob core refuses the second on the worker.
    ASSERT_TRUE(
        m.registerKnob("/gpu0", "i", "A", meta(), apply(), inlinePost()));
    ASSERT_TRUE(
        m.registerKnob("/gpu0", "i", "B", meta(), apply(), inlinePost()));
    ASSERT_TRUE(
        waitFor([&] { return m.counters().knobsRefusedLocatorTaken == 1; }));
    const auto c = m.counters();
    EXPECT_EQ(c.knobsRefused, 1u);
    EXPECT_EQ(c.knobsRegistered, 2u);
    EXPECT_EQ(c.failures, 1u); // still a registration failure
    EXPECT_EQ(m.statistics().at("nst.knobs_refused.locator_taken"), 1u);
    EXPECT_TRUE(log.seen("knob /gpu0 i B refused: locator_taken"));
    EXPECT_EQ(fake.announceCount(), 1u);
}

TEST_F(Knobs, RefusalBusyIsCountedAndLoggedByReason)
{
    KnobRefusalLog log;
    // A setter that holds the request open until the test releases it.
    std::promise<tal::nst::KnobDone> held;
    auto heldDone = held.get_future();
    tal::nst::KnobApply holding = [&](double, tal::nst::KnobDone done) {
        held.set_value(std::move(done));
    };
    ASSERT_TRUE(
        m.registerKnob("/gpu0", "i", "P", meta(), holding, inlinePost()));
    ASSERT_TRUE(waitFor([&] { return fake.announceCount() == 1; }));
    const auto a = fake.lastAnnounce();
    ASSERT_EQ(a.locators.size(), 1u);
    // As the library's actuation thread: the request is in flight until
    // the setter's done fires.
    auto request = std::async(
        std::launch::async, [&] { return a.callback(a.locators[0], 300.0f); });
    ASSERT_EQ(heldDone.wait_for(std::chrono::seconds(2)),
              std::future_status::ready);
    auto done = heldDone.get();

    // The same key again, same identity, while its request is in flight:
    // the module maps the replacement, the knob core keeps the busy knob
    // and answers Busy.
    ASSERT_TRUE(
        m.registerKnob("/gpu0", "i", "P", meta(), apply(), inlinePost()));
    ASSERT_TRUE(waitFor([&] { return m.counters().knobsRefusedBusy == 1; }));
    const auto c = m.counters();
    EXPECT_EQ(c.knobsRefused, 1u);
    EXPECT_EQ(m.statistics().at("nst.knobs_refused.busy"), 1u);
    EXPECT_TRUE(log.seen("knob /gpu0 i P refused: busy"));
    const auto k = m.knobCounters();
    ASSERT_TRUE(k.has_value());
    EXPECT_EQ(k->refusedBusyRegistration, 1u);

    // The in-flight request still completes on the old knob.
    done(tal::nst::KnobStatus::Ok);
    ASSERT_EQ(request.wait_for(std::chrono::seconds(2)),
              std::future_status::ready);
    EXPECT_EQ(request.get(), ::nst::ActuationStatus::OK);
    EXPECT_EQ(fake.announceCount(), 1u); // nothing re-announced
}

// -------------------------------------------------- device read-out

/** The producer's loop poster as a test double. The module hands each
 *  change callback to post() on its worker thread; the test thread runs the
 *  queued jobs with run(), standing in for the producer's loop. Records
 *  which thread called post() and which thread ran the callback. */
struct ReadoutSink
{
    /** What the callbacks touch. They hold it by shared pointer, not the
     *  sink: a test that returns early on a failed assertion destroys its
     *  sink before the fixture stops the module's worker, and a callback
     *  still in flight must not reach a destroyed object. A queued job
     *  holds the callback and so this state; the sink's destructor drops
     *  the queue and closes it, so the state does not keep itself alive. */
    struct State
    {
        std::mutex mutex;
        bool closed = false; // under mutex: the sink is gone
        std::deque<std::function<void()>> jobs;
        std::set<std::thread::id> postThreads;
        std::atomic<unsigned> posts{0};
        std::atomic<bool> postThrows{false};
        // written by the callback, read by the test thread: both run on it
        std::vector<std::pair<tal::nst::DeviceReadout, bool>> events;
        std::thread::id callbackThread;
    };
    std::shared_ptr<State> state = std::make_shared<State>();
    std::atomic<unsigned>& posts = state->posts;
    std::atomic<bool>& postThrows = state->postThrows;
    std::vector<std::pair<tal::nst::DeviceReadout, bool>>& events =
        state->events;
    std::thread::id& callbackThread = state->callbackThread;

    ReadoutSink() = default;
    ReadoutSink(const ReadoutSink&) = delete;
    ReadoutSink& operator=(const ReadoutSink&) = delete;
    ~ReadoutSink()
    {
        std::deque<std::function<void()>> dropped;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->closed = true;
            dropped.swap(state->jobs);
        }
        // destroyed here, outside the lock
    }

    /** `probe` non-null: post() takes the module's lock through
     *  statistics() first, so a post made under mutex_ would deadlock and
     *  the test would time out instead of passing. */
    tal::nst::LoopPost post(NstModule* probe = nullptr)
    {
        return [s = state, probe](std::function<void()> job) {
            if (probe != nullptr)
            {
                (void)probe->statistics();
            }
            if (s->postThrows)
            {
                throw std::runtime_error("producer loop gone");
            }
            std::lock_guard<std::mutex> lock(s->mutex);
            s->postThreads.insert(std::this_thread::get_id());
            if (!s->closed)
            {
                s->jobs.push_back(std::move(job));
            }
            ++s->posts;
        };
    }
    tal::nst::DeviceReadoutChanged callback()
    {
        return
            [s = state](const tal::nst::DeviceReadout& readout, bool removed) {
            s->callbackThread = std::this_thread::get_id();
            s->events.emplace_back(readout, removed);
        };
    }
    /** Test thread: run every job posted so far; returns how many. */
    size_t run()
    {
        std::deque<std::function<void()>> pending;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            pending.swap(state->jobs);
        }
        for (auto& job : pending)
        {
            job();
        }
        return pending.size();
    }
    std::set<std::thread::id> threadsThatPosted()
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        return state->postThreads;
    }
};

static const std::chrono::milliseconds kReadoutSettle =
    NstModule::kManifestDebounce + std::chrono::milliseconds(300);

TEST_F(Feed, ReadoutSnapshotListsTheDeviceWithItsSensorsKnobsAndDetail)
{
    m.describeDevice(kGpu0, tal::nst::DeviceInfo{kGpuGuid, "TBD", {}});
    feed(m, record("/gpu0/power", power, kGpu0, 300.0));
    feed(m, record("/gpu0/temp", temp, kGpu0, 40.0));
    ASSERT_TRUE(m.registerKnob(
        "/gpu0", "xyz.Control.Power.Cap", "PowerCap", Knobs::meta(),
        [](double, tal::nst::KnobDone done) { done(tal::nst::KnobStatus::Ok); },
        Knobs::inlinePost()));
    ASSERT_TRUE(waitFor([&] {
        return m.counters().libraryRegistered == 2 && fake.announceCount() == 1;
    }));
    const auto devices = m.nstDevices();
    ASSERT_EQ(devices.size(), 1u);
    const tal::nst::DeviceReadout& d = devices[0];
    EXPECT_EQ(d.identity, kGpu0);
    EXPECT_EQ(d.schemaId, tal::nst::gpu::schema_id);
    EXPECT_EQ(d.deviceUuidv8,
              NstModule::urnUuidString(tal::nst::gpu::schema_id,
                                       nst_identity::deviceIdFromUuid(kGpu0)));
    EXPECT_EQ(d.deviceId, kGpuGuid); // DeviceDetail.id: the Redfish join key
    EXPECT_TRUE(d.serialNumber.empty()); // a GPU sends no serial
    EXPECT_EQ(d.catalogueRevision, tal::nst::catalogue_revision);
    // every registered sensor, sorted; slot 0, so the id is the offset
    std::vector<int32_t> expected{static_cast<int32_t>(temp->idOffset),
                                  static_cast<int32_t>(power->idOffset)};
    std::sort(expected.begin(), expected.end());
    EXPECT_EQ(d.sensorIds, expected);
    ASSERT_EQ(d.knobs.size(), 1u);
    EXPECT_EQ(d.knobs[0].type, "GPUPower");
    EXPECT_EQ(d.knobs[0].locatorIndex, tal::kLocatorIndexOmitted);
    // by identity, the producer's own key
    const auto one = m.nstDevice(kGpu0);
    ASSERT_TRUE(one.has_value());
    EXPECT_EQ(*one, d);
    EXPECT_FALSE(m.nstDevice(kGpu1).has_value());
    EXPECT_FALSE(m.nstDevice("").has_value());
}

TEST_F(Feed, SubscribeReplaysEveryCurrentDevice)
{
    feed(m, record("/gpu0/temp", temp, kGpu0, 40.0));
    feed(m, record("/gpu1/temp", temp, kGpu1, 41.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 2; }));
    ReadoutSink sink;
    m.onNstDeviceChanged(sink.callback(), sink.post());
    ASSERT_TRUE(waitFor([&] { return sink.posts == 2; }));
    std::this_thread::sleep_for(kReadoutSettle);
    EXPECT_EQ(sink.posts, 2u); // the manifest refresh adds nothing: unchanged
    EXPECT_EQ(sink.run(), 2u);
    ASSERT_EQ(sink.events.size(), 2u);
    std::set<std::string> identities;
    for (const auto& [readout, removed] : sink.events)
    {
        EXPECT_FALSE(removed);
        EXPECT_EQ(readout.sensorIds.size(), 1u);
        EXPECT_EQ(readout.schemaId, tal::nst::gpu::schema_id);
        identities.insert(readout.identity);
    }
    EXPECT_EQ(identities, (std::set<std::string>{kGpu0, kGpu1}));
    EXPECT_EQ(m.statistics().at("nst.readout_callbacks"), 2u);
    EXPECT_EQ(m.statistics().at("nst.readout_post_failed"), 0u);
}

TEST_F(Feed, DeviceAppearingYieldsOneCallbackWithCompleteLists)
{
    ReadoutSink sink;
    m.onNstDeviceChanged(sink.callback(), sink.post());
    settle();
    EXPECT_EQ(sink.posts, 0u); // nothing to replay
    std::vector<tal::TelemetryData> batch{
        record("/gpu0/temp", temp, kGpu0, 40.0),
        record("/gpu0/power", power, kGpu0, 300.0)};
    m.updateAggregateTelemetry(batch);
    ASSERT_TRUE(waitFor([&] { return sink.posts == 1; }));
    std::this_thread::sleep_for(kReadoutSettle);
    EXPECT_EQ(sink.posts, 1u); // one per device, not one per sensor
    ASSERT_EQ(sink.run(), 1u);
    ASSERT_EQ(sink.events.size(), 1u);
    EXPECT_FALSE(sink.events[0].second);
    EXPECT_EQ(sink.events[0].first.identity, kGpu0);
    EXPECT_EQ(sink.events[0].first.sensorIds.size(), 2u);
    // a change of the registrations: one more callback, the new full list
    m.unregisterTelemetry("/gpu0/temp", kSensorIface, "Value");
    ASSERT_TRUE(waitFor([&] { return sink.posts == 2; }));
    ASSERT_EQ(sink.run(), 1u);
    ASSERT_EQ(sink.events.size(), 2u);
    EXPECT_FALSE(sink.events[1].second);
    ASSERT_EQ(sink.events[1].first.sensorIds.size(), 1u);
    EXPECT_EQ(sink.events[1].first.sensorIds[0],
              static_cast<int32_t>(power->idOffset));
    EXPECT_EQ(m.statistics().at("nst.readout_callbacks"), 2u);
}

TEST_F(Feed, DetailChangeYieldsOneCallbackWithTheNewDeviceId)
{
    ReadoutSink sink;
    m.onNstDeviceChanged(sink.callback(), sink.post());
    feed(m, record("/gpu0/temp", temp, kGpu0, 40.0));
    ASSERT_TRUE(waitFor([&] { return sink.posts == 1; }));
    ASSERT_EQ(sink.run(), 1u);
    EXPECT_EQ(sink.events[0].first.deviceId, kGpu0); // fallback: identity
    m.describeDevice(kGpu0, tal::nst::DeviceInfo{kGpuGuid, "TBD", {}});
    ASSERT_TRUE(waitFor([&] { return sink.posts == 2; }));
    std::this_thread::sleep_for(kReadoutSettle);
    EXPECT_EQ(sink.posts, 2u);
    ASSERT_EQ(sink.run(), 1u);
    EXPECT_FALSE(sink.events[1].second);
    EXPECT_EQ(sink.events[1].first.deviceId, kGpuGuid);
    EXPECT_EQ(sink.events[1].first.sensorIds.size(), 1u);
}

/** A record as `record()` builds it, with the producer's period stated. */
static tal::TelemetryData periodRecord(const std::string& path,
                                       const tal::nst::Definition* def,
                                       std::string_view identity, double value,
                                       uint32_t periodMs)
{
    tal::TelemetryData d = record(path, def, identity, value);
    d.periodMs = periodMs;
    return d;
}

TEST_F(Feed, ReadoutCarriesThePeriodTheProducerStatedBesideEachSensorId)
{
    // The registry is ordered by path: the larger id gets the path that
    // sorts first, so the read-out must reorder and is seen to keep each
    // period beside its own id.
    const bool tempFirst = temp->idOffset < power->idOffset;
    feed(m, periodRecord(tempFirst ? "/gpu0/a" : "/gpu0/b", power, kGpu0, 300.0,
                         30000));
    feed(m, periodRecord(tempFirst ? "/gpu0/b" : "/gpu0/a", temp, kGpu0, 40.0,
                         150));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 2; }));
    const auto d = m.nstDevice(kGpu0);
    ASSERT_TRUE(d.has_value());
    ASSERT_EQ(d->sensorIds.size(), 2u);
    ASSERT_EQ(d->sensorPeriodsMs.size(), 2u);
    EXPECT_EQ(d->sensorIds[tempFirst ? 0 : 1],
              static_cast<int32_t>(temp->idOffset));
    EXPECT_EQ(d->sensorPeriodsMs[tempFirst ? 0 : 1], 150u);
    EXPECT_EQ(d->sensorIds[tempFirst ? 1 : 0],
              static_cast<int32_t>(power->idOffset));
    EXPECT_EQ(d->sensorPeriodsMs[tempFirst ? 1 : 0], 30000u);
    // the registration keeps it too
    const auto meta = m.registration(NstModule::Key{
        tempFirst ? "/gpu0/b" : "/gpu0/a", kSensorIface, "Value"});
    ASSERT_TRUE(meta.has_value());
    EXPECT_EQ(meta->periodMs, 150u);
}

TEST_F(Feed, ARecordWithoutAPeriodReportsZero)
{
    // a producer built before the field existed: eight-field records
    feed(m, record("/gpu0/temp", temp, kGpu0, 40.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 1; }));
    const auto d = m.nstDevice(kGpu0);
    ASSERT_TRUE(d.has_value());
    EXPECT_EQ(d->sensorPeriodsMs, (std::vector<uint32_t>{0}));
}

TEST_F(Feed, APeriodChangeYieldsOneCallbackAndKeepsTheRegistration)
{
    ReadoutSink sink;
    m.onNstDeviceChanged(sink.callback(), sink.post());
    feed(m, periodRecord("/gpu0/temp", temp, kGpu0, 40.0, 30000));
    ASSERT_TRUE(waitFor([&] { return sink.posts == 1; }));
    ASSERT_EQ(sink.run(), 1u);
    EXPECT_EQ(sink.events[0].first.sensorPeriodsMs,
              (std::vector<uint32_t>{30000}));
    const auto registered = m.counters().registered;
    // same key, same identity, another period: the sensor moved to the
    // producer's fast loop
    feed(m, periodRecord("/gpu0/temp", temp, kGpu0, 41.0, 150));
    ASSERT_TRUE(waitFor([&] { return sink.posts == 2; }));
    // the same period again: nothing more to tell
    feed(m, periodRecord("/gpu0/temp", temp, kGpu0, 42.0, 150));
    std::this_thread::sleep_for(kReadoutSettle);
    EXPECT_EQ(sink.posts, 2u);
    ASSERT_EQ(sink.run(), 1u);
    EXPECT_FALSE(sink.events[1].second);
    EXPECT_EQ(sink.events[1].first.sensorIds, sink.events[0].first.sensorIds);
    EXPECT_EQ(sink.events[1].first.sensorPeriodsMs,
              (std::vector<uint32_t>{150}));
    // not a new registration, no rebind: the wire saw nothing
    EXPECT_EQ(m.counters().registered, registered);
    EXPECT_EQ(m.counters().rebinds, 0u);
}

TEST_F(Feed, ARecordThatStatesNoPeriodLeavesTheRegisteredOne)
{
    ReadoutSink sink;
    m.onNstDeviceChanged(sink.callback(), sink.post());
    feed(m, periodRecord("/gpu0/temp", temp, kGpu0, 40.0, 150));
    ASSERT_TRUE(waitFor([&] { return sink.posts == 1; }));
    // another feeder of the same value that does not know the period
    feed(m, record("/gpu0/temp", temp, kGpu0, 41.0));
    std::this_thread::sleep_for(kReadoutSettle);
    EXPECT_EQ(sink.posts, 1u);
    const auto d = m.nstDevice(kGpu0);
    ASSERT_TRUE(d.has_value());
    EXPECT_EQ(d->sensorPeriodsMs, (std::vector<uint32_t>{150}));
}

TEST_F(Feed, PeriodsStayBesideTheirIdsWhenASensorIsWithdrawn)
{
    feed(m, periodRecord("/gpu0/temp", temp, kGpu0, 40.0, 150));
    feed(m, periodRecord("/gpu0/power", power, kGpu0, 300.0, 30000));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 2; }));
    m.unregisterTelemetry("/gpu0/temp", kSensorIface, "Value");
    ASSERT_TRUE(waitFor([&] {
        const auto d = m.nstDevice(kGpu0);
        return d && d->sensorIds.size() == 1;
    }));
    const auto d = m.nstDevice(kGpu0);
    ASSERT_TRUE(d.has_value());
    EXPECT_EQ(d->sensorIds,
              (std::vector<int32_t>{static_cast<int32_t>(power->idOffset)}));
    EXPECT_EQ(d->sensorPeriodsMs, (std::vector<uint32_t>{30000}));
}

TEST_F(Feed, LastRegistrationWithdrawnYieldsARemovedCallback)
{
    ReadoutSink sink;
    m.onNstDeviceChanged(sink.callback(), sink.post());
    feed(m, record("/gpu0/temp", temp, kGpu0, 40.0));
    ASSERT_TRUE(waitFor([&] { return sink.posts == 1; }));
    ASSERT_EQ(sink.run(), 1u);
    m.unregisterTelemetry("/gpu0/temp", kSensorIface, "Value");
    ASSERT_TRUE(waitFor([&] { return sink.posts == 2; }));
    ASSERT_EQ(sink.run(), 1u);
    ASSERT_EQ(sink.events.size(), 2u);
    EXPECT_TRUE(sink.events[1].second);
    // the last readout reported, so the producer finds its object
    EXPECT_EQ(sink.events[1].first.identity, kGpu0);
    EXPECT_EQ(sink.events[1].first.deviceUuidv8,
              sink.events[0].first.deviceUuidv8);
    EXPECT_TRUE(m.nstDevices().empty());
    EXPECT_FALSE(m.nstDevice(kGpu0).has_value());
    ASSERT_TRUE(waitFor([&] { return m.counters().devicesRemoved == 1; }));
    std::this_thread::sleep_for(kReadoutSettle);
    EXPECT_EQ(sink.posts, 2u); // the removal is reported once
}

TEST_F(Feed, CallbackIsHandedToPostOnTheWorkerAndRunsOnTheProducerLoop)
{
    auto workerId = std::make_shared<std::atomic<std::thread::id>>();
    m.postForTest([workerId] { *workerId = std::this_thread::get_id(); });
    ASSERT_TRUE(drained(m));
    const std::thread::id worker = workerId->load();
    ASSERT_NE(worker, std::this_thread::get_id());
    ReadoutSink sink;
    // the post probes the module lock: a post under mutex_ would hang here
    m.onNstDeviceChanged(sink.callback(), sink.post(&m));
    feed(m, record("/gpu0/temp", temp, kGpu0, 40.0));
    ASSERT_TRUE(waitFor([&] { return sink.posts == 1; }));
    EXPECT_TRUE(sink.events.empty()); // the module never ran the callback
    EXPECT_EQ(sink.threadsThatPosted(), (std::set<std::thread::id>{worker}));
    EXPECT_EQ(sink.run(), 1u);
    ASSERT_EQ(sink.events.size(), 1u);
    EXPECT_EQ(sink.callbackThread, std::this_thread::get_id());
    EXPECT_NE(sink.callbackThread, worker);
}

TEST_F(Feed, SecondSubscriberReplacesTheFirstAndIsLoggedOnce)
{
    KnobRefusalLog log; // any module line
    ReadoutSink first;
    ReadoutSink second;
    m.onNstDeviceChanged(first.callback(), first.post());
    feed(m, record("/gpu0/temp", temp, kGpu0, 40.0));
    ASSERT_TRUE(waitFor([&] { return first.posts == 1; }));
    ASSERT_EQ(first.run(), 1u);
    m.onNstDeviceChanged(second.callback(), second.post());
    ASSERT_TRUE(waitFor([&] { return second.posts == 1; })); // replay
    EXPECT_TRUE(log.seen("read-out subscriber replaced"));
    ASSERT_EQ(second.run(), 1u);
    EXPECT_EQ(second.events[0].first.identity, kGpu0);
    EXPECT_FALSE(second.events[0].second);
    // a later change reaches the second subscriber only
    feed(m, record("/gpu0/power", power, kGpu0, 300.0));
    ASSERT_TRUE(waitFor([&] { return second.posts == 2; }));
    std::this_thread::sleep_for(kReadoutSettle);
    EXPECT_EQ(first.posts, 1u);
    ASSERT_EQ(second.run(), 1u);
    EXPECT_EQ(second.events[1].first.sensorIds.size(), 2u);
    size_t replacedLines = 0;
    {
        std::lock_guard<std::mutex> lock(log.mutex);
        for (const auto& l : log.lines)
        {
            replacedLines += l.find("read-out subscriber replaced") !=
                             std::string::npos;
        }
    }
    EXPECT_EQ(replacedLines, 1u);
}

TEST_F(Feed, EmptyCallbackClearsTheSubscription)
{
    ReadoutSink sink;
    m.onNstDeviceChanged(sink.callback(), sink.post());
    feed(m, record("/gpu0/temp", temp, kGpu0, 40.0));
    ASSERT_TRUE(waitFor([&] { return sink.posts == 1; }));
    ASSERT_EQ(sink.run(), 1u);
    m.onNstDeviceChanged({}, {});
    settle();
    feed(m, record("/gpu0/power", power, kGpu0, 300.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 2; }));
    std::this_thread::sleep_for(kReadoutSettle);
    EXPECT_EQ(sink.posts, 1u);
    EXPECT_EQ(m.counters().callerExceptions, 0u);
}

TEST_F(Feed, PostThatThrowsIsCountedAndTheDeviceIsReportedAgain)
{
    ReadoutSink sink;
    sink.postThrows = true;
    m.onNstDeviceChanged(sink.callback(), sink.post());
    feed(m, record("/gpu0/temp", temp, kGpu0, 40.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().readoutPostFailed == 1; }));
    EXPECT_EQ(sink.posts, 0u);
    EXPECT_EQ(m.statistics().at("nst.readout_post_failed"), 1u);
    // the loop is back; the next change reports the device in full
    sink.postThrows = false;
    feed(m, record("/gpu0/power", power, kGpu0, 300.0));
    ASSERT_TRUE(waitFor([&] { return sink.posts == 1; }));
    ASSERT_EQ(sink.run(), 1u);
    EXPECT_FALSE(sink.events[0].second);
    EXPECT_EQ(sink.events[0].first.sensorIds.size(), 2u);
    EXPECT_EQ(m.counters().readoutPostFailed, 1u);
}

// --------------------------------------------- catalogue read outcomes

/** Every line the module writes while the guard lives (any thread). */
using ModuleLog = KnobRefusalLog;

static tal::nst::KnobMeta gpuKnob(std::string_view identity = kGpu0)
{
    tal::nst::KnobMeta meta;
    meta.definition = &tal::nst::gpu::knobs::base_power_limit_oneshot;
    meta.identity = identity;
    return meta;
}

static tal::nst::KnobApply okApply()
{
    return
        [](double, tal::nst::KnobDone done) { done(tal::nst::KnobStatus::Ok); };
}

static tal::nst::LoopPost inlineLoop()
{
    return [](std::function<void()> job) { job(); };
}

TEST(NstModuleCatalogue, LoaderReturningNullIsMissingAndRefusesTheHeldKnob)
{
    // A loader that hands back no database (a corrupt file the library
    // reads as nothing): the module is inert as for a missing file, the
    // line names the cause, and a knob declared during the read is refused
    // for want of a catalogue once the read is over.
    ModuleLog log;
    NstModule m(kCatalogue);
    Gate gate; // after the module: destroyed first
    m.setCatalogueLoaderForTest(
        [released = gate.released](const std::filesystem::path&)
            -> std::shared_ptr<const ::nst::SchemaDatabase> {
        released.wait();
        return nullptr;
    });
    ASSERT_TRUE(m.namespaceInit("nsmd"));
    EXPECT_EQ(m.catalogueState(), NstModule::CatalogueState::Loading);
    EXPECT_TRUE(m.registerKnob("/gpu0", "i", "Cap", gpuKnob(), okApply(),
                               inlineLoop()));
    EXPECT_EQ(m.counters().acceptedBeforeCatalogue, 1u);
    gate.open();
    ASSERT_TRUE(waitFor([&] {
        return m.catalogueState() == NstModule::CatalogueState::Missing;
    }));
    EXPECT_TRUE(log.seen("schema database loader returned null"));
    ASSERT_TRUE(
        waitFor([&] { return m.counters().knobsRefusedNoCatalogue == 1; }));
    EXPECT_TRUE(log.seen("knob /gpu0 i Cap refused: no_catalogue"));
    EXPECT_EQ(m.counters().knobsRegistered, 0u);
    EXPECT_EQ(m.catalogue(), nullptr);
}

TEST(NstModuleCatalogue, KnobsDeclaredDuringTheReadAreMappedOnceItIsIn)
{
    // While the worker reads the catalog, a knob with an identity is held
    // like a telemetry registration; a telemetry key declared twice keeps
    // the later meta; a knob withdrawn before the read ends is never
    // mapped; the rest is mapped and announced once the catalog is in.
    FakeNst fake;
    NstModule m(kCatalogue);
    Gate gate; // after the module: destroyed first
    m.setLibraryFactoryForTest(fake.factory());
    m.setCatalogueLoaderForTest(
        [released = gate.released](const std::filesystem::path& p) {
        released.wait();
        return ::nst::SchemaDatabase::Load(p.string());
    });
    ASSERT_TRUE(m.namespaceInit("nsmd"));
    const SensorMeta meta = gpuMeta(m, kGpu0);
    EXPECT_TRUE(m.registerTelemetry("/gpu0", "i", "Value", meta));
    EXPECT_TRUE(m.registerTelemetry("/gpu0", "i", "Value", meta));
    EXPECT_TRUE(m.registerKnob("/gpu0", "i", "Cap", gpuKnob(), okApply(),
                               inlineLoop()));
    EXPECT_TRUE(m.registerKnob("/gpu0", "i", "Dropped", gpuKnob(), okApply(),
                               inlineLoop()));
    m.unregisterKnob("/gpu0", "i", "Dropped");
    EXPECT_EQ(m.counters().acceptedBeforeCatalogue, 4u);
    EXPECT_EQ(m.counters().knobsRegistered, 0u);
    gate.open();
    ASSERT_TRUE(waitFor([&] {
        return m.catalogueState() == NstModule::CatalogueState::Loaded;
    }));
    ASSERT_TRUE(waitFor([&] {
        return m.counters().registered == 1 && fake.announceCount() == 1;
    }));
    EXPECT_EQ(m.size(), 1u);
    EXPECT_EQ(m.counters().knobsRegistered, 1u);
    EXPECT_EQ(m.counters().knobsRefused, 0u);
    EXPECT_TRUE(m.registration({"/gpu0", "i", "Value"}).has_value());
    m.unregisterKnob("/gpu0", "i", "Cap");
    ASSERT_TRUE(waitFor([&] { return fake.announceCount() == 2; }));
}

TEST(NstModuleCatalogue, MissingRevisionSidecarIsTakenAsThisModulesCatalogue)
{
    // The database installed without its .revision file beside it: the
    // module says so once and assumes the revision it was generated from,
    // so a producer of the same build sees no mismatch.
    ModuleLog log;
    const auto dir = std::filesystem::temp_directory_path() /
                     ("nst-module-test-" + std::to_string(::getpid()));
    std::filesystem::create_directories(dir);
    const auto copy = dir / "copy.schemadb.bin";
    std::filesystem::copy_file(
        kCatalogue, copy, std::filesystem::copy_options::overwrite_existing);
    {
        NstModule m(copy);
        ASSERT_TRUE(initLoaded(m, "nsmd"));
        EXPECT_EQ(m.catalogueState(), NstModule::CatalogueState::Loaded);
        EXPECT_TRUE(log.seen("no revision file beside " + copy.string()));
        ASSERT_TRUE(
            m.registerTelemetry("/gpu0", "i", "Value", gpuMeta(m, kGpu0)));
        EXPECT_EQ(m.counters().revisionMismatch, 0u);
    }
    std::filesystem::remove_all(dir);
}

TEST(NstModuleRegistration, DefinitionWithoutANameIsResolvedByItsOffset)
{
    // A hand-written tal::nst::Definition (schema and offset only) resolves
    // through the generated rows: an active row maps, a retired one is
    // deferred, an offset no row has is unmapped.
    NstModule m(kCatalogue);
    ASSERT_TRUE(initLoaded(m, "nsmd"));
    auto meta = gpuMeta(m, kGpu0);
    const Definition named = meta.definition;
    meta.definition = Definition{named.schemaId, named.idOffset};
    EXPECT_TRUE(m.registerTelemetry("/gpu0", "i", "Value", meta));
    EXPECT_EQ(m.counters().registered, 1u);
    const auto reg = m.registration({"/gpu0", "i", "Value"});
    ASSERT_TRUE(reg.has_value());
    EXPECT_EQ(reg->definition.idOffset, named.idOffset);

    for (const auto& row : tal::nst::rows)
    {
        if (!row.active)
        {
            meta.definition = Definition{row.definition.schemaId,
                                         row.definition.idOffset};
            EXPECT_FALSE(m.registerTelemetry("/gpu0", "i", "Retired", meta));
            EXPECT_EQ(m.counters().deferred, 1u);
            break;
        }
    }
    meta.definition = Definition{named.schemaId, 0xFFFE};
    EXPECT_FALSE(m.registerTelemetry("/gpu0", "i", "Unknown", meta));
    EXPECT_EQ(m.counters().unmapped, 1u);
    EXPECT_EQ(m.size(), 1u);
}

TEST_F(Knobs, HeldKnobDeclaredAgainReplacesTheEarlierDeclaration)
{
    // Two anchors held without an identity; the first declared again under
    // its key replaces the earlier declaration and leaves the other alone.
    auto held = meta();
    held.identity = {};
    EXPECT_TRUE(
        m.registerKnob("/gpu0", "i", "Cap", held, apply(), inlinePost()));
    EXPECT_TRUE(
        m.registerKnob("/gpu1", "i", "Cap", held, apply(), inlinePost()));
    EXPECT_EQ(m.heldKnobs(), 2u);
    EXPECT_TRUE(
        m.registerKnob("/gpu0", "i", "Cap", held, apply(), inlinePost()));
    EXPECT_EQ(m.heldKnobs(), 2u);
    EXPECT_EQ(m.counters().knobsHeld, 3u);
    m.unregisterKnob("/gpu0", "i", "Cap");
    EXPECT_EQ(m.heldKnobs(), 1u);
    m.unregisterKnob("/gpu1", "i", "Cap");
    EXPECT_EQ(m.heldKnobs(), 0u);
    EXPECT_EQ(m.counters().knobsRefused, 0u);
}

TEST_F(Knobs, ActuationEndpointTheLibraryRefusesIsCountedAndRetriedLater)
{
    ASSERT_TRUE(m.registerKnob("/gpu0", "xyz.Control.Power.Cap", "PowerCap",
                               meta(), apply(), inlinePost()));
    ASSERT_TRUE(waitFor([&] { return fake.announceCount() == 1; }));
    fake.setConfigThrowsOnKey =
        static_cast<int>(::nst::ConfigKey::ACTUATION_ENDPOINT_URL);
    m.applyConfig(false, "", "tcp://10.0.0.1:7000");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 1; }));
    EXPECT_EQ(m.counters().failures, 1u);
    EXPECT_TRUE(
        fake.configValues(::nst::ConfigKey::ACTUATION_ENDPOINT_URL).empty());
    EXPECT_EQ(fake.announceCount(), 1u); // nothing to announce to
    ASSERT_TRUE(m.knobCounters().has_value());
    EXPECT_EQ(m.knobCounters()->announceFailed, 1u);
    // The previous value is kept, so the same setting applies once the
    // library takes it.
    fake.setConfigThrowsOnKey = -1;
    m.applyConfig(false, "", "tcp://10.0.0.1:7000");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 2; }));
    const auto urls =
        fake.configValues(::nst::ConfigKey::ACTUATION_ENDPOINT_URL);
    ASSERT_EQ(urls.size(), 1u);
    EXPECT_EQ(std::get<std::string>(urls[0]), "tcp://10.0.0.1:7000");
    EXPECT_EQ(fake.announceCount(), 2u);
    EXPECT_EQ(m.counters().failures, 1u);
}

TEST(NstModuleState, LibraryWithoutAKnobCoreStillTakesTheActuationEndpoint)
{
    // The library refuses one of the create-time settings: the instance
    // exists but the knob core was never built. A later actuation endpoint
    // still reaches the library directly.
    FakeNst fake;
    fake.setConfigThrowsOnKey =
        static_cast<int>(::nst::ConfigKey::TELEMETRY_AUTO_SEND);
    NstModule m(kCatalogue);
    m.setLibraryFactoryForTest(fake.factory());
    ASSERT_TRUE(initLoaded(m, "nsmd"));
    ASSERT_TRUE(waitFor([&] { return m.counters().failures == 1; }));
    EXPECT_FALSE(m.knobCounters().has_value());
    EXPECT_TRUE(m.state().libraryReady);
    fake.setConfigThrowsOnKey = -1;
    m.applyConfig(false, "", "tcp://10.0.0.1:7000");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 1; }));
    const auto urls =
        fake.configValues(::nst::ConfigKey::ACTUATION_ENDPOINT_URL);
    ASSERT_EQ(urls.size(), 1u);
    EXPECT_EQ(std::get<std::string>(urls[0]), "tcp://10.0.0.1:7000");
    EXPECT_EQ(m.counters().failures, 1u);
}

TEST_F(SendFailure, PendingValueTheLibraryRefusesResetsTheReadings)
{
    // A value that arrives while the worker is still inside AddSensor is
    // kept for the reading; when the library then refuses it, the failure
    // is counted like any AddValue failure and the readings are reset. The
    // fake holds the worker inside AddSensor until the value is in, so the
    // pending state is established by coordination, not by a delay.
    fake.hold = true;
    ClearOnExit unhold{fake.hold};
    fake.addValueThrows = true;
    ASSERT_TRUE(m.registerTelemetry("/gpu1", "i", "Value", gpuMeta(m, kGpu1)));
    ASSERT_TRUE(waitFor([&] { return fake.inHang.load() > 0; }));
    tal::TelemetryData d;
    d.devicePath = "/gpu1";
    d.interface = "i";
    d.propName = "Value";
    d.rc = 0;
    d.value = 7.0;
    d.timestamp = 1;
    std::vector<tal::TelemetryData> batch{d};
    m.updateAggregateTelemetry(batch);
    EXPECT_EQ(m.counters().updatesNotReady, 1u);
    fake.hold = false;
    // The failure is counted, then both readings are released by the reset.
    ASSERT_TRUE(waitFor([&] { return fake.releases >= 2; },
                        std::chrono::milliseconds(3000)));
    EXPECT_GE(m.counters().failures, 1u);
    EXPECT_EQ(m.counters().pendingFlushed, 0u);
    EXPECT_GE(fake.adds, 1u);
    EXPECT_EQ(m.counters().valuesAdded, 0u);
}

TEST_F(SendFailure, RemoveDeviceFailureIsCountedAndTheDeviceIsForgotten)
{
    fake.removeDeviceThrows = true;
    m.unregisterTelemetry("/gpu0", "i", "Value");
    ASSERT_TRUE(waitFor([&] { return m.counters().devicesRemoved == 1; }));
    EXPECT_EQ(m.counters().failures, 1u);
    EXPECT_EQ(fake.removedDevices, 0u);
    EXPECT_EQ(fake.removes, 1u);
    EXPECT_EQ(m.counters().libraryRegistered, 0u);
    EXPECT_TRUE(m.nstDevices().empty());
}

TEST_F(Feed, DetailReAddTheLibraryRefusesIsCountedAndTheDetailIsKept)
{
    feed(m, record("/gpu0/temp", temp, kGpu0, 40.0));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 1; }));
    const auto addsBefore = fake.addSensors.load();
    fake.addSensorThrows = true;
    m.describeDevice(kGpu0, tal::nst::DeviceInfo{kGpuGuid, "TBD", {}});
    ASSERT_TRUE(waitFor([&] { return m.counters().failures == 1; }));
    ASSERT_TRUE(waitFor([&] { return m.counters().detailUpdates == 1; }));
    EXPECT_EQ(fake.addSensors, addsBefore); // the re-add was refused
    EXPECT_EQ(fake.acquires, 1u);           // the reading is untouched
    EXPECT_EQ(m.counters().libraryRegistered, 1u);
    settle();
    EXPECT_EQ(readouts(m).at(kGpu0).deviceId, kGpuGuid);
}

TEST_F(WithSettings, ParticipantSubscriptionClearedAndAPostThatThrowsAreLogged)
{
    ModuleLog log;
    start(enabledAt("127.0.0.1"));
    ASSERT_TRUE(waitFor([&] { return m->counters().configApplied == 1; }));
    // A subscriber whose post throws: the replay is not delivered, the
    // module says so and carries on.
    std::atomic<unsigned> calls{0};
    m->onNstParticipantChanged([&](const tal::nst::ParticipantReadout&) {
        ++calls;
    }, [](std::function<void()>) { throw std::runtime_error("loop gone"); });
    EXPECT_TRUE(log.seen("participant read-out not posted"));
    EXPECT_EQ(calls, 0u);
    // Cleared with an empty callback; a second clear has nothing to clear.
    m->onNstParticipantChanged({}, {});
    EXPECT_TRUE(log.has("participant subscription cleared"));
    m->onNstParticipantChanged({}, {});
    EXPECT_TRUE(log.has("participant subscription refused"));
    EXPECT_EQ(m->counters().callerExceptions, 0u);
}

TEST_F(Knobs, RefusalInvalidIdentityIsCountedAndLoggedByReason)
{
    // UUID-shaped text (36 characters, 32 hex digits) with a hyphen out of
    // place: taken as a device UUID, so the locator cannot be formed; the
    // knob core's answer is counted and logged under its reason.
    KnobRefusalLog log;
    auto k = meta();
    k.identity = "c6064bff8abc-438e-9652-08b2d5e993c9-";
    EXPECT_TRUE(m.registerKnob("/gpu0", "i", "Cap", k, apply(), inlinePost()));
    ASSERT_TRUE(
        waitFor([&] { return m.counters().knobsRefusedInvalidIdentity == 1; }));
    EXPECT_EQ(m.counters().knobsRefused, 1u);
    EXPECT_EQ(m.statistics().at("nst.knobs_refused.invalid_identity"), 1u);
    EXPECT_TRUE(log.seen("knob /gpu0 i Cap refused: invalid_identity"));
    EXPECT_EQ(fake.announceCount(), 0u);
    m.unregisterKnob("/gpu0", "i", "Cap"); // the key was left unregistered
    EXPECT_EQ(m.counters().knobsRegistered, 1u);
}

// ------------------------------------------------------- while not streaming

TEST(NotStreaming, RecordsRegisterAndAreCountedButNothingIsQueuedOrTimed)
{
    FakeNst fake;
    NstModule m(kCatalogue);
    m.setLibraryFactoryForTest(fake.factory());
    ASSERT_TRUE(initLoaded(m, "idle"));
    ASSERT_FALSE(m.streaming());
    std::vector<tal::TelemetryData> batch;
    for (int i = 0; i < 20; ++i)
    {
        batch.push_back(record("/xyz/n" + std::to_string(i),
                               &tal::nst::gpu::tavg,
                               "c6064bff-8abc-438e-9652-08b2d5e993c9", 1.0));
    }
    for (int i = 0; i < 7; ++i)
    {
        m.updateAggregateTelemetry(batch);
    }
    // The first sight of a record still registers its sensor, and the
    // worker still takes it to the library.
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered >= 1; }));
    EXPECT_GE(m.counters().registered, 1u);
    // Every record ended in a counter, as it does while streaming.
    EXPECT_EQ(recordOutcomes(m.counters()), 140u);
    // No batch was timed, no value reached the library, nothing was sent.
    const auto s = m.statistics();
    EXPECT_EQ(s.at("nst.batches"), 0u);
    EXPECT_EQ(s.at("nst.batch_time.max_us"), 0u);
    EXPECT_EQ(m.counters().valuesAdded, 0u);
    EXPECT_EQ(m.counters().dispatches, 0u);
    EXPECT_EQ(m.counters().updatesDropped, 0u);

    // Switched on, the next batch streams.
    m.applyConfig(true, "udp://127.0.0.1:5000");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 1; }));
    ASSERT_TRUE(m.streaming());
    m.updateAggregateTelemetry(batch);
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches >= 1; }));
    ASSERT_TRUE(drained(m));
    const auto added = m.counters().valuesAdded;
    EXPECT_GE(added, 1u);
    EXPECT_EQ(m.statistics().at("nst.batches"), 1u);

    // Switched off again, values stop at the counters.
    m.applyConfig(false, "udp://127.0.0.1:5000");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 2; }));
    ASSERT_FALSE(m.streaming());
    const auto dispatched = m.counters().dispatches;
    m.updateAggregateTelemetry(batch);
    ASSERT_TRUE(drained(m));
    EXPECT_EQ(m.counters().valuesAdded, added);
    EXPECT_EQ(m.counters().dispatches, dispatched);
    EXPECT_EQ(m.statistics().at("nst.batches"), 1u);
}

TEST(NotStreaming, ABatchWithNothingToStreamEndsOnTheProducerThread)
{
    FakeNst fake;
    NstModule m(kCatalogue);
    m.setLibraryFactoryForTest(fake.factory());
    ASSERT_TRUE(initLoaded(m, "others"));
    m.applyConfig(true, "udp://127.0.0.1:5000");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 1; }));
    ASSERT_TRUE(m.streaming());
    // Records of a device the daemon polls but does not stream: no
    // definition, never registered by hand.
    std::vector<tal::TelemetryData> others;
    for (int i = 0; i < 5; ++i)
    {
        others.push_back(record("/xyz/o" + std::to_string(i), nullptr,
                                "c6064bff-8abc-438e-9652-08b2d5e993c9", 1.0));
    }
    for (int i = 0; i < 9; ++i)
    {
        m.updateAggregateTelemetry(others);
    }
    ASSERT_TRUE(drained(m));
    // The batches were counted and timed on the producer thread; nothing
    // was added or sent for them.
    EXPECT_EQ(m.statistics().at("nst.batches"), 9u);
    EXPECT_EQ(m.counters().updatesUnregistered, 45u);
    EXPECT_EQ(m.counters().valuesAdded, 0u);
    EXPECT_EQ(m.counters().dispatches, 0u);

    // A batch that does carry a streamed value still reaches the worker.
    std::vector<tal::TelemetryData> streamed{
        record("/xyz/s0", &tal::nst::gpu::tavg,
               "c6064bff-8abc-438e-9652-08b2d5e993c9", 1.0)};
    m.updateAggregateTelemetry(streamed);
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 1; }));
    m.updateAggregateTelemetry(streamed);
    ASSERT_TRUE(waitFor([&] { return m.counters().dispatches >= 1; }));
    EXPECT_GE(m.counters().valuesAdded, 1u);
}

// --- the sensor manifest, sent by the module in parts (one device at a
// time, kManifestChunkSensors entries a tick) instead of by the library in
// one call ---

namespace
{

/** Devices with many sensors on the fake library, streaming off until a
 *  test switches it on. The fake's devices are numbered in the order their
 *  first sensor registers; a round announces them in identity order. */
struct Manifest : public ::testing::Test
{
    FakeNst fake;
    NstModule m{kCatalogue};
    // Identity order: kGpu1 < kGpu0 < kLast.
    static constexpr const char* kLast = "f1e2d3c4-0000-4000-8000-0000000000aa";
    static constexpr const char* kEndpoint = "udp://127.0.0.1:5000";
    // The longest a batch of several hundred registrations may take to
    // reach the library (a loaded host, a sanitizer build).
    static constexpr std::chrono::milliseconds kRegistrationWait{10000};
    size_t registered = 0;
    // The manifest clock, moved by the test (milliseconds): the waits for
    // a repeat and for the periodic round are recorded, not armed, and
    // end when the test fires the round timer.
    std::atomic<std::chrono::milliseconds::rep> clockMs{0};
    using Ms = std::chrono::milliseconds;

    void SetUp() override
    {
        m.setLibraryFactoryForTest(fake.factory());
        m.setManifestClockForTest([this] {
            return std::chrono::steady_clock::time_point{Ms{clockMs.load()}};
        });
        ASSERT_TRUE(initLoaded(m, "nsmd"));
        // Every part carries the number of rounds completed when it was
        // sent: the parts of round n are those tagged n.
        fake.roundTag = [this] {
            return static_cast<size_t>(m.counters().manifests);
        };
    }

    static std::string path(const std::string& uuid, size_t n)
    {
        return "/" + uuid + "/s" + std::to_string(n);
    }

    /** Sensor `n` of the device (0..511): the 256 slots of the gpu tavg
     *  row, then those of the power row. */
    static SensorMeta sensor(const std::string& uuid, size_t n)
    {
        SensorMeta meta;
        meta.identity = Identity{Identity::Tier::DeviceUuid, uuid};
        meta.definition = n < 256 ? tal::nst::gpu::tavg : tal::nst::gpu::power;
        meta.slot = static_cast<uint32_t>(n % 256);
        return meta;
    }

    /** Register sensors [from, from + count) of the device and wait until
     *  the library has them. */
    void add(const std::string& uuid, size_t count, size_t from = 0)
    {
        for (size_t n = from; n < from + count; ++n)
        {
            ASSERT_TRUE(m.registerTelemetry(path(uuid, n), "i", "Value",
                                            sensor(uuid, n)));
        }
        registered += count;
        ASSERT_TRUE(waitFor([&] {
            return m.counters().libraryRegistered == registered;
        }, kRegistrationWait));
    }

    /** Handle a change still waiting for its debounce now, and run the
     *  worker's queue to the end. */
    void settle()
    {
        m.runManifestDebounceNowForTest();
        ASSERT_TRUE(drained(m));
    }

    /** The accepted parts tagged `round`, in the order sent. */
    std::vector<FakeNst::ManifestPart> partsOf(size_t round) const
    {
        std::vector<FakeNst::ManifestPart> out;
        for (auto& part : fake.partLog())
        {
            if (part.round == round)
            {
                out.push_back(std::move(part));
            }
        }
        return out;
    }

    /** `parts` announce every sensor the library holds of every device
     *  that is not removed, each exactly once and ascending per device, in
     *  parts of at most kManifestChunkSensors entries, one device after
     *  the other. */
    void expectComplete(const std::vector<FakeNst::ManifestPart>& parts)
    {
        std::map<size_t, std::vector<int32_t>> sent;
        std::vector<size_t> order;
        for (const auto& part : parts)
        {
            EXPECT_FALSE(part.ids.empty());
            EXPECT_LE(part.ids.size(), NstModule::kManifestChunkSensors);
            if (order.empty() || order.back() != part.device)
            {
                order.push_back(part.device);
            }
            auto& ids = sent[part.device];
            ids.insert(ids.end(), part.ids.begin(), part.ids.end());
        }
        // One device after the other: none comes back later in the round.
        EXPECT_EQ(order.size(), sent.size());
        size_t live = 0;
        for (size_t d = 0; d < fake.devices.size(); ++d)
        {
            if (fake.devices[d]->removed)
            {
                EXPECT_EQ(sent.count(d), 0u) << "removed device " << d;
                continue;
            }
            ++live;
            // sensorsOf is ascending and free of duplicates, so equality
            // means every id once and in order.
            EXPECT_EQ(sent[d], fake.sensorsOf(d)) << "device " << d;
        }
        EXPECT_EQ(sent.size(), live);
    }

    /** The round in progress has ended and the worker is idle: the wait
     *  for the next round as the module armed it. */
    std::optional<Ms> waitAfter(size_t rounds)
    {
        EXPECT_TRUE(waitFor([&] { return m.counters().manifests == rounds; }))
            << "rounds " << m.counters().manifests << ", expected " << rounds;
        EXPECT_TRUE(drained(m));
        return m.manifestWaitForTest();
    }

    /** Move the clock to `ms` and let the round timer run out. */
    void fireAt(Ms::rep ms)
    {
        clockMs = ms;
        m.runManifestRoundTimerNowForTest();
    }

    /** An activation at clock time `at` has just sent its round, the
     *  `rounds`-th: the three repeats come 1 s, 3 s and 10 s after the
     *  activation, each a whole round, then the periodic round. */
    void expectRepeatsThenPeriodic(Ms::rep at, size_t rounds)
    {
        EXPECT_EQ(waitAfter(rounds), Ms{1000});
        fireAt(at + 1000);
        EXPECT_EQ(waitAfter(rounds + 1), Ms{2000}); // 3 s after activation
        fireAt(at + 3000);
        EXPECT_EQ(waitAfter(rounds + 2), Ms{7000}); // 10 s after activation
        fireAt(at + 10000);
        EXPECT_EQ(waitAfter(rounds + 3), NstModule::kManifestInterval);
        fireAt(at + 10000 + NstModule::kManifestInterval.count());
        EXPECT_EQ(waitAfter(rounds + 4), NstModule::kManifestInterval);
        for (size_t round = rounds; round < rounds + 4; ++round)
        {
            expectComplete(partsOf(round));
        }
    }

    static std::vector<size_t>
        sizes(const std::vector<FakeNst::ManifestPart>& parts)
    {
        std::vector<size_t> out;
        for (const auto& part : parts)
        {
            out.push_back(part.ids.size());
        }
        return out;
    }
};

} // namespace

TEST_F(Manifest, ARoundCoversEverySensorOfEveryDeviceOnceInChunks)
{
    add(kGpu0, 300); // fake device 0
    add(kGpu1, 5);   // fake device 1
    add(kLast, 130); // fake device 2
    m.applyConfig(true, kEndpoint);
    ASSERT_TRUE(waitFor([&] { return m.counters().manifests >= 1; }));
    const auto round = partsOf(0);
    expectComplete(round);
    // Identity order kGpu1, kGpu0, kLast, at most 128 entries a tick and a
    // part never spans two devices: 5 + 123, then 128, then 49 + 79, then
    // 51.
    EXPECT_EQ(sizes(round), (std::vector<size_t>{5, 123, 128, 49, 79, 51}));
    ASSERT_EQ(round.size(), 6u);
    EXPECT_EQ(round[0].device, 1u);
    EXPECT_EQ(round[1].device, 0u);
    EXPECT_EQ(round[5].device, 2u);
    // The first tick is the switch-on itself; the next ones wait for the
    // timer. A timer never fires early, but its delay counts from the
    // start of the tick and the stamp is taken inside it, so the bound
    // checked is half the gap: enough to tell a tick from a burst.
    EXPECT_GE(round[2].at - round[1].at, NstModule::kManifestGap / 2);
    EXPECT_GE(round[3].at - round[2].at, NstModule::kManifestGap / 2);
    EXPECT_GE(round[5].at - round[4].at, NstModule::kManifestGap / 2);
    EXPECT_EQ(fake.wholeManifests, 0u);
    EXPECT_EQ(m.counters().failures, 0u);
}

TEST_F(Manifest, TheLibrarysAutomaticManifestSendIsOff)
{
    add(kGpu0, 1);
    m.applyConfig(true, kEndpoint);
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 1; }));
    m.applyConfig(true, "udp://127.0.0.1:5001"); // re-applied at a re-point
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 2; }));
    const auto autoSend =
        fake.configValues(::nst::ConfigKey::MANIFEST_AUTO_SEND);
    ASSERT_EQ(autoSend.size(), 2u);
    EXPECT_FALSE(std::get<bool>(autoSend[0]));
    EXPECT_FALSE(std::get<bool>(autoSend[1]));
    // The library's interval is not set either: the repeat is the module's.
    EXPECT_TRUE(
        fake.configValues(::nst::ConfigKey::MANIFEST_INTERVAL_MS).empty());
    settle();
    EXPECT_EQ(fake.wholeManifests, 0u);
    EXPECT_GE(fake.manifestParts, 2u); // one part at each of the two starts
}

TEST_F(Manifest, AChangeDuringARoundIsFollowedByAFullRound)
{
    // Sensor 0 (tavg, slot 0) has the lowest id of all: registered while
    // the round is past the first part, it is behind the round's position.
    add(kGpu0, 400, 1);
    settle();
    fake.onManifestPart = [this](size_t call) {
        if (call == 0)
        {
            // On the worker, inside the first part: a sensor behind the
            // round's position, a new device, and the change's debounce
            // handled right after this part.
            m.registerTelemetry(path(kGpu0, 0), "i", "Value", sensor(kGpu0, 0));
            m.registerTelemetry(path(kGpu1, 0), "i", "Value", sensor(kGpu1, 0));
            m.runManifestDebounceNowForTest();
        }
    };
    m.applyConfig(true, kEndpoint);
    ASSERT_TRUE(waitFor([&] { return m.counters().manifests == 2; }));
    // The round in progress was not started again: it announced each of
    // the 400 sensors it began with exactly once ...
    const auto first = partsOf(0);
    EXPECT_EQ(sizes(first), (std::vector<size_t>{128, 128, 128, 16}));
    std::set<int32_t> seen;
    for (const auto& part : first)
    {
        EXPECT_EQ(part.device, 0u);
        for (const int32_t id : part.ids)
        {
            EXPECT_TRUE(seen.insert(id).second) << "sensor " << id << " twice";
        }
    }
    EXPECT_EQ(seen.size(), 400u);
    // ... and the round that followed it is complete: both new sensors too.
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 402; }));
    const auto second = partsOf(1);
    expectComplete(second);
    size_t entries = 0;
    for (const size_t n : sizes(second))
    {
        entries += n;
    }
    EXPECT_EQ(entries, 402u);
    // One round for the change, not one per changed sensor.
    settle();
    EXPECT_EQ(m.counters().manifests, 2u);
    EXPECT_EQ(m.counters().failures, 0u);
}

TEST_F(Manifest, SwitchOffDuringARoundStopsItAndSwitchOnStartsAFreshOne)
{
    add(kGpu0, 400);
    settle();
    // Shared with the hook, which the fake keeps past this test body.
    auto switchOff = std::make_shared<std::atomic<bool>>(true);
    fake.onManifestPart = [this, switchOff](size_t) {
        if (switchOff->exchange(false))
        {
            m.applyConfig(false, kEndpoint); // inside the first part
        }
    };
    m.applyConfig(true, kEndpoint);
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 2; }));
    EXPECT_FALSE(m.streaming());
    // Stopped: the round timer is disarmed (firing it now does nothing),
    // the round is not counted, and what went out is less than the whole.
    m.runManifestRoundTimerNowForTest();
    ASSERT_TRUE(drained(m));
    const auto stopped = fake.partLog();
    size_t entries = 0;
    for (const auto& part : stopped)
    {
        entries += part.ids.size();
    }
    EXPECT_LT(entries, 400u);
    EXPECT_EQ(m.counters().manifests, 0u);
    m.runManifestRoundTimerNowForTest();
    ASSERT_TRUE(drained(m));
    EXPECT_EQ(fake.partLog().size(), stopped.size());

    // Switched on again: a round from the first sensor, complete.
    m.applyConfig(true, kEndpoint);
    ASSERT_TRUE(waitFor([&] { return m.counters().manifests == 1; }));
    auto fresh = fake.partLog();
    fresh.erase(fresh.begin(),
                fresh.begin() + static_cast<std::ptrdiff_t>(stopped.size()));
    expectComplete(fresh);
    EXPECT_EQ(sizes(fresh), (std::vector<size_t>{128, 128, 128, 16}));
    EXPECT_EQ(fresh.front().ids.front(), fake.sensorsOf(0).front());
    EXPECT_EQ(m.counters().failures, 0u);
}

TEST_F(Manifest, ARemovedDeviceIsNeverTouchedAfterRemoval)
{
    add(kGpu0, 300); // fake device 0, announced second
    add(kGpu1, 5);   // fake device 1, announced first
    add(kLast, 130); // fake device 2, announced last
    settle();
    fake.onManifestPart = [this](size_t call) {
        if (call == 0)
        {
            // Inside the first part, the round still before both: the last
            // device goes (every sensor withdrawn, RemoveDevice), and so
            // does the sensor of kGpu0 with the highest id (tavg, slot
            // 255), which the round reaches last.
            for (size_t n = 0; n < 130; ++n)
            {
                m.unregisterTelemetry(path(kLast, n), "i", "Value");
            }
            m.unregisterTelemetry(path(kGpu0, 255), "i", "Value");
        }
    };
    m.applyConfig(true, kEndpoint);
    ASSERT_TRUE(waitFor([&] { return m.counters().manifests >= 1; }));
    EXPECT_EQ(fake.removedDevices, 1u);
    EXPECT_TRUE(fake.devices[2]->removed);
    // The round went on over the devices as they were at each tick: no
    // call on the removed device, no part naming the withdrawn sensor
    // (the library would have refused it: no failure).
    EXPECT_EQ(fake.partsAfterRemove, 0u);
    EXPECT_EQ(m.counters().failures, 0u);
    expectComplete(partsOf(0));
    EXPECT_EQ(sizes(partsOf(0)), (std::vector<size_t>{5, 123, 128, 48}));
    // The round for the change, and the periodic one after it: the same.
    m.runManifestDebounceNowForTest();
    ASSERT_TRUE(waitFor([&] { return m.counters().manifests >= 2; }));
    const auto rounds = m.counters().manifests;
    m.runManifestRoundTimerNowForTest();
    ASSERT_TRUE(waitFor([&] { return m.counters().manifests == rounds + 1; }));
    expectComplete(partsOf(rounds));
    EXPECT_EQ(fake.partsAfterRemove, 0u);
    EXPECT_EQ(m.counters().failures, 0u);
}

TEST_F(Manifest, ARefusedPartIsCountedAndTheRoundGoesOn)
{
    add(kGpu0, 300);
    add(kGpu1, 5);
    add(kLast, 130);
    settle();
    fake.manifestThrowsOnPart = 2; // the second part of kGpu0, 128 entries
    m.applyConfig(true, kEndpoint);
    ASSERT_TRUE(waitFor([&] { return fake.manifestParts == 6; }));
    ASSERT_TRUE(drained(m));
    // Counted once, never a suspension; the parts after it still went out.
    EXPECT_EQ(m.counters().failures, 1u);
    EXPECT_TRUE(m.streaming());
    EXPECT_FALSE(m.suspendedForTest());
    EXPECT_EQ(sizes(fake.partLog()), (std::vector<size_t>{5, 123, 49, 79, 51}));
    // A round with a refused part is not a completed one ...
    EXPECT_EQ(m.counters().manifests, 0u);
    // ... and the periodic round is armed after it: the next one is whole.
    fake.manifestThrowsOnPart = -1;
    const auto before = fake.partLog().size();
    m.runManifestRoundTimerNowForTest();
    ASSERT_TRUE(waitFor([&] { return m.counters().manifests == 1; }));
    auto next = fake.partLog();
    next.erase(next.begin(),
               next.begin() + static_cast<std::ptrdiff_t>(before));
    expectComplete(next);
    EXPECT_EQ(m.counters().failures, 1u);
}

TEST_F(Manifest, ThePeriodicRoundRepeatsWithoutPublishingTheReadout)
{
    add(kGpu0, 200);
    add(kGpu1, 3);
    settle();
    m.applyConfig(true, kEndpoint);
    ASSERT_TRUE(waitFor([&] { return m.counters().manifests == 1; }));
    const auto readouts = m.counters().readoutUpdates;
    // The round timer is armed for the repeat after a round; fired now,
    // it gives a whole round, twice in a row, and the read-out is not
    // recomputed (nothing changed).
    for (size_t round = 1; round <= 2; ++round)
    {
        m.runManifestRoundTimerNowForTest();
        ASSERT_TRUE(
            waitFor([&] { return m.counters().manifests == round + 1; }));
        expectComplete(partsOf(round));
        EXPECT_EQ(sizes(partsOf(round)), (std::vector<size_t>{3, 125, 75}));
    }
    EXPECT_EQ(m.counters().readoutUpdates, readouts);
    EXPECT_EQ(m.statistics().at("nst.manifests"), 3u);
    // Switched off: no repeat is armed.
    m.applyConfig(false, kEndpoint);
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 2; }));
    const auto parts = fake.manifestParts.load();
    m.runManifestRoundTimerNowForTest();
    ASSERT_TRUE(drained(m));
    EXPECT_EQ(fake.manifestParts, parts);
    EXPECT_EQ(m.counters().manifests, 3u);
    EXPECT_EQ(fake.wholeManifests, 0u);
}

TEST_F(Manifest, ANewSensorIsAnnouncedAlsoWhenItsReadingIsNotAcquired)
{
    m.applyConfig(true, kEndpoint);
    ASSERT_TRUE(waitFor([&] { return m.counters().manifests == 1; }));
    // The library takes the sensor but hands back no reading: the sensor
    // is in the manifest, so the change is announced after the debounce
    // although the registration is still waiting for its reading.
    fake.acquireFails = true;
    ASSERT_TRUE(
        m.registerTelemetry(path(kGpu0, 0), "i", "Value", sensor(kGpu0, 0)));
    ASSERT_TRUE(waitFor([&] { return fake.addSensors == 1; }));
    ASSERT_TRUE(drained(m));
    EXPECT_EQ(m.counters().libraryRegistered, 0u);
    m.runManifestDebounceNowForTest();
    ASSERT_TRUE(waitFor([&] { return m.counters().manifests == 2; }));
    ASSERT_EQ(partsOf(1).size(), 1u);
    EXPECT_EQ(partsOf(1)[0].ids, fake.sensorsOf(0));
    EXPECT_EQ(fake.sensorsOf(0).size(), 1u);

    // The retry adds the same sensor again and still gets no reading:
    // nothing new in the manifest, so no change is pending.
    m.runRecoveryNowForTest();
    ASSERT_TRUE(waitFor([&] { return fake.addSensors == 2; }));
    ASSERT_TRUE(drained(m));
    m.runManifestDebounceNowForTest();
    ASSERT_TRUE(drained(m));
    EXPECT_EQ(m.counters().manifests, 2u);

    // The library throws while the reading is acquired: the registration
    // is refused for good, but the sensor it added is announced too.
    fake.acquireFails = false;
    fake.acquireThrows = true;
    ASSERT_TRUE(
        m.registerTelemetry(path(kGpu0, 1), "i", "Value", sensor(kGpu0, 1)));
    ASSERT_TRUE(waitFor(
        [&] { return m.counters().registrationsRefusedPermanent == 1; }));
    ASSERT_TRUE(drained(m));
    m.runManifestDebounceNowForTest();
    ASSERT_TRUE(waitFor([&] { return m.counters().manifests == 3; }));
    ASSERT_EQ(partsOf(2).size(), 1u);
    EXPECT_EQ(partsOf(2)[0].ids, fake.sensorsOf(0));
    EXPECT_EQ(fake.sensorsOf(0).size(), 2u);
}

TEST(NstModule, ManifestTimerHooksDoNothingWithoutAWorker)
{
    FakeNst fake;
    NstModule m(kCatalogue);
    m.setLibraryFactoryForTest(fake.factory());
    // Before namespaceInit there is no worker to run them on ...
    m.runManifestRoundTimerNowForTest();
    m.runManifestDebounceNowForTest();
    ASSERT_TRUE(initLoaded(m, "nsmd"));
    // ... and with a worker but nothing armed they send nothing.
    m.runManifestRoundTimerNowForTest();
    m.runManifestDebounceNowForTest();
    ASSERT_TRUE(drained(m));
    EXPECT_EQ(fake.manifestParts, 0u);
    EXPECT_EQ(m.counters().manifests, 0u);
}

TEST_F(Manifest, ActivationAfterARejectedApplyStartsARound)
{
    add(kGpu0, 2);
    settle();
    m.applyConfig(true, kEndpoint);
    ASSERT_TRUE(waitFor([&] { return m.counters().manifests == 1; }));
    m.applyConfig(false, kEndpoint);
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 2; }));
    // The library rejects ACTIVE: enabled, same endpoint, but inactive.
    fake.setConfigThrowsOnKey = static_cast<int>(::nst::ConfigKey::ACTIVE);
    m.applyConfig(true, kEndpoint);
    ASSERT_TRUE(waitFor([&] { return m.counters().failures == 1; }));
    ASSERT_TRUE(drained(m));
    EXPECT_FALSE(m.streaming());
    EXPECT_EQ(m.counters().manifests, 1u);
    // Accepted on the next apply: neither the endpoint nor Enabled moved,
    // yet the manifest goes out, and with it the periodic round is armed.
    fake.setConfigThrowsOnKey = -1;
    m.applyConfig(true, kEndpoint);
    ASSERT_TRUE(waitFor([&] { return m.counters().manifests == 2; }));
    EXPECT_TRUE(m.streaming());
    m.runManifestRoundTimerNowForTest();
    ASSERT_TRUE(waitFor([&] { return m.counters().manifests == 3; }));
}

// --- the manifest repeated shortly after an activation: the listener may
// open its port after the producers are switched on, and a manifest it
// refused is not noticed by the sender ---

TEST_F(Manifest, RepeatsFollowASwitchOnAtTheStatedTimesThenThePeriodicRound)
{
    EXPECT_EQ(NstModule::kManifestActivationRepeats,
              (std::array<Ms, 3>{Ms{1000}, Ms{3000}, Ms{10000}}));
    add(kGpu0, 200);
    add(kGpu1, 3);
    settle();
    EXPECT_FALSE(m.manifestWaitForTest().has_value()); // not active yet
    clockMs = 500;
    m.applyConfig(true, kEndpoint);
    const auto readouts = [&] { return m.counters().readoutUpdates; };
    ASSERT_TRUE(waitFor([&] { return m.counters().manifests == 1; }));
    const auto published = readouts();
    expectRepeatsThenPeriodic(500, 1);
    // Five rounds: the activation's, three repeats, one periodic; the
    // repeats publish no read-out (nothing changed).
    EXPECT_EQ(m.counters().manifests, 5u);
    EXPECT_EQ(m.statistics().at("nst.manifests"), 5u);
    EXPECT_EQ(readouts(), published);
    EXPECT_EQ(fake.wholeManifests, 0u);
    EXPECT_EQ(m.counters().failures, 0u);
}

TEST_F(Manifest, RepeatsFollowAnEndpointChangeAndARejectedApplyToo)
{
    add(kGpu0, 5);
    settle();
    m.applyConfig(true, kEndpoint);
    expectRepeatsThenPeriodic(0, 1);
    // A new endpoint, long after: the sequence starts again from there.
    clockMs = 900000;
    m.applyConfig(true, "udp://127.0.0.1:5001");
    expectRepeatsThenPeriodic(900000, 6);
    // The library inactive after a rejected apply, then active again with
    // neither the endpoint nor Enabled moved: an activation as well.
    m.applyConfig(false, "udp://127.0.0.1:5001");
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 3; }));
    fake.setConfigThrowsOnKey = static_cast<int>(::nst::ConfigKey::ACTIVE);
    m.applyConfig(true, "udp://127.0.0.1:5001");
    ASSERT_TRUE(waitFor([&] { return m.counters().failures == 1; }));
    ASSERT_TRUE(drained(m));
    EXPECT_FALSE(m.manifestWaitForTest().has_value());
    fake.setConfigThrowsOnKey = -1;
    clockMs = 2000000;
    m.applyConfig(true, "udp://127.0.0.1:5001");
    expectRepeatsThenPeriodic(2000000, 11);
}

TEST_F(Manifest, ASwitchOffCancelsTheRepeatsAndNothingIsArmedWhileInactive)
{
    add(kGpu0, 5);
    settle();
    m.applyConfig(true, kEndpoint);
    EXPECT_EQ(waitAfter(1), Ms{1000});
    fireAt(1000);
    EXPECT_EQ(waitAfter(2), Ms{2000});
    m.applyConfig(false, kEndpoint);
    ASSERT_TRUE(waitFor([&] { return m.counters().configApplied == 2; }));
    ASSERT_TRUE(drained(m));
    // Nothing pending, and the round timer has nothing to run.
    EXPECT_FALSE(m.manifestWaitForTest().has_value());
    const auto parts = fake.manifestParts.load();
    fireAt(3000);
    fireAt(10000);
    ASSERT_TRUE(drained(m));
    EXPECT_EQ(fake.manifestParts, parts);
    EXPECT_EQ(m.counters().manifests, 2u);
    // A change while inactive publishes the read-out but arms no round.
    add(kGpu0, 1, 5);
    settle();
    EXPECT_FALSE(m.manifestWaitForTest().has_value());
    EXPECT_EQ(fake.manifestParts, parts);
    // Switched on again: the whole sequence, from the new activation.
    clockMs = 60000;
    m.applyConfig(true, kEndpoint);
    expectRepeatsThenPeriodic(60000, 3);
}

TEST_F(Manifest, ASecondActivationRestartsTheRepeats)
{
    add(kGpu0, 5);
    settle();
    m.applyConfig(true, kEndpoint);
    EXPECT_EQ(waitAfter(1), Ms{1000});
    fireAt(1000);
    EXPECT_EQ(waitAfter(2), Ms{2000});
    // Activated again 1.5 s after the first time, one repeat done: the
    // remaining two of the first activation are replaced by three new.
    clockMs = 1500;
    m.applyConfig(true, "udp://127.0.0.1:5001");
    expectRepeatsThenPeriodic(1500, 3);
    EXPECT_EQ(m.counters().manifests, 7u);
}

TEST_F(Manifest, AChangeInTheRepeatWindowDoesNotMultiplyTheRounds)
{
    add(kGpu0, 300, 1);
    settle();
    m.applyConfig(true, kEndpoint);
    EXPECT_EQ(waitAfter(1), Ms{1000});
    // A change whose debounce ends 1.2 s after the activation, the first
    // repeat still waiting: the round of the change stands in for it, and
    // the next wait is for the 3 s repeat, counted from the activation.
    clockMs = 1200;
    add(kGpu1, 1);
    m.runManifestDebounceNowForTest();
    EXPECT_EQ(waitAfter(2), Ms{1800});
    expectComplete(partsOf(1));

    // A change during the 3 s repeat itself: one full round follows that
    // repeat (as after any change during a round), and then the wait is
    // for the 10 s repeat. No further round is pending in between.
    auto done = std::make_shared<std::atomic<bool>>(false);
    fake.onManifestPart = [this, done](size_t) {
        if (!done->exchange(true))
        {
            m.registerTelemetry(path(kGpu0, 0), "i", "Value", sensor(kGpu0, 0));
            m.runManifestDebounceNowForTest();
        }
    };
    fireAt(3000);
    EXPECT_EQ(waitAfter(4), Ms{7000});
    expectComplete(partsOf(3));
    fireAt(10000);
    EXPECT_EQ(waitAfter(5), NstModule::kManifestInterval);
    // Activation, change, 3 s repeat, its follow-up, 10 s repeat.
    EXPECT_EQ(m.counters().manifests, 5u);
    EXPECT_EQ(m.counters().failures, 0u);
}

TEST_F(Manifest, ARoundLongerThanTheRepeatTimesNeitherOverlapsNorPilesUp)
{
    add(kGpu0, 300);
    settle();
    // The activation's round takes 3.5 s (the clock moves while its first
    // part is sent): the 1 s repeat is overdue when it ends.
    fake.onManifestPart = [this](size_t call) {
        if (call == 0)
        {
            clockMs = 3500;
        }
    };
    m.applyConfig(true, kEndpoint);
    // It goes one tick after the round, not over it and not at once ...
    EXPECT_EQ(waitAfter(1), NstModule::kManifestGap);
    m.runManifestRoundTimerNowForTest();
    // ... and, started 3.5 s after the activation, it stands in for the
    // 3 s repeat too: the next wait is for the 10 s one.
    EXPECT_EQ(waitAfter(2), Ms{6500});
    fireAt(10000);
    EXPECT_EQ(waitAfter(3), NstModule::kManifestInterval);
    EXPECT_EQ(m.counters().manifests, 3u);
    for (size_t round = 0; round < 3; ++round)
    {
        expectComplete(partsOf(round));
    }
}

TEST_F(Manifest, ARepeatWithNothingToAnnounceIsSkipped)
{
    // Switched on before any device registered: the activation's round is
    // empty (counted, as before); the repeats send and count nothing but
    // keep their times, so sensors that register meanwhile are repeated.
    m.applyConfig(true, kEndpoint);
    EXPECT_EQ(waitAfter(1), Ms{1000});
    fireAt(1000);
    ASSERT_TRUE(drained(m));
    EXPECT_EQ(m.manifestWaitForTest(), Ms{2000});
    EXPECT_EQ(m.counters().manifests, 1u);
    EXPECT_EQ(fake.manifestParts, 0u);
    // A sensor registers 1.5 s after the activation; its own round, then
    // the 3 s and the 10 s repeat carry it.
    clockMs = 1500;
    add(kGpu0, 1);
    m.runManifestDebounceNowForTest();
    EXPECT_EQ(waitAfter(2), Ms{1500});
    fireAt(3000);
    EXPECT_EQ(waitAfter(3), Ms{7000});
    fireAt(10000);
    EXPECT_EQ(waitAfter(4), NstModule::kManifestInterval);
    EXPECT_EQ(fake.manifestParts, 3u);
}

TEST_F(SendFailure, RecoveryRestartsTheManifestRepeats)
{
    // The fixture's clock stands still: every wait is counted from 0.
    m.runManifestDebounceNowForTest(); // the fixture's registration
    ASSERT_TRUE(drained(m));
    const auto first = m.counters().manifests;
    EXPECT_EQ(m.manifestWaitForTest(), std::chrono::milliseconds{1000});
    // All three repeats of the switch-on, then the periodic wait.
    for (size_t repeat = 1; repeat <= 3; ++repeat)
    {
        m.runManifestRoundTimerNowForTest();
        ASSERT_TRUE(
            waitFor([&] { return m.counters().manifests == first + repeat; }));
    }
    ASSERT_TRUE(drained(m));
    EXPECT_EQ(m.manifestWaitForTest(), NstModule::kManifestInterval);
    // Suspended and recovered: the link was down, so the manifest is
    // repeated after the recovery as after a switch-on.
    suspend();
    fake.dispatchOk = true;
    m.runRecoveryNowForTest();
    ASSERT_TRUE(waitFor([&] { return m.counters().recoveries == 1; }));
    ASSERT_TRUE(drained(m));
    EXPECT_EQ(m.counters().manifests, first + 4);
    EXPECT_EQ(m.manifestWaitForTest(), std::chrono::milliseconds{1000});
}

TEST(NstModule, TheFirstManifestRepeatComesByItselfAfterASecond)
{
    // The real clock and the real timer: no hook fires the repeat.
    FakeNst fake;
    NstModule m(kCatalogue);
    m.setLibraryFactoryForTest(fake.factory());
    ASSERT_TRUE(initLoaded(m, "nsmd"));
    ASSERT_TRUE(m.registerTelemetry("/gpu0", "i", "Value", gpuMeta(m, kGpu0)));
    ASSERT_TRUE(waitFor([&] { return m.counters().libraryRegistered == 1; }));
    m.runManifestDebounceNowForTest();
    ASSERT_TRUE(drained(m));
    const auto start = std::chrono::steady_clock::now();
    m.applyConfig(true, "udp://127.0.0.1:5000");
    ASSERT_TRUE(waitFor([&] { return m.counters().manifests == 1; }));
    const auto wait = m.manifestWaitForTest();
    ASSERT_TRUE(wait.has_value());
    EXPECT_LE(*wait, NstModule::kManifestActivationRepeats[0]);
    ASSERT_TRUE(
        waitFor([&] { return m.counters().manifests == 2; }, kFirstRepeatWait));
    // A timer does not run out early (to within its start inside the
    // handler, see the tick spacing case): the repeat is not a burst.
    EXPECT_GE(std::chrono::steady_clock::now() - start,
              NstModule::kManifestActivationRepeats[0] / 2);
    EXPECT_EQ(fake.manifestParts, 2u);
    EXPECT_EQ(fake.wholeManifests, 0u);
}
