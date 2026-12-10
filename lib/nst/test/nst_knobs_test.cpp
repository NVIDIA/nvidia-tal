// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.

#include "nst_knobs.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

using namespace nst_knobs;
using namespace std::chrono_literals;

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

/** ::nst::Device is abstract and owned by the library; the registry only
 *  uses its address as a group key and hands it back to the Channel. */
struct FakeDevice : ::nst::Device
{
    void AddSensor(::nst::SensorInfo) override {}
    void RemoveSensor(int32_t) override {}
    ::nst::Reading* AcquireReading(int32_t, ::nst::Nst::Precision,
                                   AcquireIntervalMs) override
    {
        return nullptr;
    }
    void ReleaseReading(::nst::Reading*) override {}
    ::nst::Snapshot* AcquireSnapshot() override
    {
        return nullptr;
    }
    void ReleaseSnapshot(::nst::Snapshot*) override {}
    void SetPowerKnobs(::nst::KnobType, std::vector<::nst::DeviceLocator>,
                       ::nst::PowerKnobCallback) override
    {}
    // Added by libnst rel/0.4.x e8479dd6 (knobs that can be set and
    // queried); the knob core registers through the three-argument form,
    // the fake only has to be concrete.
    void SetPowerKnobs(::nst::KnobType, std::vector<::nst::DeviceLocator>,
                       ::nst::PowerKnobCallback,
                       ::nst::PowerKnobQueryCallback) override
    {}
    // Added by zapp main 5d3df0df (schema database, partial manifest); the
    // knob core does not call either, the fake only has to be concrete.
    void DispatchSensorManifest(const int32_t*, size_t) override {}
    std::optional<::nst::SchemaSensor>
        FindSensor(std::string_view, std::string_view) const override
    {
        return std::nullopt;
    }
};

/** Records every announce and endpoint; exposes the stored callback so the
 *  test can invoke it from a second thread, as the library would. */
struct FakeChannel : Channel
{
    struct Announce
    {
        ::nst::Device* device;
        ::nst::KnobType type;
        std::vector<::nst::DeviceLocator> locators;
    };
    std::vector<Announce> announces;
    std::vector<std::string> endpoints;
    ::nst::PowerKnobCallback callback;
    bool throwOnSetKnobs = false;
    bool throwOnSetEndpoint = false;

    void setKnobs(::nst::Device& device, ::nst::KnobType type,
                  std::vector<::nst::DeviceLocator> locators,
                  ::nst::PowerKnobCallback cb) override
    {
        if (throwOnSetKnobs)
        {
            throw std::runtime_error("SetPowerKnobs refused");
        }
        announces.push_back({&device, type, std::move(locators)});
        callback = std::move(cb);
    }
    void setEndpoint(const std::string& url) override
    {
        if (throwOnSetEndpoint)
        {
            throw std::runtime_error("SetConfig refused");
        }
        endpoints.push_back(url);
    }
};

/** A stand-in for the daemon event loop: Post queues, the test thread
 *  drains ("runs the loop") while a worker thread sits in onRequest. */
struct FakeLoop
{
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::function<void()>> queue;
    std::vector<std::thread::id> postThreads;
    bool throwOnPost = false;

    Post poster()
    {
        return [this](std::function<void()> job) {
            if (throwOnPost)
            {
                throw std::runtime_error("post refused");
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                queue.push_back(std::move(job));
                postThreads.push_back(std::this_thread::get_id());
            }
            cv.notify_all();
        };
    }

    template <typename Pred>
    void runUntil(Pred pred, std::chrono::milliseconds timeout = 2000ms)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!pred() && std::chrono::steady_clock::now() < deadline)
        {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lock(mutex);
                cv.wait_for(lock, 5ms, [this] { return !queue.empty(); });
                if (queue.empty())
                {
                    continue;
                }
                job = std::move(queue.front());
                queue.pop_front();
            }
            job();
        }
    }

    size_t pending()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return queue.size();
    }
};

const std::string kGpuUuid = "6f1a2b3c-4d5e-4f60-8a9b-0c1d2e3f4a5b";
const Key kKey{"/xyz/openbmc_project/inventory/system/processors/GPU_0",
               "xyz.openbmc_project.Control.Power.Cap", "PowerCap"};
const Key kKey2{"/xyz/openbmc_project/inventory/system/processors/GPU_1",
                "xyz.openbmc_project.Control.Power.Cap", "PowerCap"};

static KnobMeta gpuMeta(const std::string& uuid = kGpuUuid, uint32_t index = 0)
{
    KnobMeta m;
    m.type = KnobType::GPUPower;
    m.device = {nst_identity::Tier::DeviceUuid, uuid};
    m.index = index;
    return m;
}

struct KnobsTest : public ::testing::Test
{
    FakeChannel channel;
    FakeLoop loop;
    FakeDevice device;
    KnobRegistry registry{channel, loop.poster(), 200ms};

    /** Invoke the stored library callback from a worker thread. */
    std::future<::nst::ActuationStatus> request(const ::nst::DeviceLocator& loc,
                                                float watts)
    {
        return std::async(std::launch::async, [this, loc, watts] {
            return channel.callback(loc, watts);
        });
    }

    static bool ready(const std::future<::nst::ActuationStatus>& f)
    {
        return f.wait_for(0ms) == std::future_status::ready;
    }
};

} // namespace

// ------------------------------------------------------------- locator rule

TEST(KnobsLocator, DeviceUuidTextOrder)
{
    const auto bytes = locatorUuid({nst_identity::Tier::DeviceUuid,
                                    "6f1a2b3c-4d5e-4f60-8a9b-0c1d2e3f4a5b"});
    const std::array<uint8_t, 16> expect{0x6f, 0x1a, 0x2b, 0x3c, 0x4d, 0x5e,
                                         0x4f, 0x60, 0x8a, 0x9b, 0x0c, 0x1d,
                                         0x2e, 0x3f, 0x4a, 0x5b};
    EXPECT_EQ(bytes, expect);
    // Upper case and bare 32-digit forms give the same bytes.
    EXPECT_EQ(locatorUuid({nst_identity::Tier::DeviceUuid,
                           "6F1A2B3C-4D5E-4F60-8A9B-0C1D2E3F4A5B"}),
              expect);
    EXPECT_EQ(locatorUuid({nst_identity::Tier::DeviceUuid,
                           "6f1a2b3c4d5e4f608a9b0c1d2e3f4a5b"}),
              expect);
}

TEST(KnobsLocator, DeviceUuidRejectsBadText)
{
    EXPECT_THROW(locatorUuid({nst_identity::Tier::DeviceUuid, ""}),
                 std::invalid_argument);
    EXPECT_THROW(locatorUuid({nst_identity::Tier::DeviceUuid, "GPU_0"}),
                 std::invalid_argument);
    EXPECT_THROW(locatorUuid({nst_identity::Tier::DeviceUuid,
                              "6f1a2b3c-4d5e-4f60-8a9b-0c1d2e3f4a"}),
                 std::invalid_argument);
    EXPECT_THROW(locatorUuid({nst_identity::Tier::DeviceUuid,
                              "6f1a2b3c4d5e-4f60-8a9b-0c1d2e3f4a5b"}),
                 std::invalid_argument);
    // non-hex digit, 33 digits, hyphen inside a group
    EXPECT_THROW(locatorUuid({nst_identity::Tier::DeviceUuid,
                              "6f1a2b3c-4d5e-4f60-8a9b-0c1d2e3f4a5g"}),
                 std::invalid_argument);
    EXPECT_THROW(locatorUuid({nst_identity::Tier::DeviceUuid,
                              "6f1a2b3c4d5e4f608a9b0c1d2e3f4a5b1"}),
                 std::invalid_argument);
    EXPECT_THROW(locatorUuid({nst_identity::Tier::DeviceUuid,
                              "6f1a2b3c-4d5e4f60-8a9b-0c1d2e3f4a5b-"}),
                 std::invalid_argument);
}

TEST(KnobsStatus, EveryStatusHasAName)
{
    EXPECT_STREQ(statusName(Status::Ok), "Ok");
    EXPECT_STREQ(statusName(Status::InvalidValue), "InvalidValue");
    EXPECT_STREQ(statusName(Status::Failed), "Failed");
    EXPECT_STREQ(statusName(Status::Unsupported), "Unsupported");
    EXPECT_STREQ(statusName(Status::InvalidKnob), "InvalidKnob");
    EXPECT_STREQ(statusName(Status::Timeout), "Timeout");
    EXPECT_STREQ(statusName(Status::Count), "?");
}

TEST(KnobsLocator, OtherTiersDigestTheValue)
{
    const Identity serial{nst_identity::Tier::FruSerial, "1234567890"};
    const auto a = locatorUuid(serial);
    const auto b = locatorUuid(serial);
    EXPECT_EQ(a, b);
    EXPECT_NE(a, locatorUuid({nst_identity::Tier::FruSerial, "1234567891"}));
    const std::array<uint8_t, 16> zero{};
    EXPECT_NE(a, zero);
}

TEST(KnobsLocator, MakeLocatorCarriesIndex)
{
    const auto loc = makeLocator(gpuMeta(kGpuUuid, 3));
    EXPECT_EQ(loc.index, 3u);
    EXPECT_EQ(loc.uuid[0], 0x6f);
}

// ----------------------------------------------------------- status mapping

TEST(KnobsStatus, MappingIsTheOnlyTable)
{
    EXPECT_EQ(toActuationStatus(Status::Ok), ::nst::ActuationStatus::OK);
    EXPECT_EQ(toActuationStatus(Status::InvalidValue),
              ::nst::ActuationStatus::INVALID_VALUE);
    EXPECT_EQ(toActuationStatus(Status::Failed),
              ::nst::ActuationStatus::FAILED);
    EXPECT_EQ(toActuationStatus(Status::Unsupported),
              ::nst::ActuationStatus::UNSUPPORTED);
    EXPECT_EQ(toActuationStatus(Status::InvalidKnob),
              ::nst::ActuationStatus::INVALID_KNOB);
    EXPECT_EQ(toActuationStatus(Status::Timeout),
              ::nst::ActuationStatus::FAILED);
    EXPECT_EQ(toNstKnobType(KnobType::GPUPower), ::nst::KnobType::GPU_POWER);
    EXPECT_EQ(toNstKnobType(KnobType::CPUPower), ::nst::KnobType::CPU_POWER);
}

// ------------------------------------------------ register / unregister

TEST_F(KnobsTest, RegisterAnnouncesAndUnregisterWithdraws)
{
    bool applied = false;
    ASSERT_EQ(
        KnobRegistration::Ok,
        registry.registerKnob(kKey, gpuMeta(), device, [&](float, Done d) {
        applied = true;
        d(Status::Ok);
    }));
    ASSERT_EQ(channel.announces.size(), 1u);
    EXPECT_EQ(channel.announces[0].device, &device);
    EXPECT_EQ(channel.announces[0].type, ::nst::KnobType::GPU_POWER);
    ASSERT_EQ(channel.announces[0].locators.size(), 1u);
    EXPECT_EQ(channel.announces[0].locators[0], makeLocator(gpuMeta()));
    EXPECT_TRUE(static_cast<bool>(channel.callback));
    EXPECT_EQ(registry.size(), 1u);
    EXPECT_EQ(registry.keyFor(makeLocator(gpuMeta())), kKey);

    // Second GPU on the same device/type: announced together.
    const std::string uuid2 = "00000000-0000-4000-8000-000000000002";
    ASSERT_EQ(KnobRegistration::Ok,
              registry.registerKnob(kKey2, gpuMeta(uuid2), device,
                                    [](float, Done d) { d(Status::Ok); }));
    ASSERT_EQ(channel.announces.size(), 2u);
    EXPECT_EQ(channel.announces[1].locators.size(), 2u);

    registry.unregisterKnob(kKey);
    ASSERT_EQ(channel.announces.size(), 3u);
    ASSERT_EQ(channel.announces[2].locators.size(), 1u);
    EXPECT_EQ(channel.announces[2].locators[0], makeLocator(gpuMeta(uuid2)));
    EXPECT_FALSE(registry.keyFor(makeLocator(gpuMeta())).has_value());

    registry.unregisterKnob(kKey2);
    ASSERT_EQ(channel.announces.size(), 4u);
    EXPECT_TRUE(channel.announces[3].locators.empty()); // library removes it
    EXPECT_EQ(registry.size(), 0u);

    registry.unregisterKnob(kKey2); // unknown key: no announce
    EXPECT_EQ(channel.announces.size(), 4u);
    EXPECT_FALSE(applied);
}

TEST_F(KnobsTest, RegisterWithoutApplyIsRefusedAsNoApply)
{
    EXPECT_EQ(registry.registerKnob(kKey, gpuMeta(), device, Apply{}),
              KnobRegistration::NoApply);
    EXPECT_TRUE(channel.announces.empty());
    EXPECT_EQ(registry.size(), 0u);
}

TEST_F(KnobsTest, RegisterWithAnIdentityThatYieldsNoLocatorIsInvalidIdentity)
{
    // Tier DeviceUuid with text that is not a UUID: makeLocator throws.
    EXPECT_EQ(registry.registerKnob(kKey, gpuMeta("not-a-uuid"), device,
                                    [](float, Done d) { d(Status::Ok); }),
              KnobRegistration::InvalidIdentity);
    EXPECT_TRUE(channel.announces.empty());
    EXPECT_EQ(registry.size(), 0u);
}

TEST_F(KnobsTest, RegisterOfALocatorBehindAnotherKeyIsLocatorTaken)
{
    ASSERT_EQ(KnobRegistration::Ok,
              registry.registerKnob(kKey, gpuMeta(), device,
                                    [](float, Done d) { d(Status::Ok); }));
    // Same locator behind a different key: refused, no announce, the first
    // key keeps the locator.
    EXPECT_EQ(registry.registerKnob(kKey2, gpuMeta(), device,
                                    [](float, Done d) { d(Status::Ok); }),
              KnobRegistration::LocatorTaken);
    EXPECT_EQ(channel.announces.size(), 1u);
    EXPECT_EQ(registry.size(), 1u);
    EXPECT_EQ(registry.keyFor(makeLocator(gpuMeta())), kKey);
}

TEST(KnobsRegistration, EveryReasonHasAName)
{
    EXPECT_STREQ(knobRegistrationName(KnobRegistration::Ok), "ok");
    EXPECT_STREQ(knobRegistrationName(KnobRegistration::NoApply), "no_apply");
    EXPECT_STREQ(knobRegistrationName(KnobRegistration::InvalidIdentity),
                 "invalid_identity");
    EXPECT_STREQ(knobRegistrationName(KnobRegistration::LocatorTaken),
                 "locator_taken");
    EXPECT_STREQ(knobRegistrationName(KnobRegistration::Busy), "busy");
}

TEST_F(KnobsTest, AnnounceFailureIsCountedAndKnobKept)
{
    channel.throwOnSetKnobs = true;
    EXPECT_EQ(KnobRegistration::Ok,
              registry.registerKnob(kKey, gpuMeta(), device,
                                    [](float, Done d) { d(Status::Ok); }));
    EXPECT_EQ(registry.counters().announceFailed, 1u);
    EXPECT_EQ(registry.size(), 1u);
    channel.throwOnSetKnobs = false;
    registry.unregisterKnob(kKey);
    ASSERT_EQ(channel.announces.size(), 1u);
    EXPECT_TRUE(channel.announces[0].locators.empty());
}

// --------------------------------------------------------------- onRequest

TEST_F(KnobsTest, RequestPostsToTheLoopAndNeverAppliesOnTheCaller)
{
    std::thread::id applyThread;
    float appliedWatts = 0;
    ASSERT_EQ(
        KnobRegistration::Ok,
        registry.registerKnob(kKey, gpuMeta(), device, [&](float w, Done d) {
        applyThread = std::this_thread::get_id();
        appliedWatts = w;
        d(Status::Ok);
    }));

    auto fut = request(makeLocator(gpuMeta()), 450.0F);
    // The worker is blocked until this (loop) thread runs the posted job.
    loop.runUntil([&] { return ready(fut); });
    ASSERT_TRUE(ready(fut));
    EXPECT_EQ(fut.get(), ::nst::ActuationStatus::OK);

    EXPECT_EQ(applyThread, std::this_thread::get_id());
    ASSERT_EQ(loop.postThreads.size(), 1u);
    EXPECT_NE(loop.postThreads[0], std::this_thread::get_id());
    EXPECT_NE(applyThread, loop.postThreads[0]);
    EXPECT_FLOAT_EQ(appliedWatts, 450.0F);

    const auto c = registry.counters();
    EXPECT_EQ(c.received, 1u);
    EXPECT_EQ(c.applied, 1u);
    EXPECT_EQ(c.perStatus[static_cast<size_t>(Status::Ok)], 1u);
}

TEST_F(KnobsTest, ApplyOutcomesMapToWireStatus)
{
    Status next = Status::Ok;
    ASSERT_EQ(KnobRegistration::Ok,
              registry.registerKnob(kKey, gpuMeta(), device,
                                    [&](float, Done d) { d(next); }));
    const struct
    {
        Status in;
        ::nst::ActuationStatus out;
    } table[] = {
        {Status::Ok, ::nst::ActuationStatus::OK},
        {Status::InvalidValue, ::nst::ActuationStatus::INVALID_VALUE},
        {Status::Failed, ::nst::ActuationStatus::FAILED},
        {Status::Unsupported, ::nst::ActuationStatus::UNSUPPORTED},
    };
    for (const auto& row : table)
    {
        next = row.in;
        auto fut = request(makeLocator(gpuMeta()), 300.0F);
        loop.runUntil([&] { return ready(fut); });
        ASSERT_TRUE(ready(fut));
        EXPECT_EQ(fut.get(), row.out) << statusName(row.in);
    }
    const auto c = registry.counters();
    EXPECT_EQ(c.received, 4u);
    EXPECT_EQ(c.applied, 1u);
    EXPECT_EQ(c.perStatus[static_cast<size_t>(Status::InvalidValue)], 1u);
    EXPECT_EQ(c.perStatus[static_cast<size_t>(Status::Failed)], 1u);
    EXPECT_EQ(c.perStatus[static_cast<size_t>(Status::Unsupported)], 1u);
}

TEST_F(KnobsTest, ApplyThrowingIsFailed)
{
    ASSERT_EQ(KnobRegistration::Ok,
              registry.registerKnob(kKey, gpuMeta(), device, [](float, Done) {
        throw std::runtime_error("setter threw");
    }));
    auto fut = request(makeLocator(gpuMeta()), 300.0F);
    loop.runUntil([&] { return ready(fut); });
    ASSERT_TRUE(ready(fut));
    EXPECT_EQ(fut.get(), ::nst::ActuationStatus::FAILED);
}

TEST_F(KnobsTest, UnknownLocatorIsInvalidKnobWithoutPosting)
{
    ASSERT_EQ(KnobRegistration::Ok,
              registry.registerKnob(kKey, gpuMeta(), device,
                                    [](float, Done d) { d(Status::Ok); }));
    ::nst::DeviceLocator other = makeLocator(gpuMeta());
    other.index = 7;
    // No loop run needed: the answer comes straight from the lookup.
    EXPECT_EQ(registry.onRequest(other, 300.0F),
              ::nst::ActuationStatus::INVALID_KNOB);
    EXPECT_EQ(loop.pending(), 0u);
    const auto c = registry.counters();
    EXPECT_EQ(c.unknownLocator, 1u);
    EXPECT_EQ(c.perStatus[static_cast<size_t>(Status::InvalidKnob)], 1u);
}

TEST_F(KnobsTest, NoDoneWithinTimeoutIsFailedAndLateDoneIgnored)
{
    Done parked;
    ASSERT_EQ(
        KnobRegistration::Ok,
        registry.registerKnob(kKey, gpuMeta(), device, [&](float, Done d) {
        parked = std::move(d); // never completes in time
    }));
    auto fut = request(makeLocator(gpuMeta()), 300.0F);
    loop.runUntil([&] { return ready(fut); }, 1000ms);
    ASSERT_TRUE(ready(fut));
    EXPECT_EQ(fut.get(), ::nst::ActuationStatus::FAILED);
    auto c = registry.counters();
    EXPECT_EQ(c.timeouts, 1u);
    EXPECT_EQ(c.perStatus[static_cast<size_t>(Status::Timeout)], 1u);

    ASSERT_TRUE(static_cast<bool>(parked));
    parked(Status::Ok); // late: must not crash or count as applied
    c = registry.counters();
    EXPECT_EQ(c.applied, 0u);

    // The knob is free again after the timeout.
    bool applied = false;
    ASSERT_EQ(
        KnobRegistration::Ok,
        registry.registerKnob(kKey, gpuMeta(), device, [&](float, Done d) {
        applied = true;
        d(Status::Ok);
    }));
    auto fut2 = request(makeLocator(gpuMeta()), 300.0F);
    loop.runUntil([&] { return ready(fut2); });
    ASSERT_TRUE(ready(fut2));
    EXPECT_EQ(fut2.get(), ::nst::ActuationStatus::OK);
    EXPECT_TRUE(applied);
}

TEST_F(KnobsTest, SecondRequestWhileInFlightIsRefusedNotQueued)
{
    Done inFlight;
    ASSERT_EQ(
        KnobRegistration::Ok,
        registry.registerKnob(kKey, gpuMeta(), device,
                              [&](float, Done d) { inFlight = std::move(d); }));
    auto first = request(makeLocator(gpuMeta()), 300.0F);
    // Run the loop until the first Apply has been handed its Done.
    loop.runUntil([&] { return static_cast<bool>(inFlight); });
    ASSERT_TRUE(static_cast<bool>(inFlight));
    EXPECT_FALSE(ready(first));

    // Second request for the same knob: refused immediately, nothing posted.
    auto second = request(makeLocator(gpuMeta()), 350.0F);
    ASSERT_EQ(second.wait_for(1000ms), std::future_status::ready);
    EXPECT_EQ(second.get(), ::nst::ActuationStatus::FAILED);
    EXPECT_EQ(loop.pending(), 0u);
    EXPECT_EQ(registry.counters().refusedBusy, 1u);

    // The first completes with the device result.
    inFlight(Status::Ok);
    ASSERT_EQ(first.wait_for(1000ms), std::future_status::ready);
    EXPECT_EQ(first.get(), ::nst::ActuationStatus::OK);
    const auto c = registry.counters();
    EXPECT_EQ(c.received, 2u);
    EXPECT_EQ(c.applied, 1u);
}

TEST_F(KnobsTest, TimeoutKeepsKnobBusyUntilDone)
{
    Done parked;
    bool park = true;
    ASSERT_EQ(
        KnobRegistration::Ok,
        registry.registerKnob(kKey, gpuMeta(), device, [&](float, Done d) {
        if (park)
        {
            parked = std::move(d); // the device is still working on it
        }
        else
        {
            d(Status::Ok);
        }
    }));
    auto first = request(makeLocator(gpuMeta()), 300.0F);
    loop.runUntil([&] { return ready(first); }, 1000ms);
    ASSERT_TRUE(ready(first));
    EXPECT_EQ(first.get(), ::nst::ActuationStatus::FAILED);
    EXPECT_EQ(registry.counters().timeouts, 1u);

    // The waiter gave up but the setter has not finished: still busy.
    auto second = request(makeLocator(gpuMeta()), 310.0F);
    ASSERT_EQ(second.wait_for(1000ms), std::future_status::ready);
    EXPECT_EQ(second.get(), ::nst::ActuationStatus::FAILED);
    EXPECT_EQ(registry.counters().refusedBusy, 1u);
    EXPECT_EQ(loop.pending(), 0u);

    ASSERT_TRUE(static_cast<bool>(parked));
    parked(Status::Ok); // late: frees the knob, is not counted as applied
    EXPECT_EQ(registry.counters().applied, 0u);

    park = false;
    auto third = request(makeLocator(gpuMeta()), 320.0F);
    loop.runUntil([&] { return ready(third); });
    ASSERT_TRUE(ready(third));
    EXPECT_EQ(third.get(), ::nst::ActuationStatus::OK);
    const auto c = registry.counters();
    EXPECT_EQ(c.received, 3u);
    EXPECT_EQ(c.applied, 1u);
    EXPECT_EQ(c.refusedBusy, 1u);
}

TEST_F(KnobsTest, RepeatedDoneDoesNotFreeALaterRequest)
{
    // A setter that calls done() twice: the second call arrives while a
    // later request holds the knob and must not free it.
    std::vector<Done> dones;
    ASSERT_EQ(
        KnobRegistration::Ok,
        registry.registerKnob(kKey, gpuMeta(), device, [&](float, Done d) {
        dones.push_back(d);
        if (dones.size() == 1)
        {
            d(Status::Ok); // the first request completes at once
        } // the second one is parked
    }));
    auto first = request(makeLocator(gpuMeta()), 300.0F);
    loop.runUntil([&] { return ready(first); });
    ASSERT_TRUE(ready(first));
    EXPECT_EQ(first.get(), ::nst::ActuationStatus::OK);

    auto second = request(makeLocator(gpuMeta()), 310.0F);
    loop.runUntil([&] { return dones.size() == 2; });
    ASSERT_EQ(dones.size(), 2u);
    EXPECT_FALSE(ready(second));

    dones[0](Status::Ok); // the first setter's repeated done(): ignored
    auto third = request(makeLocator(gpuMeta()), 320.0F);
    ASSERT_EQ(third.wait_for(1000ms), std::future_status::ready);
    EXPECT_EQ(third.get(), ::nst::ActuationStatus::FAILED); // still busy
    EXPECT_EQ(registry.counters().refusedBusy, 1u);
    EXPECT_EQ(loop.pending(), 0u);

    dones[1](Status::Ok); // the real completion frees the knob
    ASSERT_EQ(second.wait_for(1000ms), std::future_status::ready);
    EXPECT_EQ(second.get(), ::nst::ActuationStatus::OK);
    const auto c = registry.counters();
    EXPECT_EQ(c.applied, 2u);
    EXPECT_EQ(c.received, 3u);
}

TEST(KnobsLifetime, LateDoneAfterRegistryDestructionIsSafe)
{
    // The daemon tears the registry down while a setter is still running:
    // its Done fires into a table it owns a reference to, never into the
    // destroyed registry (ASan verifies).
    FakeChannel channel;
    FakeLoop loop;
    FakeDevice device;
    Done parked;
    auto registry = std::make_unique<KnobRegistry>(channel, loop.poster(),
                                                   50ms);
    ASSERT_EQ(
        KnobRegistration::Ok,
        registry->registerKnob(kKey, gpuMeta(), device,
                               [&](float, Done d) { parked = std::move(d); }));
    auto fut = std::async(std::launch::async, [&] {
        return channel.callback(makeLocator(gpuMeta()), 300.0F);
    });
    loop.runUntil(
        [&] { return fut.wait_for(0ms) == std::future_status::ready; }, 1000ms);
    ASSERT_EQ(fut.wait_for(0ms), std::future_status::ready);
    EXPECT_EQ(fut.get(), ::nst::ActuationStatus::FAILED); // timed out
    ASSERT_TRUE(static_cast<bool>(parked));
    EXPECT_EQ(registry->counters().timeouts, 1u);

    registry.reset();
    parked(Status::Ok); // late completion after the registry is gone
    parked(Status::Ok); // and repeated: still nothing to touch
}

TEST_F(KnobsTest, RegisterWhileInFlightIsRefused)
{
    Done inFlight;
    ASSERT_EQ(
        KnobRegistration::Ok,
        registry.registerKnob(kKey, gpuMeta(), device,
                              [&](float, Done d) { inFlight = std::move(d); }));
    ASSERT_EQ(channel.announces.size(), 1u);
    auto first = request(makeLocator(gpuMeta()), 300.0F);
    loop.runUntil([&] { return static_cast<bool>(inFlight); });
    ASSERT_TRUE(static_cast<bool>(inFlight));

    // Same key while its request is in flight: refused as Busy, old knob
    // kept.
    bool replaced = false;
    EXPECT_EQ(registry.registerKnob(kKey, gpuMeta(), device,
                                    [&](float, Done d) {
        replaced = true;
        d(Status::Ok);
    }),
              KnobRegistration::Busy);
    EXPECT_EQ(registry.counters().refusedBusyRegistration, 1u);
    EXPECT_EQ(channel.announces.size(), 1u);
    EXPECT_EQ(registry.size(), 1u);

    inFlight(Status::Ok); // the in-flight request still completes
    ASSERT_EQ(first.wait_for(1000ms), std::future_status::ready);
    EXPECT_EQ(first.get(), ::nst::ActuationStatus::OK);
    EXPECT_EQ(registry.counters().applied, 1u);

    // Free again: the replacement is accepted and announced.
    ASSERT_EQ(
        KnobRegistration::Ok,
        registry.registerKnob(kKey, gpuMeta(), device, [&](float, Done d) {
        replaced = true;
        d(Status::Ok);
    }));
    EXPECT_EQ(channel.announces.size(), 2u);
    auto second = request(makeLocator(gpuMeta()), 310.0F);
    loop.runUntil([&] { return ready(second); });
    ASSERT_TRUE(ready(second));
    EXPECT_EQ(second.get(), ::nst::ActuationStatus::OK);
    EXPECT_TRUE(replaced);
}

TEST_F(KnobsTest, PostFailureIsFailedAndFreesTheKnob)
{
    ASSERT_EQ(KnobRegistration::Ok,
              registry.registerKnob(kKey, gpuMeta(), device,
                                    [](float, Done d) { d(Status::Ok); }));
    loop.throwOnPost = true;
    EXPECT_EQ(registry.onRequest(makeLocator(gpuMeta()), 300.0F),
              ::nst::ActuationStatus::FAILED);
    EXPECT_EQ(registry.counters().postFailed, 1u);
    loop.throwOnPost = false;
    auto fut = request(makeLocator(gpuMeta()), 300.0F);
    loop.runUntil([&] { return ready(fut); });
    ASSERT_TRUE(ready(fut));
    EXPECT_EQ(fut.get(), ::nst::ActuationStatus::OK);
}

// ---------------------------------------------------------------- endpoint

TEST_F(KnobsTest, EndpointSetAgainReannouncesEveryGroup)
{
    // libnst drops every knob when the actuation endpoint is set empty, so
    // the registry must announce its groups again when an endpoint returns.
    ASSERT_EQ(KnobRegistration::Ok,
              registry.registerKnob(kKey, gpuMeta(), device,
                                    [](float, Done d) { d(Status::Ok); }));
    ASSERT_EQ(channel.announces.size(), 1u);

    registry.applyEndpoint("");
    EXPECT_EQ(channel.announces.size(), 1u); // nothing to announce to

    registry.applyEndpoint("tcp://198.51.100.1:9100");
    ASSERT_EQ(channel.announces.size(), 2u);
    EXPECT_EQ(channel.announces[1].device, &device);
    EXPECT_EQ(channel.announces[1].type, ::nst::KnobType::GPU_POWER);
    ASSERT_EQ(channel.announces[1].locators.size(), 1u);
    EXPECT_EQ(channel.announces[1].locators[0], makeLocator(gpuMeta()));

    // A refused endpoint change announces nothing and is counted.
    channel.throwOnSetEndpoint = true;
    EXPECT_FALSE(registry.applyEndpoint("tcp://198.51.100.1:9101"));
    EXPECT_EQ(channel.announces.size(), 2u);
    EXPECT_EQ(registry.counters().announceFailed, 1u);
}

TEST_F(KnobsTest, ApplyEndpointEmptyAndSetReachTheChannel)
{
    EXPECT_TRUE(registry.applyEndpoint(""));
    ASSERT_EQ(channel.endpoints.size(), 1u);
    EXPECT_EQ(channel.endpoints[0], "");
    EXPECT_EQ(registry.endpoint(), "");

    EXPECT_TRUE(registry.applyEndpoint("tcp://198.51.100.1:9100"));
    ASSERT_EQ(channel.endpoints.size(), 2u);
    EXPECT_EQ(channel.endpoints[1], "tcp://198.51.100.1:9100");
    EXPECT_EQ(registry.endpoint(), "tcp://198.51.100.1:9100");

    channel.throwOnSetEndpoint = true;
    // library refused: reported, counted, state kept
    EXPECT_FALSE(registry.applyEndpoint(""));
    EXPECT_EQ(channel.endpoints.size(), 2u);
    EXPECT_EQ(registry.endpoint(), "tcp://198.51.100.1:9100");
    EXPECT_EQ(registry.counters().announceFailed, 1u);
}

TEST_F(KnobsTest, LocatorIsKnownForRegisteredKeysOnly)
{
    EXPECT_FALSE(registry.locatorFor(kKey).has_value());
    ASSERT_EQ(
        KnobRegistration::Ok,
        registry.registerKnob(kKey, gpuMeta(kGpuUuid, 3), device,
                              [](float, Done done) { done(Status::Ok); }));
    const auto loc = registry.locatorFor(kKey);
    ASSERT_TRUE(loc.has_value());
    EXPECT_EQ(loc->index, 3u);
    EXPECT_EQ(*loc, makeLocator(gpuMeta(kGpuUuid, 3)));
}

TEST_F(KnobsTest, ReplacingAKnobOnAnotherTypeReannouncesTheOldGroup)
{
    ASSERT_EQ(
        KnobRegistration::Ok,
        registry.registerKnob(kKey, gpuMeta(), device,
                              [](float, Done done) { done(Status::Ok); }));
    ASSERT_EQ(channel.announces.size(), 1u);
    auto cpu = gpuMeta();
    cpu.type = KnobType::CPUPower;
    ASSERT_EQ(KnobRegistration::Ok,
              registry.registerKnob(kKey, cpu, device, [](float, Done done) {
        done(Status::Ok);
    }));
    // The GPU group is announced again without the knob, then the CPU one.
    ASSERT_EQ(channel.announces.size(), 3u);
    EXPECT_EQ(channel.announces[1].type, ::nst::KnobType::GPU_POWER);
    EXPECT_TRUE(channel.announces[1].locators.empty());
    EXPECT_EQ(channel.announces[2].type, ::nst::KnobType::CPU_POWER);
    EXPECT_EQ(channel.announces[2].locators.size(), 1u);
}

TEST_F(KnobsTest, PostFailureFailsTheRequestAndFreesTheKnob)
{
    ASSERT_EQ(
        KnobRegistration::Ok,
        registry.registerKnob(kKey, gpuMeta(), device,
                              [](float, Done done) { done(Status::Ok); }));
    loop.throwOnPost = true;
    auto f = request(makeLocator(gpuMeta()), 100.0f);
    EXPECT_EQ(f.get(), ::nst::ActuationStatus::FAILED);
    EXPECT_EQ(registry.counters().postFailed, 1u);
    loop.throwOnPost = false;
    auto g = request(makeLocator(gpuMeta()), 100.0f);
    loop.runUntil([&] { return ready(g); });
    EXPECT_EQ(g.get(), ::nst::ActuationStatus::OK); // not left busy
}

TEST_F(KnobsTest, UnknownKeyUnregisterIsANoOp)
{
    registry.unregisterKnob(kKey2); // never registered
    EXPECT_TRUE(channel.announces.empty());
    EXPECT_EQ(registry.size(), 0u);
}

// ------------------------------------------------------- remaining edges

TEST(KnobsLocator, BareTextShorterThanAUuidIsRejected)
{
    // No hyphen to trip over, every character hex, but not 32 of them.
    EXPECT_THROW(locatorUuid({nst_identity::Tier::DeviceUuid, "6f1a2b3c"}),
                 std::invalid_argument);
    EXPECT_THROW(locatorUuid({nst_identity::Tier::DeviceUuid,
                              "6f1a2b3c4d5e4f608a9b0c1d2e3f4a"}),
                 std::invalid_argument);
}

TEST(KnobsStatus, ValuesOutsideTheTablesAreNamedNotMapped)
{
    EXPECT_EQ(toActuationStatus(Status::Count),
              ::nst::ActuationStatus::INTERNAL_ERROR);
    EXPECT_STREQ(knobRegistrationName(KnobRegistration::Ok), "ok");
    EXPECT_STREQ(knobRegistrationName(KnobRegistration::NoApply), "no_apply");
    EXPECT_STREQ(knobRegistrationName(KnobRegistration::InvalidIdentity),
                 "invalid_identity");
    EXPECT_STREQ(knobRegistrationName(KnobRegistration::LocatorTaken),
                 "locator_taken");
    EXPECT_STREQ(knobRegistrationName(KnobRegistration::Busy), "busy");
    EXPECT_STREQ(knobRegistrationName(static_cast<KnobRegistration>(255)),
                 "unknown");
}

TEST_F(KnobsTest, EndpointSetAgainAnnouncesAGroupOnceForAllItsKnobs)
{
    // Two knobs of one device and type are one group: one announce with
    // both locators, not one per knob.
    ASSERT_EQ(KnobRegistration::Ok,
              registry.registerKnob(kKey, gpuMeta(kGpuUuid, 0), device,
                                    [](float, Done d) { d(Status::Ok); }));
    ASSERT_EQ(KnobRegistration::Ok,
              registry.registerKnob(kKey2, gpuMeta(kGpuUuid, 1), device,
                                    [](float, Done d) { d(Status::Ok); }));
    ASSERT_EQ(channel.announces.size(), 2u);
    EXPECT_TRUE(registry.applyEndpoint("tcp://198.51.100.1:9100"));
    ASSERT_EQ(channel.announces.size(), 3u);
    EXPECT_EQ(channel.announces[2].device, &device);
    EXPECT_EQ(channel.announces[2].locators.size(), 2u);
}

TEST_F(KnobsTest, ReplacingAKnobOnAnotherDeviceReannouncesTheOldDevice)
{
    FakeDevice other;
    ASSERT_EQ(KnobRegistration::Ok,
              registry.registerKnob(kKey, gpuMeta(), device,
                                    [](float, Done d) { d(Status::Ok); }));
    ASSERT_EQ(channel.announces.size(), 1u);
    ASSERT_EQ(KnobRegistration::Ok,
              registry.registerKnob(kKey, gpuMeta(), other,
                                    [](float, Done d) { d(Status::Ok); }));
    // The old device is announced without the knob, then the new one with.
    ASSERT_EQ(channel.announces.size(), 3u);
    EXPECT_EQ(channel.announces[1].device, &device);
    EXPECT_TRUE(channel.announces[1].locators.empty());
    EXPECT_EQ(channel.announces[2].device, &other);
    EXPECT_EQ(channel.announces[2].locators.size(), 1u);
    // Same device and type again: nothing to re-announce for the old one.
    ASSERT_EQ(KnobRegistration::Ok,
              registry.registerKnob(kKey, gpuMeta(), other,
                                    [](float, Done d) { d(Status::Ok); }));
    EXPECT_EQ(channel.announces.size(), 4u);
}

TEST_F(KnobsTest, DoneOfAnEarlierRegistrationDoesNotFreeTheNewKnob)
{
    // A request is in flight; the setter never completes; the knob is
    // withdrawn and declared again. The late Done of the earlier
    // registration matches nothing, and the new knob answers at once.
    Done late;
    std::mutex mu;
    ASSERT_EQ(
        KnobRegistration::Ok,
        registry.registerKnob(kKey, gpuMeta(), device, [&](float, Done d) {
        std::lock_guard<std::mutex> lock(mu);
        late = std::move(d);
    }));
    auto f = request(makeLocator(gpuMeta()), 100.0f);
    loop.runUntil([&] {
        std::lock_guard<std::mutex> lock(mu);
        return static_cast<bool>(late);
    });
    EXPECT_EQ(f.get(), ::nst::ActuationStatus::FAILED); // timed out
    EXPECT_EQ(registry.counters().timeouts, 1u);
    registry.unregisterKnob(kKey);
    Done fresh;
    ASSERT_EQ(
        KnobRegistration::Ok,
        registry.registerKnob(kKey, gpuMeta(), device, [&](float, Done d) {
        std::lock_guard<std::mutex> lock(mu);
        fresh = std::move(d);
    }));
    // The replacement's own request is in flight when the old Done runs:
    // an old Done that wrongly freed the replacement would show here.
    auto g = request(makeLocator(gpuMeta()), 90.0f);
    loop.runUntil([&] {
        std::lock_guard<std::mutex> lock(mu);
        return static_cast<bool>(fresh);
    });
    {
        std::lock_guard<std::mutex> lock(mu);
        late(Status::Ok); // ignored: another generation holds the key
    }
    loop.runUntil([&] { return loop.pending() == 0; });
    EXPECT_FALSE(ready(g));
    // Still busy with its own request: a third request is refused.
    auto h = request(makeLocator(gpuMeta()), 80.0f);
    ASSERT_EQ(h.wait_for(1000ms), std::future_status::ready);
    EXPECT_EQ(h.get(), ::nst::ActuationStatus::FAILED);
    EXPECT_EQ(registry.counters().refusedBusy, 1u);
    // Its own Done completes it, and the knob answers again.
    {
        std::lock_guard<std::mutex> lock(mu);
        fresh(Status::Ok);
        fresh = Done{}; // the next request hands over a new one
    }
    loop.runUntil([&] { return ready(g); });
    EXPECT_EQ(g.get(), ::nst::ActuationStatus::OK);
    auto again = request(makeLocator(gpuMeta()), 70.0f);
    loop.runUntil([&] {
        std::lock_guard<std::mutex> lock(mu);
        return static_cast<bool>(fresh);
    });
    {
        std::lock_guard<std::mutex> lock(mu);
        fresh(Status::Ok);
    }
    loop.runUntil([&] { return ready(again); });
    EXPECT_EQ(again.get(), ::nst::ActuationStatus::OK);
}
