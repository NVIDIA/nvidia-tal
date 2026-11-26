// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.

#include "nst_settings.hpp"

#include <sdbusplus/bus.hpp>
#include <sdbusplus/bus/match.hpp>
#include <sdbusplus/message.hpp>

#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>

namespace tal::nst_settings
{

namespace
{
constexpr auto kPropertiesInterface = "org.freedesktop.DBus.Properties";

/** The production source: one system-bus connection owned by the worker,
 *  attached to its loop; the GetAll is sent with call_async so a slow or
 *  absent settings service never holds the loop for the D-Bus timeout. */
class SdbusSource : public Source
{
  public:
    explicit SdbusSource(BusOpener open) : open_(std::move(open)) {}

    void attach(sd_event* loop, std::function<void()> onChanged) override
    {
        bus_.emplace(open_());
        bus_->attach_event(loop, SD_EVENT_PRIORITY_NORMAL);
        match_ = std::make_unique<sdbusplus::bus::match_t>(
            *bus_,
            sdbusplus::bus::match::rules::propertiesChanged(kPath, kInterface),
            [onChanged = std::move(onChanged)](sdbusplus::message_t&) {
            onChanged();
        });
    }

    void read(ReadHandler handler) override
    {
        if (!bus_)
        {
            throw std::runtime_error("settings bus not attached");
        }
        auto call = bus_->new_method_call(kService, kPath, kPropertiesInterface,
                                          "GetAll");
        call.append(kInterface);
        // The slot is kept so the reply is delivered; assigning a new one
        // cancels a read still in flight.
        slot_ = call.call_async(
            [handler = std::move(handler)](sdbusplus::message_t reply) {
            Properties props;
            std::string error;
            try
            {
                props = parseGetAllReply(reply);
            }
            catch (const std::exception& e)
            {
                error = e.what();
            }
            handler(std::move(props), std::move(error));
        });
    }

    void detach() noexcept override
    {
        slot_ = sdbusplus::slot_t{}; // before the bus: cancels the reply
        match_.reset();
        bus_.reset();
    }

  private:
    BusOpener open_;
    std::optional<sdbusplus::bus_t> bus_;
    std::unique_ptr<sdbusplus::bus::match_t> match_;
    sdbusplus::slot_t slot_;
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
        if (transport != kTransportUdp)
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
    // The actuation channel dials the telemetry host and port over
    // TCP (UDP and TCP on one port number are distinct sockets); only the
    // on/off switch is separate.
    if (property<bool>(props, "ActuationEnabled", false) && !address.empty() &&
        port != 0)
    {
        out.actuation = "tcp://" + address + ":" + std::to_string(port);
    }
    return out;
}

} // namespace tal::nst_settings
