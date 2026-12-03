/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION &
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
 * Unit tests for a producer that does not stream: namespaceInit with
 * tal::Streaming::Off.
 *
 * namespaceInit runs once per process (the file-static `talInit` flag in
 * tal.cpp cannot be reset), so this case has its own executable; the tests
 * are ordered: the init test runs first, the others read the state it left.
 */

#include "tal.hpp"

#include <filesystem>
#include <functional>
#include <iterator>

#include <gtest/gtest.h>

using namespace tal;
using namespace tal::nst;

namespace
{
/** Threads of this process, as the kernel lists them. */
size_t threadCount()
{
    return static_cast<size_t>(
        std::distance(std::filesystem::directory_iterator("/proc/self/task"),
                      std::filesystem::directory_iterator{}));
}
} // namespace

TEST(TalStreamingOff, ProducerInitStartsNoThread)
{
    // A producer without streaming: the other modules are initialized, the
    // NST module is not created, so its worker thread never starts.
    const size_t before = threadCount();
    EXPECT_TRUE(TelemetryAggregator::namespaceInit(
        ProcessType::Producer, "test-proc", Streaming::Off));
    EXPECT_EQ(threadCount(), before);
}

TEST(TalStreamingOff, NstStatisticsAreEmpty)
{
    EXPECT_TRUE(TelemetryAggregator::statistics("nst").empty());
}

TEST(TalStreamingOff, NstCallsAreInert)
{
    EXPECT_NO_THROW(TelemetryAggregator::describeDevice("id", DeviceInfo{}));
    EXPECT_FALSE(
        TelemetryAggregator::registerKnob("/d", "i", "p", KnobMeta{}, {}, {}));
    EXPECT_NO_THROW(TelemetryAggregator::unregisterKnob("/d", "i", "p"));
    EXPECT_TRUE(TelemetryAggregator::nstDevices().empty());
    EXPECT_FALSE(TelemetryAggregator::nstDevice("id").has_value());
    EXPECT_FALSE(TelemetryAggregator::nstParticipant().has_value());
    unsigned calls = 0;
    EXPECT_NO_THROW(TelemetryAggregator::onNstDeviceChanged(
        [&](const DeviceReadout&, bool) { ++calls; },
        [](std::function<void()> job) { job(); }));
    EXPECT_EQ(calls, 0u);
}
