// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.

#pragma once

#include <systemd/sd-event.h>

#include <sdbusplus/bus.hpp>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <variant>

namespace sdbusplus::message
{
class message; // Properties.GetAll reply; nst_settings.cpp has the header
} // namespace sdbusplus::message

/**
 * The settings object every NST component on a Manager consumes
 * (phosphor-dbus-interfaces com.nvidia.Telemetry.Nst, one instance
 * hosted by the settings service). The module reads it on its worker thread
 * and never blocks on it: a read is an asynchronous GetAll whose reply comes
 * back on the worker's loop, a PropertiesChanged signal triggers a new read,
 * and an error keeps the current configuration and arms a retry.
 */
namespace tal::nst_settings
{

constexpr auto kService = "xyz.openbmc_project.Settings";
constexpr auto kPath = "/xyz/openbmc_project/telemetry/nst";
constexpr auto kInterface = "com.nvidia.Telemetry.Nst";

/** Value types of the interface's properties (PDI: boolean, string, uint16;
 *  an enum property arrives as its string). */
using PropertyValue = std::variant<bool, std::string, uint16_t>;
using Properties = std::map<std::string, PropertyValue>;

/** Outcome of one read: the properties, or `error` non-empty (method
 *  error, service absent, reply of another shape). */
using ReadHandler = std::function<void(Properties, std::string error)>;

/**
 * Where the worker reads the settings object from. Every call is made on
 * the module's worker thread, and replies and change notifications are
 * delivered on that same thread (the loop the source was attached to), so
 * the module needs no further synchronization. Production: makeSdbusSource,
 * sdbusplus over the module's own system-bus connection; tests inject a fake.
 */
class Source
{
  public:
    virtual ~Source() = default;
    /** Connect and attach to the worker's loop; `onChanged` runs on that
     *  loop when the object's properties change. Throws when the bus is
     *  unavailable; the module then runs without settings. */
    virtual void attach(sd_event* loop, std::function<void()> onChanged) = 0;
    /** Start one asynchronous GetAll; a new read replaces (cancels) one
     *  still in flight. Throws when the request cannot be sent. */
    virtual void read(ReadHandler handler) = 0;
    /** Teardown: cancel a read in flight and drop the connection. No handler
     *  runs after this. */
    virtual void detach() noexcept = 0;
};

/** Opens the connection attach() uses; production opens the system bus. */
using BusOpener = std::function<sdbusplus::bus_t()>;
std::unique_ptr<Source> makeSdbusSource();
/** Tests: a source over a connection of the test's choosing. */
std::unique_ptr<Source> makeSdbusSource(BusOpener open);

/** The a{sv} body of a Properties.GetAll reply as Properties. Throws
 *  std::runtime_error on a method error (naming it) or a body of another
 *  shape. */
Properties parseGetAllReply(sdbusplus::message::message& reply);

/** The interface's Transport enumeration value a producer can use: an HMC
 *  producer streams UDP to the gateway (interface description). */
constexpr auto kTransportUdp = "com.nvidia.Telemetry.Nst.Transport.UDP";

/** What the module applies from one read of the typed properties: the
 *  endpoints composed as the libnst URIs. `telemetry` is udp://Address:Port
 *  when Address is set, Port is non-zero and Transport is UDP, else empty;
 *  `actuation` is tcp://Address:Port when ActuationEnabled is set and that
 *  destination is configured, else empty: the actuation channel goes to the
 *  host and port of the telemetry endpoint, over TCP (NST
 *  specification 5.1 and 19: one endpoint, no actuation address). A
 *  property that is absent or of another type takes the interface default
 *  (Enabled false, Port 9091, Transport UDP, ActuationEnabled false). */
struct Endpoints
{
    bool enabled = false;
    std::string telemetry;
    std::string actuation;
    /** Why `telemetry` is empty although Address is set (a transport the
     *  producer cannot use, Port 0); empty when there is nothing to report. */
    std::string problem;
    /** The problem is the Transport (not UDP); false for any other
     *  problem (Port 0) and when there is none. */
    bool transportProblem = false;
    bool operator==(const Endpoints&) const = default;
};
Endpoints endpointsFrom(const Properties& props);

} // namespace tal::nst_settings
