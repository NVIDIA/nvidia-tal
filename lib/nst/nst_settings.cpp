// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.

#include "nst_settings.hpp"

#include <phosphor-logging/lg2.hpp>
#include <sdbusplus/bus.hpp>
#include <sdbusplus/bus/match.hpp>
#include <sdbusplus/message.hpp>

#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace tal::nst_settings
{

namespace
{
constexpr auto kPropertiesInterface = "org.freedesktop.DBus.Properties";

/** The production source: one system-bus connection owned by the worker,
 *  attached to its loop; every GetAll is sent with call_async so a slow or
 *  absent settings service never holds the loop for the D-Bus timeout. One
 *  read is the chain of readChain; each step keeps its own slot so that a
 *  step started from the reply of the previous one never replaces the slot
 *  that is delivering that reply. */
class SdbusSource : public Source
{
  public:
    explicit SdbusSource(BusOpener open) : open_(std::move(open)) {}

    void attach(sd_event* loop, std::function<void()> onChanged) override
    {
        bus_.emplace(open_());
        bus_->attach_event(loop, SD_EVENT_PRIORITY_NORMAL);
        // A change on any of the objects re-reads all of them: the module
        // applies one merged view. The ingress object exists only on the
        // gateway's controller; elsewhere its match never fires.
        auto changed =
            std::make_shared<std::function<void()>>(std::move(onChanged));
        for (const auto& [path, interface] :
             {std::pair{kTelemetryPath, kTelemetryInterface},
              std::pair{kActuationPath, kActuationInterface},
              std::pair{kIngressPath, kIngressInterface}})
        {
            matches_.push_back(std::make_unique<sdbusplus::bus::match_t>(
                *bus_,
                sdbusplus::bus::match::rules::propertiesChanged(path,
                                                                interface),
                [changed](sdbusplus::message_t&) { (*changed)(); }));
        }
    }

    void read(ReadHandler handler) override
    {
        if (!bus_)
        {
            throw std::runtime_error("settings bus not attached");
        }
        slots_.clear(); // cancels every step of a read still in flight
        slots_.reserve(3);
        readChain(
            [this](const char* path, const char* interface,
                   std::function<void(Properties, std::string)> reply) {
            getAll(path, interface, std::move(reply));
        },
            std::move(handler));
    }

    void detach() noexcept override
    {
        slots_.clear(); // before the bus: cancels the replies
        matches_.clear();
        bus_.reset();
    }

  private:
    void getAll(const char* path, const char* interface,
                std::function<void(Properties, std::string)> reply)
    {
        auto call = bus_->new_method_call(kService, path, kPropertiesInterface,
                                          "GetAll");
        call.append(interface);
        // The slot is kept so the reply is delivered; clearing the vector
        // (a new read, detach) cancels every step still in flight.
        slots_.push_back(call.call_async(
            [reply = std::move(reply)](sdbusplus::message_t msg) {
            Properties props;
            std::string error;
            try
            {
                props = parseGetAllReply(msg);
            }
            catch (const std::exception& e)
            {
                error = e.what();
            }
            reply(std::move(props), std::move(error));
        }));
    }

    BusOpener open_;
    std::optional<sdbusplus::bus_t> bus_;
    std::vector<std::unique_ptr<sdbusplus::bus::match_t>> matches_;
    std::vector<sdbusplus::slot_t> slots_;
};
} // namespace

std::unique_ptr<Source> makeSdbusSource()
{
    return makeSdbusSource([] { return sdbusplus::bus::new_system(); });
}

std::unique_ptr<Source> makeSdbusSource(BusOpener open)
{
    return std::make_unique<SdbusSource>(std::move(open));
}

Properties parseGetAllReply(sdbusplus::message::message& reply)
{
    if (reply.is_method_error())
    {
        const sd_bus_error* err = reply.get_error();
        std::string what = "GetAll failed";
        if (err != nullptr && err->name != nullptr)
        {
            what += ": ";
            what += err->name;
            if (err->message != nullptr)
            {
                what += " (";
                what += err->message;
                what += ")";
            }
        }
        throw std::runtime_error(what);
    }
    Properties props;
    try
    {
        reply.read(props);
    }
    catch (const std::exception& e)
    {
        throw std::runtime_error(std::string("GetAll reply: ") + e.what());
    }
    return props;
}

bool isObjectAbsentError(std::string_view error)
{
    for (const auto* name : {"org.freedesktop.DBus.Error.UnknownObject",
                             "org.freedesktop.DBus.Error.UnknownInterface",
                             "org.freedesktop.DBus.Error.UnknownMethod",
                             "org.freedesktop.DBus.Error.UnknownProperty"})
    {
        if (error.find(name) != std::string_view::npos)
        {
            return true;
        }
    }
    return false;
}

Properties mergeActuation(Properties telemetry, const Properties& actuation)
{
    for (const auto& [name, value] : actuation)
    {
        telemetry[kActuationKeyPrefix + name] = value;
    }
    return telemetry;
}

// A producer on the gateway's controller. There the telemetry and
// actuation objects describe the gateway's egress (the collector, QUIC),
// which a producer cannot use. The same controller carries the gateway's
// ingress object, and a producer takes its destination from it. Enabled
// stays the telemetry object's: one switch for the gateway and its local
// producers. Without the ingress object nothing changes.
void applyIngress(Properties& merged, const Properties& ingress)
{
    const auto text = [&ingress](const char* name) {
        const auto it = ingress.find(name);
        const auto* v = it != ingress.end()
                            ? std::get_if<std::string>(&it->second)
                            : nullptr;
        return v != nullptr ? *v : std::string{};
    };
    const auto enumerator = [&text](const char* name) {
        const std::string v = text(name);
        const auto dot = v.rfind('.');
        return dot == std::string::npos ? v : v.substr(dot + 1);
    };
    const std::string address = text("Address");
    if (address.empty())
    {
        return;
    }
    uint16_t port = 9091;
    if (const auto it = ingress.find("Port"); it != ingress.end())
    {
        if (const auto* v = std::get_if<uint16_t>(&it->second))
        {
            port = *v;
        }
    }
    merged["Address"] = address;
    merged["Port"] = port;
    merged["Transport"] = "com.nvidia.Telemetry.Nst.Telemetry.Transport." +
                          enumerator("TelemetryProtocol");
    merged[kActuationAddress] = address;
    merged[kActuationPort] = port;
    merged[kActuationTransport] =
        "com.nvidia.Telemetry.Nst.Actuation.Transport." +
        enumerator("ActuationProtocol");
}

void readChain(const GetAllFn& getAll, ReadHandler handler)
{
    // The handler is shared by the steps: each step's reply lambda is a
    // copyable std::function, and only the step that ends the chain calls it.
    auto done = std::make_shared<ReadHandler>(std::move(handler));
    // The steps run after this call returned: they hold copies of the
    // callables, not references to the caller's.
    getAll(kTelemetryPath, kTelemetryInterface,
           [getAll, done](Properties telemetry, std::string error) {
        if (!error.empty())
        {
            // The telemetry object absent is an error like any other: no
            // other object is read in its place; the module keeps its
            // configuration and retries until the object is there.
            (*done)({}, "telemetry object: " + error);
            return;
        }
        getAll(kActuationPath, kActuationInterface,
               [getAll, done, telemetry = std::move(telemetry)](
                   Properties actuation, std::string actuationError) mutable {
            if (!actuationError.empty())
            {
                (*done)({}, "actuation object: " + actuationError);
                return;
            }
            // Third step, the ingress object. Its absence (or any error)
            // leaves the two objects as read.
            auto merged = std::make_shared<Properties>(
                mergeActuation(std::move(telemetry), actuation));
            getAll(
                kIngressPath, kIngressInterface,
                [done, merged](Properties ingress, std::string ingressError) {
                if (ingressError.empty())
                {
                    applyIngress(*merged, ingress);
                }
                (*done)(std::move(*merged), {});
            });
        });
    });
}

std::string transportName(std::string_view value)
{
    for (std::string_view prefix :
         {std::string_view("com.nvidia.Telemetry.Nst.Telemetry.Transport."),
          std::string_view("com.nvidia.Telemetry.Nst.Actuation.Transport.")})
    {
        if (value.size() > prefix.size() &&
            value.substr(0, prefix.size()) == prefix)
        {
            return std::string(value.substr(prefix.size()));
        }
    }
    return std::string(value);
}

/** The property `name` as a T; `fallback` when it is absent or of another
 *  type (an older or newer interface revision). */
template <typename T>
static T property(const Properties& props, const char* name, T fallback)
{
    const auto it = props.find(name);
    if (it == props.end())
    {
        return fallback;
    }
    const auto* v = std::get_if<T>(&it->second);
    return v != nullptr ? *v : fallback;
}

Endpoints endpointsFrom(const Properties& props)
{
    Endpoints out;
    out.enabled = property<bool>(props, "Enabled", false);
    const auto address = property<std::string>(props, "Address", {});
    const auto port = property<uint16_t>(props, "Port", 9091);
    const auto transport = property<std::string>(props, "Transport",
                                                 kTransportUdp);
    if (!address.empty())
    {
        if (transportName(transport) != "UDP")
        {
            out.problem = "transport '" + transport +
                          "' not usable by a producer: UDP only";
            out.transportProblem = true;
        }
        else if (port == 0)
        {
            out.problem = "port 0 is not a valid telemetry port";
        }
        else
        {
            out.telemetry = "udp://" + address + ":" + std::to_string(port);
        }
    }
    // The actuation channel dials the actuation object's destination over
    // TCP (on the HMC the same host and port number as the telemetry one;
    // UDP and TCP on one port number are distinct sockets).
    if (!property<bool>(props, kActuationEnabled, false))
    {
        return out;
    }
    const auto actuationAddress = property<std::string>(props,
                                                        kActuationAddress, {});
    const auto actuationPort = property<uint16_t>(props, kActuationPort, 9091);
    const auto actuationTransport = property<std::string>(
        props, kActuationTransport, kActuationTransportTcp);
    if (actuationAddress.empty())
    {
        return out;
    }
    if (transportName(actuationTransport) != "TCP")
    {
        if (out.problem.empty())
        {
            out.problem = "actuation transport '" + actuationTransport +
                          "' not usable by a producer: TCP only";
            out.transportProblem = true;
        }
    }
    else if (actuationPort == 0)
    {
        if (out.problem.empty())
        {
            out.problem = "port 0 is not a valid actuation port";
        }
    }
    else
    {
        out.actuation = "tcp://" + actuationAddress + ":" +
                        std::to_string(actuationPort);
    }
    return out;
}

} // namespace tal::nst_settings
