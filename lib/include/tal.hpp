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
TAL will use the APIs defined in this header to update, intialise and get the
telemetry objects. APIs provided in this header will be used for

- Initialize and create the telemetry module
- Update Value and/OR Timestamp values
- get Value and/OR Timestamp values

Below are some examples on API usage, refer API documentation section in this
file for more details.

Init namespace:
*******************************************************************************
    This API is to initialize the each module specific namespace. This API takes
    the process name as input and enumeration of process type client or
producer. This API should also invokes the tal init which intializes the
telemetry modules  .

Update telemetry:
*******************************************************************************
    API to call update telemetry for each of the telemetry module. It will fan
    out update telemetry call to each telemetry module.

Get all MRDs:
*******************************************************************************
    This API returns all metric report definitions for a shared mem namespace
    others are skipped. This API should be used by MRD clients such as bmcweb.
*/

#pragma once

#include "nst/types.hpp"
#include "utills.hpp"

#include <shm_common.h>

#include <cstdint>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
// This value limits how many Tal init fail messages can be logged in a row.
// Assuming there are 50 sensors, with 1 error per sensor per second,
// this will log once per 10 minutes
#define TAL_INIT_FAIL_COUNT_LOOP 180000

namespace tal
{
enum class ProcessType
{
    Producer,
    Client
};

/** Whether the process takes the NST streaming module. Off keeps the module
 *  out of the process: it is not created, so there is no worker thread and
 *  no library session, and every NST call answers as it does in a build
 *  without the module. A service passes On only when it registers NST
 *  telemetry or knobs itself. */
enum class Streaming
{
    Off,
    On
};

class TelemetryAggregator
{
  public:
    // Function to initialize all modules
    /**
     * @brief API to initialize the namespace for each module and initialize tal
     * modules.
     *
     * @param[in] processName - process name of producer service
     * @param[in] ProcessType type - process type can be client or producer.
     * @param[in] streaming - whether this process takes the NST streaming
     *            module (see Streaming); ignored in a build without it.
     * @return - gives false if any of the namespaceinit fails.
     */
    static bool namespaceInit(ProcessType type,
                              const std::string& processName = {},
                              Streaming streaming = Streaming::Off);

    // Method to update telemetry for all modules
    /**
     * @brief API to call update telemetry for each of the telemetry module
     *
     * @param[in] devicePath - Device path of telemetry object.
     * @param[in] interface - Phosphor D-Bus interface of telemetry object.
     * @param[in] propName - Metric name.
     * @param[in] rawData - raw data of the value.
     * @param[in] value - Metric value.
     * @param[in] timestamp - Timestamp of telemetry object.
     * @param[in] rc - Set this value to non zero for nan update.
     * @param[in] associatedEntityPath - optional for other metrics. Required
     * for platform environment metrics.
     */
    static void updateTelemetry(const std::string& devicePath,
                                const std::string& interface,
                                const std::string& propName,
                                std::vector<uint8_t>& rawData,
                                const uint64_t timestamp, int rc,
                                nv::sensor_aggregation::DbusVariantType& value,
                                const std::string associatedEntityPath = {});

    /**
     * @brief API to call update aggregate telemetry for each of the telemetry
     * module.
     *
     * @param[in] telemetryData - Telemetry data to update.
     */
    static void
        updateAggregateTelemetry(std::vector<TelemetryData>& telemetryData);

    /** @brief Withdraw a streamed value's registration (its sensor object is
     *  gone). A value registers itself at its first sight in
     *  updateAggregateTelemetry (contract v3); this is the only
     *  registration call a producer makes. Never throws. */
    static void unregisterTelemetry(const std::string& devicePath,
                                    const std::string& interface,
                                    const std::string& propName) noexcept;

    /**
     * @brief Hand the module the device detail the producer holds (GPU and
     * switch from nsmd, CPU from pldmd). Every producer calls it for every
     * device it streams, as soon as it holds a fact, ideally before the
     * device's first value so the first manifest is final. How a producer
     * obtains the facts is its own business; the module makes no D-Bus
     * read for any device.
     *
     * An overlay, not a replace: empty fields keep the current values, so
     * facts may arrive one at a time; calls before the device's first value
     * accumulate and are applied at the first bind; after the bind each
     * real change re-adds the device's sensors and sends one manifest
     * (debounced 1 s); an unchanged repeat is a no-op; a field cannot be
     * cleared back to empty; the detail survives a device rebuild. A device
     * never described streams with the fallback detail (schema name as
     * model, identity text as id), which no Redfish property matches.
     *
     * Never blocks and never throws: the strings are copied under the
     * module's lock and one job is posted to its worker thread. An empty
     * `identity` is ignored (counted).
     *
     * @param identity - the device identity the producer feeds on its
     * records (opaque, stable, per-device text; on VR the device position
     * text, e.g. GPU_0).
     * @param info - the detail; empty fields keep the current values.
     */
    static void describeDevice(std::string_view identity,
                               const tal::nst::DeviceInfo& info) noexcept;

    /**
     * @brief Register a writable value as an actuation knob.
     * @param post - hop onto the producer's loop; Apply always runs through it.
     * @return true when a module accepted the knob.
     */
    static bool registerKnob(const std::string& devicePath,
                             const std::string& interface,
                             const std::string& propName,
                             const tal::nst::KnobMeta& meta,
                             tal::nst::KnobApply apply,
                             tal::nst::LoopPost post) noexcept;
    /** @brief Withdraw a knob (device gone). Never throws. */
    static void unregisterKnob(const std::string& devicePath,
                               const std::string& interface,
                               const std::string& propName) noexcept;

    /**
     * @brief The device read-out: every device the NST
     * module has a registration for, with its URN, detail as sent, sensor
     * ids and announced knobs (tal::nst::DeviceReadout; its deviceId, schemaId,
     * deviceUuidv8, sensorIds and knobs are the properties of
     * com.nvidia.Telemetry.Nst.Device, serialNumber and
     * catalogueRevision stay in the library). The producer publishes the
     * object on its own D-Bus service, on the device's inventory object
     * when it has one; the module serves nothing on D-Bus.
     *
     * A snapshot copied under the module's lock; callable from any thread;
     * empty before namespaceInit or without the NST module. Never throws.
     */
    static std::vector<tal::nst::DeviceReadout> nstDevices() noexcept;
    /**
     * @brief One device of nstDevices(), by the identity text the producer
     * put on its records; nullopt when the module holds no registration
     * for it. Any thread. Never throws.
     */
    static std::optional<tal::nst::DeviceReadout>
        nstDevice(std::string_view identity) noexcept;
    /**
     * @brief Subscribe to read-out changes. One subscriber per process: a
     * second call replaces the first (logged once). `cb` runs on the
     * producer's loop through `post` (tal_poster.hpp has a ready-made one),
     * never under a module lock and never on the module's worker thread.
     * Changes are coalesced per device: a device appearing, or its
     * registrations or detail changing, yields one callback carrying the
     * complete lists; `removed` is true when its last registration is
     * withdrawn. Every current device is replayed to the new subscriber
     * (as `removed == false`) before any later change. Call after
     * namespaceInit; a call before it is logged and dropped. Never throws.
     *
     * @param cb - the callback (tal::nst::DeviceReadoutChanged)
     * @param post - hop onto the producer's loop; every callback runs
     * through it
     */
    static void onNstDeviceChanged(tal::nst::DeviceReadoutChanged cb,
                                   tal::nst::LoopPost post) noexcept;

    /**
     * @brief The participant read-out: how far the NST module has got
     * with the stored settings (tal::nst::ParticipantReadout: State, Reason
     * and Connected in the vocabulary of
     * com.nvidia.Telemetry.Nst.Participant). The producer publishes it as the
     * one Participant object of its service, Role Producer; the module serves
     * nothing on D-Bus. A snapshot copied under the module's lock; any
     * thread; nullopt before namespaceInit or without the module. Never
     * throws.
     */
    static std::optional<tal::nst::ParticipantReadout>
        nstParticipant() noexcept;
    /**
     * @brief Subscribe to participant read-out changes. One subscriber per
     * process (a second call replaces the first). `cb` runs on the
     * producer's loop through `post`, never under a module lock, never on
     * the worker; the current read-out is replayed once on subscription,
     * then one callback per change of State, Reason or Connected. Call
     * after namespaceInit. Never throws.
     */
    static void onNstParticipantChanged(tal::nst::ParticipantChanged cb,
                                        tal::nst::LoopPost post) noexcept;

    // Method to get all MRDs
    /**
     * @brief This API returns all metric report definitions for a shared mem
     * namespace others are skipped
     *
     * @param[in] mrdNamespace - metric report definitions namespace
     * @return values - metric report definitions values. Incase of no elements
     * or absence of given shared memory namespace exception is thrown.
     */
    static std::vector<nv::shmem::SensorValue>
        getAllMrds(const std::string& mrdNamespace);

    // Method to get all metric report collection from the shmem
    /**
     * @brief This API returns all metric report collection for a shared mem
     * namespace
     *
     * @return values - metric report collection values.
     */
    static std::vector<std::string> getMrdNamespaces();

    /**
     * @brief Counters of one module as a flat name -> value snapshot.
     *
     * @param[in] module - module name: "nst", "shmem" or "smbus" (the
     * TalModule enum spelled lower case).
     * @return the module's map (e.g. "nst.updates"; the full list is in
     * lib/nst/STATISTICS.md); empty for an unknown or not built-in module,
     * a module without counters, or before namespaceInit. Never throws.
     */
    static std::map<std::string, uint64_t>
        statistics(const std::string& module) noexcept;
};
} // namespace tal
