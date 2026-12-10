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

#include "tal.hpp"

#include "tal_module.hpp"
#include "tal_shmem.hpp"
#include "tal_smbus.hpp"
#ifdef ENABLE_NST
#include "tal_nst.hpp"
#endif

using namespace tal;

std::unordered_map<TalModule, std::unique_ptr<TelemetryHandler>> modules;

TalModule talModulesArray[] = {
#ifdef ENABLE_SMBUS
    TalModule::Smbus,
#endif
#ifdef ENABLE_NST
    TalModule::Nst,
#endif
    TalModule::SharedMem};

bool talInit = false;

static void initTal([[maybe_unused]] Streaming streaming)
{
    // Iterate over each namespace in the talModule enum class
    for (TalModule talModule : talModulesArray)
    {
        switch (talModule)
        {
#ifdef ENABLE_SMBUS
            case TalModule::Smbus:
                modules.emplace(talModule, std::make_unique<SmBusModule>());
                break;
#endif
            case TalModule::SharedMem:
                modules.emplace(talModule, std::make_unique<SharedMemModule>());
                break;
#ifdef ENABLE_NST
            case TalModule::Nst:
                // Only for a process that asked for it: a service that
                // streams nothing gets no module, hence no worker thread
                // and no library session.
                if (streaming == Streaming::On)
                {
                    modules.emplace(talModule, std::make_unique<NstModule>());
                }
                break;
#endif
            default:
                // Handle unknown namespaces
                lg2::error("unknown talModule");
                break;
        }
    }
    talInit = true;
}

void TelemetryAggregator::updateTelemetry(
    const std::string& devicePath, const std::string& interface,
    const std::string& propName, std::vector<uint8_t>& rawData,
    const uint64_t timestamp, int rc,
    nv::sensor_aggregation::DbusVariantType& value,
    const std::string associatedEntityPath)
{
    // Limit how many times this error message can be logged in a row.
    // This will log once per 10 minutes if there are continuous errors.
    static uint repeatFailCount = 0;
    if (!talInit)
    {
        repeatFailCount++;
        if (repeatFailCount <= 5 ||
            repeatFailCount % TAL_INIT_FAIL_COUNT_LOOP == 0)
        {
            lg2::error("namespaceInit for tal is not invoked");
        }
        return;
    }
    repeatFailCount = 0;

    for (auto& [ns, module] : modules)
    {
        module->updateTelemetry(devicePath, interface, propName, rawData,
                                timestamp, rc, value, associatedEntityPath);
    }
}

void TelemetryAggregator::updateAggregateTelemetry(
    std::vector<tal::TelemetryData>& telemetryData)
{
    // Limit how many times this error message can be logged in a row.
    // This will log once per 10 minutes if there are continuous errors.
    static uint repeatFailCount = 0;
    if (!talInit)
    {
        repeatFailCount++;
        if (repeatFailCount <= 5 ||
            repeatFailCount % TAL_INIT_FAIL_COUNT_LOOP == 0)
        {
            lg2::error("namespaceInit for tal is not invoked");
        }
        return;
    }
    repeatFailCount = 0;

    for (auto& [ns, module] : modules)
    {
        module->updateAggregateTelemetry(telemetryData);
    }
    return;
}

/** Run one registration call on every module. The hooks it runs are
 *  noexcept by contract (tal_module.hpp: a module contains and counts its
 *  own failures, nothing propagates into the producer's loop), so there is
 *  no catch here: one could never run, and lib/test/tal_utest.cpp pins the
 *  contract with static_asserts. Deliberately not a template: one
 *  instantiation keeps one call site. */
static void
    forEachModule(const std::function<void(TelemetryHandler&)>& fn) noexcept
{
    for (auto& [ns, module] : modules)
    {
        fn(*module);
    }
}

void TelemetryAggregator::unregisterTelemetry(
    const std::string& devicePath, const std::string& interface,
    const std::string& propName) noexcept
{
    if (!talInit)
    {
        return;
    }
    forEachModule([&](TelemetryHandler& m) {
        m.unregisterTelemetry(devicePath, interface, propName);
    });
}

void TelemetryAggregator::describeDevice(
    std::string_view identity, const tal::nst::DeviceInfo& info) noexcept
{
    if (!talInit)
    {
        return;
    }
    forEachModule(
        [&](TelemetryHandler& m) { m.describeDevice(identity, info); });
}

bool TelemetryAggregator::registerKnob(const std::string& devicePath,
                                       const std::string& interface,
                                       const std::string& propName,
                                       const tal::nst::KnobMeta& meta,
                                       tal::nst::KnobApply apply,
                                       tal::nst::LoopPost post) noexcept
{
    if (!talInit)
    {
        lg2::error("namespaceInit for tal is not invoked");
        return false;
    }
    bool accepted = false;
    forEachModule([&](TelemetryHandler& m) {
        accepted |= m.registerKnob(devicePath, interface, propName, meta, apply,
                                   post);
    });
    return accepted;
}

void TelemetryAggregator::unregisterKnob(const std::string& devicePath,
                                         const std::string& interface,
                                         const std::string& propName) noexcept
{
    if (!talInit)
    {
        return;
    }
    forEachModule([&](TelemetryHandler& m) {
        m.unregisterKnob(devicePath, interface, propName);
    });
}

// tal::nst spelled out: at file scope, with libnst's ::nst also visible
// through tal_nst.hpp, a bare nst:: in a return type would be ambiguous.
std::vector<tal::nst::DeviceReadout> TelemetryAggregator::nstDevices() noexcept
{
    if (!talInit)
    {
        return {};
    }
    // Only the NST module reports devices; the others keep the empty
    // default, so the first non-empty snapshot is the answer. Taken by
    // move: nothing in this callback allocates, so nothing can throw
    // inside the noexcept dispatch.
    std::vector<tal::nst::DeviceReadout> out;
    forEachModule([&](TelemetryHandler& m) {
        if (out.empty())
        {
            out = m.nstDevices();
        }
    });
    return out;
}

std::optional<tal::nst::DeviceReadout>
    TelemetryAggregator::nstDevice(std::string_view identity) noexcept
{
    if (!talInit)
    {
        return std::nullopt;
    }
    std::optional<tal::nst::DeviceReadout> out;
    forEachModule([&](TelemetryHandler& m) {
        if (!out)
        {
            out = m.nstDevice(identity);
        }
    });
    return out;
}

void TelemetryAggregator::onNstDeviceChanged(tal::nst::DeviceReadoutChanged cb,
                                             tal::nst::LoopPost post) noexcept
{
    if (!talInit)
    {
        // The modules exist only after namespaceInit; nothing to hold the
        // subscription. Same answer as registerKnob before init.
        lg2::error("namespaceInit for tal is not invoked");
        return;
    }
    forEachModule([&](TelemetryHandler& m) { m.onNstDeviceChanged(cb, post); });
}

std::optional<tal::nst::ParticipantReadout>
    TelemetryAggregator::nstParticipant() noexcept
{
    if (!talInit)
    {
        return std::nullopt;
    }
    std::optional<tal::nst::ParticipantReadout> out;
    forEachModule([&](TelemetryHandler& m) {
        if (!out)
        {
            out = m.nstParticipant();
        }
    });
    return out;
}

void TelemetryAggregator::onNstParticipantChanged(
    tal::nst::ParticipantChanged cb, tal::nst::LoopPost post) noexcept
{
    if (!talInit)
    {
        lg2::error("namespaceInit for tal is not invoked");
        return;
    }
    forEachModule(
        [&](TelemetryHandler& m) { m.onNstParticipantChanged(cb, post); });
}

std::vector<nv::shmem::SensorValue>
    TelemetryAggregator::getAllMrds(const std::string& mrdNamespace)
{
    if (!talInit)
    {
        lg2::error("namespaceInit for tal is not invoked");
        return {};
    }
    for (auto& [talModule, module] : modules)
    {
        if (talModule == TalModule::SharedMem)
        {
            return module->getAllMrds(mrdNamespace);
        }
    }
    return {};
}

std::map<std::string, uint64_t>
    TelemetryAggregator::statistics(const std::string& module) noexcept
{
    if (!talInit)
    {
        return {};
    }
    // modules is keyed by TalModule; the public name is the enum spelled
    // lower case.
    std::optional<TalModule> wanted;
    if (module == "nst")
    {
        wanted = TalModule::Nst;
    }
    else if (module == "shmem")
    {
        wanted = TalModule::SharedMem;
    }
    else if (module == "smbus")
    {
        wanted = TalModule::Smbus;
    }
    if (!wanted)
    {
        return {};
    }
    const auto it = modules.find(*wanted);
    if (it == modules.end())
    {
        return {};
    }
    try
    {
        return it->second->statistics();
    }
    catch (const std::exception& e)
    {
        lg2::error("statistics failed for {MODULE}: {ERR}", "MODULE", module,
                   "ERR", e.what());
        return {};
    }
}

std::vector<std::string> TelemetryAggregator::getMrdNamespaces()
{
    if (!talInit)
    {
        lg2::error("namespaceInit for tal is not invoked");
        return {};
    }
    for (auto& [talModule, module] : modules)
    {
        if (talModule == TalModule::SharedMem)
        {
            return module->getMrdNamespaces();
        }
    }
    return {};
}

bool TelemetryAggregator::namespaceInit(ProcessType type,
                                        const std::string& processName,
                                        Streaming streaming)
{
    if (talInit)
    {
        lg2::error("namespaceInit for tal is already invoked");
        return false;
    }
    lg2::info("init tal");
    initTal(streaming);
    bool ret = true; // return value of the api to handle the error cases.
    if (type == ProcessType::Producer)
    {
        for (auto& [ns, module] : modules)
        {
            bool namespaceInitRet = module->namespaceInit(processName);
            ret &= namespaceInitRet;
        }
    }
    return ret;
}
