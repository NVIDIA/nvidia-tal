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
#include "tal.hpp"
#include "utills.hpp"

#include <shm_common.h>

#include <phosphor-logging/lg2.hpp>

#include <cstdint>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace tal
{
enum class TalModule
{
    Smbus,
    SharedMem,
    Nst,
};

class TelemetryHandler
{
  public:
    // Method to initialize namespace specific operations
    /**
     * @brief Interface to initialize the namespace for module.
     *
     * @param[in] processName - process name of producer service
     * @return - bool value true if namespaceinit is success.
     */
    virtual bool namespaceInit(const std::string& processName) = 0;

    // Method to update telemetry
    /**
     * @brief interface to call update telemetry for each of the telemetry
     * module
     *
     * @param[in] devicePath - Device path of telemetry object.
     * @param[in] interface - Phosphor D-Bus interface of telemetry object.
     * @param[in] propName - Metric name.
     * @param[in] rawData - Raw data for the smbus interface.
     * @param[in] timestamp - Timestamp of telemetry object.
     * @param[in] rc - Set this value to non zero for nan update.
     * @param[in] value - Metric value.
     * @param[in] associatedEntityPath - optional for other metrics. Required
     * for platform environment metrics.
     */
    virtual int
        updateTelemetry(const std::string& devicePath,
                        const std::string& interface,
                        const std::string& propName,
                        std::vector<uint8_t>& rawData, const uint64_t timestamp,
                        int rc, nv::sensor_aggregation::DbusVariantType& value,
                        const std::string associatedEntityPath = {}) = 0;
    virtual void updateAggregateTelemetry(
        std::vector<tal::TelemetryData>& telemetryData) = 0;

    // Method to get all MRDs
    /**
     * @brief This Interface gives all metric report.
     *
     * @param[in] mrdNamespace - metric report definitions namespace
     * @return values - metric report definitions values. Incase of no elements
     * or absence of given namespace exception is thrown.
     */
    virtual std::vector<nv::shmem::SensorValue>
        getAllMrds(const std::string& mrdNamespace) = 0;

    // Method to get all metric repor collection from the shmem
    /**
     * @brief This API returns all metric report collection for a shared mem
     * namespace
     *
     * @return values - metric report collection values.
     */
    virtual std::vector<std::string> getMrdNamespaces()
    {
        return {};
    };

    /** Withdrawal of a streamed value (its sensor object is gone). A value
     *  registers itself at its first sight in updateAggregateTelemetry;
     *  modules that do not stream keep the default: nothing to do.
     *  The four registration calls below are noexcept: they run on the
     *  producer's loop, and nothing a module does may propagate into it
     *  (a module contains and counts its own failures). */
    virtual void unregisterTelemetry(const std::string& /*devicePath*/,
                                     const std::string& /*interface*/,
                                     const std::string& /*propName*/) noexcept
    {}
    /** The producer's device detail (tal.hpp tal::nst::DeviceInfo). Modules
     * that do not stream keep the default: nothing stored. */
    virtual void describeDevice(std::string_view /*identity*/,
                                const tal::nst::DeviceInfo& /*info*/) noexcept
    {}
    virtual bool registerKnob(const std::string& /*devicePath*/,
                              const std::string& /*interface*/,
                              const std::string& /*propName*/,
                              const tal::nst::KnobMeta& /*meta*/,
                              tal::nst::KnobApply /*apply*/,
                              tal::nst::LoopPost /*post*/) noexcept
    {
        return false;
    }
    virtual void unregisterKnob(const std::string& /*devicePath*/,
                                const std::string& /*interface*/,
                                const std::string& /*propName*/) noexcept
    {}

    /** The device read-out (tal.hpp nstDevices, nstDevice,
     *  onNstDeviceChanged). Modules that do not stream keep the defaults:
     *  no device, no callback. */
    virtual std::vector<tal::nst::DeviceReadout> nstDevices() const noexcept
    {
        return {};
    }
    virtual std::optional<tal::nst::DeviceReadout>
        nstDevice(std::string_view /*identity*/) const noexcept
    {
        return std::nullopt;
    }
    virtual void onNstDeviceChanged(tal::nst::DeviceReadoutChanged /*cb*/,
                                    tal::nst::LoopPost /*post*/) noexcept
    {}

    /** The participant read-out (tal.hpp nstParticipant,
     *  onNstParticipantChanged). Modules that do not take part in NST
     *  keep the defaults: no read-out, no callback (not a participant). */
    virtual std::optional<tal::nst::ParticipantReadout>
        nstParticipant() const noexcept
    {
        return std::nullopt;
    }
    virtual void onNstParticipantChanged(tal::nst::ParticipantChanged /*cb*/,
                                         tal::nst::LoopPost /*post*/) noexcept
    {}

    /** Module counters as flat `<module>.<name>` entries (snapshot, any
     *  thread). Modules without counters keep the default: empty. */
    virtual std::map<std::string, uint64_t> statistics() const
    {
        return {};
    }

    virtual ~TelemetryHandler() = default;
};
} // namespace tal
