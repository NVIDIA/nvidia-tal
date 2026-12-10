/*
 * SPDX-FileCopyrightText: Copyright (c) 2023-2024 NVIDIA CORPORATION &
 * AFFILIATES. All rights reserved. SPDX-License-Identifier: Apache-2.0
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * Unit tests for TelemetryAggregator (TAL core).
 *
 * The file-static `talInit` flag in tal.cpp cannot be reset between tests,
 * so tests are grouped and ordered to flow through states:
 *
 *   TalPreInit   – talInit == false (runs first in a fresh process)
 *   TalInit      – transitions talInit to true via namespaceInit
 *   TalPostInit  – talInit == true, modules registered with stubs
 *
 * SharedMemModule and SmBusModule are replaced by no-op stubs
 * (tal_shmem_stub.cpp / tal_smbus_stub.cpp) so there is no runtime
 * dependency on nv::shmem or real SMBus devices.
 */

#include "tal.hpp"
#include "tal_module.hpp"

#include <utility>

#include <gtest/gtest.h>

using namespace tal;
using namespace tal::nst;

// =========================================================================
// Hook contract: every registration and read-out hook a module may override
// is noexcept (tal_module.hpp), so the aggregator's forEachModule has no
// catch: a module contains and counts its own failures. If a hook loses
// noexcept, this fails to compile and the catch must come back with it.
// =========================================================================

namespace
{
struct ContractModule : TelemetryHandler
{
    bool namespaceInit(const std::string&) override
    {
        return true;
    }
    int updateTelemetry(const std::string&, const std::string&,
                        const std::string&, std::vector<uint8_t>&,
                        const uint64_t, int,
                        nv::sensor_aggregation::DbusVariantType&,
                        const std::string) override
    {
        return 0;
    }
    void updateAggregateTelemetry(std::vector<TelemetryData>&) override {}
    std::vector<nv::shmem::SensorValue> getAllMrds(const std::string&) override
    {
        return {};
    }
};

// A reference of any type for the noexcept operator (never called); the
// by-value std::function parameters are moved in, as the aggregator does.
template <typename T>
T& lv() noexcept;

static_assert(noexcept(lv<TelemetryHandler>().unregisterTelemetry(
    lv<std::string>(), lv<std::string>(), lv<std::string>())));
static_assert(noexcept(lv<TelemetryHandler>().describeDevice(
    lv<std::string_view>(), lv<DeviceInfo>())));
static_assert(noexcept(lv<TelemetryHandler>().registerKnob(
    lv<std::string>(), lv<std::string>(), lv<std::string>(), lv<KnobMeta>(),
    std::move(lv<KnobApply>()), std::move(lv<LoopPost>()))));
static_assert(noexcept(lv<TelemetryHandler>().unregisterKnob(
    lv<std::string>(), lv<std::string>(), lv<std::string>())));
static_assert(noexcept(lv<TelemetryHandler>().nstDevices()));
static_assert(
    noexcept(lv<TelemetryHandler>().nstDevice(lv<std::string_view>())));
static_assert(noexcept(lv<TelemetryHandler>().onNstDeviceChanged(
    std::move(lv<DeviceReadoutChanged>()), std::move(lv<LoopPost>()))));
static_assert(noexcept(lv<TelemetryHandler>().nstParticipant()));
static_assert(noexcept(lv<TelemetryHandler>().onNstParticipantChanged(
    std::move(lv<ParticipantChanged>()), std::move(lv<LoopPost>()))));
// statistics() is the one hook that may throw; the aggregator keeps its
// catch there and answers an empty snapshot.
static_assert(!noexcept(lv<TelemetryHandler>().statistics()));
} // namespace

TEST(TalContract, DefaultHooksOfAModuleAreInertAndNoexcept)
{
    ContractModule m;
    EXPECT_NO_THROW(m.unregisterTelemetry("/d", "i", "p"));
    EXPECT_NO_THROW(m.describeDevice("id", DeviceInfo{}));
    EXPECT_FALSE(m.registerKnob("/d", "i", "p", KnobMeta{}, {}, {}));
    EXPECT_NO_THROW(m.unregisterKnob("/d", "i", "p"));
    EXPECT_TRUE(m.nstDevices().empty());
    EXPECT_FALSE(m.nstDevice("id").has_value());
    EXPECT_NO_THROW(m.onNstDeviceChanged({}, {}));
    EXPECT_FALSE(m.nstParticipant().has_value());
    EXPECT_NO_THROW(m.onNstParticipantChanged({}, {}));
    EXPECT_TRUE(m.statistics().empty());
    EXPECT_TRUE(m.getMrdNamespaces().empty());
}

// =========================================================================
// Pre-init tests  (talInit starts as false in a fresh process)
// MUST run before any test calls namespaceInit.
// =========================================================================

TEST(TalPreInit, UpdateTelemetryBeforeInitIsNoOp)
{
    std::vector<uint8_t> rawData;
    nv::sensor_aggregation::DbusVariantType val;
    EXPECT_NO_THROW(TelemetryAggregator::updateTelemetry(
        "/xyz/sensor", "xyz.Sensor.Value", "Value", rawData, 0ULL, 0, val));
}

TEST(TalPreInit, UpdateAggregateTelemetryBeforeInitIsNoOp)
{
    std::vector<TelemetryData> data;
    EXPECT_NO_THROW(TelemetryAggregator::updateAggregateTelemetry(data));
}

TEST(TalPreInit, GetAllMrdsBeforeInitReturnsEmpty)
{
    auto result = TelemetryAggregator::getAllMrds("test-namespace");
    EXPECT_TRUE(result.empty());
}

TEST(TalPreInit, GetMrdNamespacesBeforeInitReturnsEmpty)
{
    auto result = TelemetryAggregator::getMrdNamespaces();
    EXPECT_TRUE(result.empty());
}

TEST(TalPreInit, StatisticsBeforeInitIsEmpty)
{
    EXPECT_TRUE(TelemetryAggregator::statistics("nst").empty());
}

TEST(TalPreInit, NstReadoutBeforeInitIsEmptyAndSubscribeIsDropped)
{
    EXPECT_TRUE(TelemetryAggregator::nstDevices().empty());
    EXPECT_FALSE(TelemetryAggregator::nstDevice("any").has_value());
    unsigned calls = 0;
    EXPECT_NO_THROW(TelemetryAggregator::onNstDeviceChanged(
        [&](const DeviceReadout&, bool) { ++calls; },
        [](std::function<void()> job) { job(); }));
    EXPECT_EQ(calls, 0u);
}

TEST(TalPreInit, NstParticipantBeforeInitIsEmptyAndSubscribeIsDropped)
{
    EXPECT_FALSE(TelemetryAggregator::nstParticipant().has_value());
    unsigned calls = 0;
    EXPECT_NO_THROW(TelemetryAggregator::onNstParticipantChanged(
        [&](const ParticipantReadout&) { ++calls; },
        [](std::function<void()> job) { job(); }));
    EXPECT_EQ(calls, 0u);
}

TEST(TalPreInit, RepeatCallsBeforeInitDoNotCrash)
{
    // Exercises the repeatFailCount throttling guard (> 5 calls) up to and
    // past the point where the throttled error is logged again.
    std::vector<uint8_t> rawData;
    nv::sensor_aggregation::DbusVariantType val;
    for (int i = 0; i <= TAL_INIT_FAIL_COUNT_LOOP; ++i)
    {
        TelemetryAggregator::updateTelemetry("/xyz/sensor", "xyz.Sensor.Value",
                                             "Value", rawData, 0ULL, 0, val);
    }
}

TEST(TalPreInit, RepeatAggregateTelemetryCallsBeforeInitDoNotCrash)
{
    std::vector<TelemetryData> data;
    for (int i = 0; i <= TAL_INIT_FAIL_COUNT_LOOP; ++i)
    {
        TelemetryAggregator::updateAggregateTelemetry(data);
    }
}

TEST(TalPreInit, UnregisterTelemetryBeforeInitIsNoOp)
{
    EXPECT_NO_THROW(TelemetryAggregator::unregisterTelemetry(
        "/xyz/sensor", "xyz.Sensor.Value", "Value"));
}

TEST(TalPreInit, DescribeDeviceBeforeInitIsNoOp)
{
    EXPECT_NO_THROW(TelemetryAggregator::describeDevice(
        "GPU-0", DeviceInfo{"guid", "model", "serial"}));
}

TEST(TalPreInit, RegisterKnobBeforeInitReturnsFalse)
{
    KnobMeta meta;
    EXPECT_FALSE(TelemetryAggregator::registerKnob(
        "/xyz/knob", "xyz.Control.Power", "PowerCap", meta,
        [](double, KnobDone) {}, [](std::function<void()> f) { f(); }));
}

TEST(TalPreInit, UnregisterKnobBeforeInitIsNoOp)
{
    EXPECT_NO_THROW(TelemetryAggregator::unregisterKnob(
        "/xyz/knob", "xyz.Control.Power", "PowerCap"));
}

// =========================================================================
// Init tests — call namespaceInit for the first (and only) time
// =========================================================================

TEST(TalInit, NamespaceInitAsClientReturnsTrue)
{
    // Client ProcessType: initTal() creates module instances but does NOT
    // call module->namespaceInit(), so no external I/O occurs.
    // Streaming::On: the post-init tests below reach the NST module through
    // the aggregator when it is built in; the default leaves it out.
    bool result = TelemetryAggregator::namespaceInit(
        ProcessType::Client, "test-proc", Streaming::On);
    EXPECT_TRUE(result);
}

TEST(TalInit, DoubleNamespaceInitReturnsFalse)
{
    // talInit is now true from the previous test; a second call must fail.
    bool result = TelemetryAggregator::namespaceInit(ProcessType::Client,
                                                     "test-proc");
    EXPECT_FALSE(result);
}

// =========================================================================
// Post-init tests — talInit is true, stub modules are registered
// =========================================================================

TEST(TalPostInit, GetMrdNamespacesReturnsStubbedValue)
{
    // SharedMemModule stub returns {"stub-namespace"}
    auto result = TelemetryAggregator::getMrdNamespaces();
    ASSERT_EQ(result.size(), 1u);
    EXPECT_EQ(result[0], "stub-namespace");
}

TEST(TalPostInit, GetAllMrdsDoesNotCrash)
{
    // Stub returns empty vector; just verify no throw
    EXPECT_NO_THROW(TelemetryAggregator::getAllMrds("any-namespace"));
}

TEST(TalPostInit, UpdateTelemetryDelegatesToModules)
{
    std::vector<uint8_t> rawData = {0x01, 0x02};
    nv::sensor_aggregation::DbusVariantType val;
    EXPECT_NO_THROW(TelemetryAggregator::updateTelemetry(
        "/xyz/sensor", "xyz.Sensor.Value", "Value", rawData, 12345ULL, 0, val));
}

TEST(TalPostInit, UpdateTelemetryWithNonZeroRcDelegatesToModules)
{
    std::vector<uint8_t> rawData;
    nv::sensor_aggregation::DbusVariantType val;
    // rc != 0 signals a NaN/error update — stub should handle gracefully
    EXPECT_NO_THROW(TelemetryAggregator::updateTelemetry(
        "/xyz/sensor", "xyz.Sensor.Value", "Value", rawData, 12345ULL, 1, val));
}

TEST(TalPostInit, UpdateAggregateTelemetryWithDataDelegatesToModules)
{
    std::vector<TelemetryData> data(2);
    data[0].devicePath = "/xyz/sensor/0";
    data[0].interface = "xyz.Sensor.Value";
    data[0].propName = "Value";
    data[0].rc = 0;
    data[0].timestamp = 100ULL;

    data[1] = data[0];
    data[1].devicePath = "/xyz/sensor/1";

    EXPECT_NO_THROW(TelemetryAggregator::updateAggregateTelemetry(data));
}

TEST(TalPostInit, SharedMemoryModuleIgnoresTheNewFields)
{
    // Contract v3: the two NST facts are appended after timestamp. The
    // eight-field positional initializer the producers use compiles
    // unchanged, the new fields default to "not a NST value", and the
    // shared-memory (and SMBus) module reads named fields only, so a record
    // carrying the facts goes through the aggregator untouched.
    static constexpr Definition def{1, 3, "die_temperature", "r1"};
    std::vector<TelemetryData> data;
    data.push_back(TelemetryData{"/xyz/sensor/0",
                                 "xyz.Sensor.Value",
                                 "Value",
                                 {},
                                 0,
                                 42.0,
                                 "/xyz/chassis/0",
                                 100ULL});
    EXPECT_EQ(data[0].definition, nullptr);
    EXPECT_TRUE(data[0].identity.empty());
    const std::string identity = "c6064bff-8abc-438e-9652-08b2d5e993c9";
    data.push_back(data[0]);
    data[1].devicePath = "/xyz/sensor/1";
    data[1].definition = &def;
    data[1].identity = identity;
    EXPECT_NO_THROW(TelemetryAggregator::updateAggregateTelemetry(data));
    EXPECT_EQ(data[1].definition, &def);
    EXPECT_EQ(data[1].identity, identity);
}

TEST(TalPostInit, UpdateAggregateTelemetryWithEmptyDataDoesNotCrash)
{
    std::vector<TelemetryData> empty;
    EXPECT_NO_THROW(TelemetryAggregator::updateAggregateTelemetry(empty));
}

TEST(TalPostInit, UpdateTelemetryWithAssociatedEntityPath)
{
    std::vector<uint8_t> rawData = {0xAB};
    nv::sensor_aggregation::DbusVariantType val;
    EXPECT_NO_THROW(TelemetryAggregator::updateTelemetry(
        "/xyz/sensor", "xyz.Sensor.Value", "Value", rawData, 99ULL, 0, val,
        "/xyz/chassis/0"));
}

// =========================================================================
// Post-init withdrawal tests -- the stub modules keep the TelemetryHandler
// defaults (no streaming module in this build), so every withdrawal is a
// no-op that does not throw.
// =========================================================================

TEST(TalPostInit, UnregisterTelemetryDelegatesToModules)
{
    EXPECT_NO_THROW(TelemetryAggregator::unregisterTelemetry(
        "/xyz/sensor", "xyz.Sensor.Value", "Value"));
}

TEST(TalPostInit, DescribeDeviceDelegatesToModules)
{
    // The stub modules keep the TelemetryHandler default (nothing stored).
    EXPECT_NO_THROW(TelemetryAggregator::describeDevice(
        "GPU-0", DeviceInfo{"guid", "model", {}}));
}

TEST(TalPostInit, RegisterKnobIsRefusedByNonStreamingModules)
{
    static constexpr KnobDefinition def{1, "power_limit", KnobType::GPUPower,
                                        true, ""};
    KnobMeta meta;
    meta.definition = &def;
    meta.identity = "GPU-0";
    bool applied = false;
    EXPECT_FALSE(TelemetryAggregator::registerKnob(
        "/xyz/knob", "xyz.Control.Power", "PowerCap", meta,
        [&applied](double, KnobDone) { applied = true; },
        [](std::function<void()> f) { f(); }));
    EXPECT_FALSE(applied);
}

TEST(TalPostInit, NstParticipantFollowsTheStreamingModule)
{
    // Without the streaming module the stub modules keep the
    // TelemetryHandler defaults: no participant read-out, no change
    // callback. With the module built in, the module answers Stopped (no
    // settings read in this process) and replays that once on subscription.
    unsigned calls = 0;
    EXPECT_NO_THROW(TelemetryAggregator::onNstParticipantChanged(
        [&](const ParticipantReadout&) { ++calls; },
        [](std::function<void()> job) { job(); }));
#ifdef ENABLE_NST
    ASSERT_TRUE(TelemetryAggregator::nstParticipant().has_value());
    EXPECT_EQ(TelemetryAggregator::nstParticipant()->state,
              ParticipantState::Stopped);
    EXPECT_LE(calls, 1u);
#else
    EXPECT_FALSE(TelemetryAggregator::nstParticipant().has_value());
    EXPECT_EQ(calls, 0u);
#endif
}

TEST(TalPostInit, ReadoutTypesDefaultConstruct)
{
    KnobReadout knob{};
    EXPECT_EQ(knob.locatorIndex, 0u);
    DeviceReadout device;
    EXPECT_TRUE(device.knobs.empty());
    ParticipantReadout participant;
    EXPECT_EQ(participant.state, ParticipantState::Stopped);
    EXPECT_FALSE(participant.connected);
}

TEST(TalPostInit, UnregisterKnobDelegatesToModules)
{
    EXPECT_NO_THROW(TelemetryAggregator::unregisterKnob(
        "/xyz/knob", "xyz.Control.Power", "PowerCap"));
}

TEST(TalPostInit, RepeatedUnregisterCallsDoNotCrash)
{
    for (int i = 0; i < 3; ++i)
    {
        TelemetryAggregator::unregisterTelemetry("/xyz/sensor",
                                                 "xyz.Sensor.Value", "Value");
    }
}

// =========================================================================
// Statistics -- an unknown module name is empty; the stub modules keep the
// TelemetryHandler default (empty); the NST module's snapshot is reachable
// through the aggregator when it is built in.
// =========================================================================

TEST(TalPostInit, StatisticsOfUnknownModuleIsEmpty)
{
    EXPECT_TRUE(TelemetryAggregator::statistics("unknown").empty());
    EXPECT_TRUE(TelemetryAggregator::statistics("").empty());
    EXPECT_TRUE(TelemetryAggregator::statistics("shmem").empty());
    EXPECT_NO_THROW(TelemetryAggregator::statistics("smbus"));
}

#ifdef ENABLE_NST
TEST(TalPostInit, NstStatisticsAreReachableThroughTheAggregator)
{
    const auto stats = TelemetryAggregator::statistics("nst");
    ASSERT_FALSE(stats.empty());
    ASSERT_TRUE(stats.count("nst.registered"));
    EXPECT_EQ(stats.at("nst.registered"), 0u);
    ASSERT_TRUE(stats.count("nst.updates_not_ready"));
    for (const auto& [name, value] : stats)
    {
        EXPECT_EQ(name.rfind("nst.", 0), 0u) << name;
    }
}

TEST(TalPostInit, NstReadoutIsReachableAndEmptyWithoutRegistrations)
{
    // The read API answers from the module (no registration yet: nothing);
    // a subscription is taken without a callback to deliver.
    EXPECT_TRUE(TelemetryAggregator::nstDevices().empty());
    EXPECT_FALSE(TelemetryAggregator::nstDevice("any").has_value());
    unsigned calls = 0;
    EXPECT_NO_THROW(TelemetryAggregator::onNstDeviceChanged(
        [&](const DeviceReadout&, bool) { ++calls; },
        [](std::function<void()> job) { job(); }));
    EXPECT_EQ(calls, 0u);
    EXPECT_TRUE(
        TelemetryAggregator::statistics("nst").count("nst.readout_updates"));
}
#else
TEST(TalPostInit, NstStatisticsAreEmptyWithoutTheModule)
{
    EXPECT_TRUE(TelemetryAggregator::statistics("nst").empty());
}

TEST(TalPostInit, NstReadoutIsEmptyWithoutTheModule)
{
    EXPECT_TRUE(TelemetryAggregator::nstDevices().empty());
    EXPECT_FALSE(TelemetryAggregator::nstDevice("any").has_value());
    EXPECT_NO_THROW(TelemetryAggregator::onNstDeviceChanged(
        [](const DeviceReadout&, bool) {},
        [](std::function<void()> job) { job(); }));
}
#endif
