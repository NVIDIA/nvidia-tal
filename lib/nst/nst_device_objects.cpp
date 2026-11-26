// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
#include "nst/nst_device_objects.hpp"

#include <phosphor-logging/lg2.hpp>

#include <algorithm>

namespace tal::nst_status
{
namespace
{
/** SerialNumber landed on the Telemetry.Nst.Device interface in a
 *  separate phosphor-dbus-interfaces change; the module builds with either
 *  generation of the binding. Detected on the server class itself. */
template <typename Object>
void setSerialNumber(Object& object, const std::string& value, bool skipSignal)
{
    if constexpr (requires { object.serialNumber(value, skipSignal); })
    {
        object.serialNumber(value, skipSignal);
    }
}
} // namespace

DeviceObjects::~DeviceObjects()
{
    detach();
}

std::string DeviceObjects::pathOf(const std::string& uuidv8)
{
    std::string leaf = uuidv8;
    std::replace(leaf.begin(), leaf.end(), '-', '_');
    return std::string(devicesPath) + '/' + leaf;
}

void DeviceObjects::attach(sd_event* loop, const std::string& processName,
                           const std::string& catalogueRevision)
{
    producer_ = processName;
    revision_ = catalogueRevision;
    bus_.emplace(sdbusplus::bus::new_system());
    bus_->attach_event(loop, SD_EVENT_PRIORITY_NORMAL);
    manager_ = std::make_unique<sdbusplus::server::manager_t>(*bus_,
                                                              devicesPath);
    bus_->request_name((std::string(serviceStem) + processName).c_str());
    lg2::info("NST: device read-out published as {NAME} under {PATH}", "NAME",
              std::string(serviceStem) + processName, "PATH", devicesPath);
}

void DeviceObjects::detach() noexcept
{
    try
    {
        objects_.clear();
        manager_.reset();
        if (bus_)
        {
            bus_->detach_event();
            bus_.reset();
        }
    }
    catch (...)
    {}
}

void DeviceObjects::apply(
    const std::map<std::string, DeviceView>& devices) noexcept
{
    if (!bus_)
    {
        return;
    }
    try
    {
        // removals first
        for (auto it = objects_.begin(); it != objects_.end();)
        {
            if (!devices.contains(it->first))
            {
                it = objects_.erase(it); // destructor emits InterfacesRemoved
            }
            else
            {
                ++it;
            }
        }
        for (const auto& [uuid, view] : devices)
        {
            auto it = objects_.find(uuid);
            if (it == objects_.end())
            {
                auto obj = std::make_unique<Object>(*bus_, pathOf(uuid).c_str(),
                                                    Object::action::defer_emit);
                obj->schemaId(view.schemaId, true);
                obj->deviceUUIDv8(view.uuidv8, true);
                obj->hardwareUUID(view.hardwareUuid, true);
                setSerialNumber(*obj, view.serialNumber, true);
                obj->producer(producer_, true);
                obj->catalogueRevision(revision_, true);
                obj->sensorIds(view.sensorIds, true);
                obj->knobs(view.knobs, true);
                obj->emit_object_added();
                objects_.emplace(uuid, std::move(obj));
                continue;
            }
            // existing: setters emit PropertiesChanged only when the value
            // differs
            it->second->sensorIds(view.sensorIds);
            it->second->knobs(view.knobs);
            it->second->hardwareUUID(view.hardwareUuid);
            setSerialNumber(*it->second, view.serialNumber, false);
        }
    }
    catch (const std::exception& e)
    {
        lg2::warning("NST: device read-out update failed: {ERR}", "ERR",
                     e.what());
    }
}
} // namespace tal::nst_status
