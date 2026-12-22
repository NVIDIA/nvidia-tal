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

#pragma once

#include <shm_common.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
namespace tal
{
namespace nst
{
struct Definition; // nst/types.hpp: a generated constant
}

struct TelemetryData
{
    std::string devicePath; // Dbus object path of telemetry object.
    std::string interface;  // Phosphor D-Bus interface of telemetry object.
    std::string propName;   // Metric name.
    std::vector<uint8_t> rawData; // Raw data of the value.
    int rc;                       // Set this value to non zero for nan update.
    nv::sensor_aggregation::DbusVariantType value; // Metric value.
    std::string associatedEntityPath; // Optional for other metrics. Required
                                      // for platform environment metrics.
    uint64_t timestamp;               // Timestamp of the telemetry update.
    // --- NST producer contract v3: the two static facts of a value
    // ride on the record; appended after timestamp so positional initializers
    // of the eight fields above compile unchanged. Neither allocates.
    // The generated catalog constant this value is (tal::nst::<schema>::
    // <sensor>), or null: not a NST value (the module takes its legacy path).
    const tal::nst::Definition* definition = nullptr;
    // The identity of the device the value belongs to: an opaque, stable,
    // per-device text the producer owns (on VR: the device position text,
    // GPU_0 or CPU_1; see lib/nst/README.md "Device identity"). The
    // module never parses it; it hashes it into the DeviceURN, compares it
    // by content and keys describeDevice/registerKnob on it. Empty: the
    // device is not discovered yet and the value is dropped.
    // LIFETIME RULE (contract v3): this is a view into a buffer the
    // producer owns. The buffer must outlive the batch flush that carries the
    // record: a producer flushes (updateAggregateTelemetry) before it destroys
    // or reassigns the buffer the view points into. The module copies the
    // identity at first sight and compares the view's content afterwards; it
    // never keeps the view. Both new members carry a default member
    // initializer: GCC's -Wmissing-field-initializers (-Wextra, -Werror in
    // the OpenBMC builds) does not fire for them when a producer's
    // eight-field positional initializer leaves them out.
    std::string_view identity = {};
    // How often the producer updates this value, in milliseconds: the
    // producer's own polling fact for this sensor (its cycle time for a
    // sensor read every cycle, its refresh limit for one read in turn).
    // 0: not stated. The module does not act on it: it is reported in the
    // device read-out beside the sensor id. Appended last with a default
    // member initializer, so the initializers of the fields above compile
    // unchanged.
    uint32_t periodMs = 0;
};
} // namespace tal
