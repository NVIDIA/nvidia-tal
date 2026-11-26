// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
#pragma once

#include <systemd/sd-event.h>

#include <sdbusplus/bus.hpp>
#include <sdbusplus/server/manager.hpp>
#include <sdbusplus/server/object.hpp>
#include <xyz/openbmc_project/Telemetry/NST/Device/server.hpp>
#include <xyz/openbmc_project/Telemetry/NST/Registration/server.hpp>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

/**
 * The producer's NST devices on D-Bus (design chapter 8; spec 1.5 15.3 and
 * 15.4 are composed from these by bmcweb together with the static catalog
 * file the build installs).
 *
 * One object per registered device on the module's own system-bus connection,
 * attached to the module's worker loop, so nothing touches the daemon's loop:
 *   service   xyz.openbmc_project.Telemetry.Nst.<process>
 *   manager   /xyz/openbmc_project/telemetry/nst/devices   (ObjectManager)
 *   object    /xyz/openbmc_project/telemetry/nst/devices/<uuidv8>
 *             (the uuidv8 text with '-' written as '_')
 *   ifaces    xyz.openbmc_project.Telemetry.Nst.Device, .Registration
 * Objects appear with the first registration of a device and go with the
 * last; the property lists are the live registration state.
 */
namespace tal::nst_status
{
struct DeviceView
{
    uint32_t schemaId = 0;
    std::string uuidv8;       // DeviceUUIDv8 text
    std::string hardwareUuid; // DeviceDetail.id: the device's own Redfish
                              // identifier (UUID, or SerialNumber for a
                              // device without one); the identity until
                              // the producer describes the device
    std::string serialNumber; // DeviceDetail.serial_number, may be empty
    std::vector<int32_t> sensorIds;
    std::vector<std::tuple<std::string, uint32_t, std::string>>
        knobs; // type, index, name
};

class DeviceObjects
{
  public:
    static constexpr const char* devicesPath =
        "/xyz/openbmc_project/telemetry/nst/devices";
    static constexpr const char* serviceStem =
        "xyz.openbmc_project.Telemetry.Nst.";

    DeviceObjects() = default;
    ~DeviceObjects();
    DeviceObjects(const DeviceObjects&) = delete;
    DeviceObjects& operator=(const DeviceObjects&) = delete;

    /** Worker thread: open the system bus, attach it to `loop`, publish the
     *  object manager and request the well-known name. Throws when the bus
     *  or the name is unavailable; the module then runs without the read-out.
     */
    void attach(sd_event* loop, const std::string& processName,
                const std::string& catalogueRevision);
    void detach() noexcept;
    bool attached() const noexcept
    {
        return bus_.has_value();
    }
    /** Worker thread: make the objects match `devices` (keyed by uuidv8):
     *  create, update changed properties, remove. Emits InterfacesAdded /
     *  PropertiesChanged / InterfacesRemoved accordingly. */
    void apply(const std::map<std::string, DeviceView>& devices) noexcept;
    size_t size() const noexcept
    {
        return objects_.size();
    }

  private:
    using Device =
        sdbusplus::xyz::openbmc_project::Telemetry::Nst::server::Device;
    using Registration =
        sdbusplus::xyz::openbmc_project::Telemetry::Nst::server::Registration;
    using Object = sdbusplus::server::object_t<Device, Registration>;
    static std::string pathOf(const std::string& uuidv8);

    std::optional<sdbusplus::bus_t> bus_;
    std::unique_ptr<sdbusplus::server::manager_t> manager_;
    std::map<std::string, std::unique_ptr<Object>> objects_; // key: uuidv8
    std::string producer_;
    std::string revision_;
};
} // namespace tal::nst_status
