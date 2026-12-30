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
#include <string_view>
#include <variant>
#include <vector>

namespace sdbusplus::message
{
class message; // Properties.GetAll reply; nst_settings.cpp has the header
} // namespace sdbusplus::message

/**
 * The settings objects every NST component on a Manager consumes, hosted by
 * the settings service (phosphor-dbus-interfaces): the telemetry channel
 * (com.nvidia.Telemetry.Nst.Telemetry) and the actuation channel
 * (com.nvidia.Telemetry.Nst.Actuation), one object each. The module reads
 * them on its worker thread and never blocks on them: a read is a chain of
 * asynchronous GetAll calls whose replies come back on the worker's loop, a
 * PropertiesChanged signal on either object triggers a new read, and an
 * error (either object absent included) keeps the current configuration and
 * arms a retry.
 */
namespace tal::nst_settings
{

constexpr auto kService = "xyz.openbmc_project.Settings";
/** The telemetry channel: Enabled, Address, Port, Transport,
 *  AllowedTransports. */
constexpr auto kTelemetryPath = "/xyz/openbmc_project/telemetry/nst/telemetry";
constexpr auto kTelemetryInterface = "com.nvidia.Telemetry.Nst.Telemetry";
/** The actuation channel: Enabled, Address, Port, Transport,
 *  AllowedTransports. */
constexpr auto kActuationPath = "/xyz/openbmc_project/telemetry/nst/actuation";
constexpr auto kActuationInterface = "com.nvidia.Telemetry.Nst.Actuation";
/** The gateway's ingress object. It exists only on the controller that hosts
 *  the gateway; a producer there sends to it (see readChain). */
constexpr auto kIngressPath = "/xyz/openbmc_project/telemetry/nst/ingress";
constexpr auto kIngressInterface = "com.nvidia.Telemetry.Nst.Ingress";

/** Value types of the interfaces' properties (PDI: boolean, string, uint16,
 *  array of string; an enum property arrives as its string). */
using PropertyValue =
    std::variant<bool, std::string, uint16_t, std::vector<std::string>>;
using Properties = std::map<std::string, PropertyValue>;

/**
 * One read delivers the two objects merged into one map: the telemetry
 * object's properties under their own names and the actuation object's
 * under the names below (its Enabled is "ActuationEnabled", the key the
 * module applies as the actuation switch).
 */
constexpr auto kActuationKeyPrefix = "Actuation";
constexpr auto kActuationEnabled = "ActuationEnabled";
constexpr auto kActuationAddress = "ActuationAddress";
constexpr auto kActuationPort = "ActuationPort";
constexpr auto kActuationTransport = "ActuationTransport";
/** `telemetry` with every property of `actuation` added under its prefixed
 *  name. */
Properties mergeActuation(Properties telemetry, const Properties& actuation);

/** Outcome of one read: the merged properties, or `error` non-empty (method
 *  error, service absent, reply of another shape). */
using ReadHandler = std::function<void(Properties, std::string error)>;

/**
 * Where the worker reads the settings objects from. Every call is made on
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
     *  loop when the properties of any settings object change. Throws when
     *  the bus is unavailable; the module then runs without settings. */
    virtual void attach(sd_event* loop, std::function<void()> onChanged) = 0;
    /** Start one asynchronous read (the GetAll chain); a new read replaces
     *  (cancels) one still in flight. Throws when the request cannot be
     *  sent. */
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

/** True when a GetAll error text (parseGetAllReply's message) says the
 *  object or the interface is not there (UnknownObject, UnknownInterface,
 *  UnknownMethod, UnknownProperty): the shape of the image differs, not
 *  the availability of the settings service. The chain treats it as any
 *  other error (kept for the log and the tests, which tell the two apart). */
bool isObjectAbsentError(std::string_view error);

/** One GetAll of `path`, `interface`, answered on the loop with the
 *  properties or an error (parseGetAllReply's text). */
using GetAllFn = std::function<void(
    const char* path, const char* interface,
    std::function<void(Properties, std::string error)> reply)>;

/**
 * The read chain over `getAll`: the telemetry object, then the actuation
 * object, merged (mergeActuation) into one reply. An error of either step,
 * an absent object included, ends the chain and is the reply's error; no
 * other object is read in its place. Shared by the production source and
 * its tests.
 *
 * A third step reads the gateway's ingress object. Where it exists and has
 * an Address, its Address, Port and protocols replace both
 * destinations (applyIngress); Enabled and ActuationEnabled stay as read.
 * Its absence, or any error of this step, leaves the reply as merged.
 */
void readChain(const GetAllFn& getAll, ReadHandler handler);

/** Replaces both destinations in `merged` with the ingress object's Address,
 *  Port (9091 when absent) and protocols. An ingress without an Address
 *  changes nothing. */
void applyIngress(Properties& merged, const Properties& ingress);

/** The Transport values a producer can use: the telemetry channel streams
 *  UDP to the gateway, the actuation channel is dialled over TCP. Values
 *  carry the per-interface prefix. */
constexpr auto kTransportUdp =
    "com.nvidia.Telemetry.Nst.Telemetry.Transport.UDP";
constexpr auto kActuationTransportTcp =
    "com.nvidia.Telemetry.Nst.Actuation.Transport.TCP";
/** The enumerator of a Transport value ("UDP", "QUICStream", "TCP"...) when
 *  its prefix is one of the two interfaces'; the whole value otherwise (so
 *  an unknown value is reported as it is). */
std::string transportName(std::string_view value);

/** What the module applies from one read of the typed properties: the
 *  endpoints composed as the libnst URIs. `telemetry` is udp://Address:Port
 *  when Address is set, Port is non-zero and Transport is UDP, else empty;
 *  `actuation` is tcp://ActuationAddress:ActuationPort when ActuationEnabled
 *  is set, that destination is configured and the actuation Transport is
 *  TCP, else empty. On the HMC the actuation destination equals the
 *  telemetry one by construction, not by code. A property that is absent
 *  or of another type takes the interface default (Enabled false, Address
 *  empty, Port 9091, telemetry Transport UDP, actuation Transport TCP,
 *  ActuationEnabled false). */
struct Endpoints
{
    bool enabled = false;
    std::string telemetry;
    std::string actuation;
    /** Why `telemetry` (or `actuation`) is empty although its address is
     *  set (a transport the producer cannot use, Port 0); empty when there
     *  is nothing to report. A telemetry problem is reported first. */
    std::string problem;
    /** The problem is a Transport (not UDP for telemetry, not TCP for
     *  actuation); false for any other problem (Port 0) and when there is
     *  none. */
    bool transportProblem = false;
    bool operator==(const Endpoints&) const = default;
};
Endpoints endpointsFrom(const Properties& props);

} // namespace tal::nst_settings
