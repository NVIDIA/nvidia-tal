// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.

#include "nst_settings.hpp"

#include <sys/socket.h>
#include <systemd/sd-bus.h>

#include <sdbusplus/bus.hpp>
#include <sdbusplus/message.hpp>
#include <sdeventplus/event.hpp>

#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <variant>

#include <gtest/gtest.h>

using tal::nst_settings::Endpoints;
using tal::nst_settings::endpointsFrom;
using tal::nst_settings::kTransportUdp;
using tal::nst_settings::parseGetAllReply;
using tal::nst_settings::Properties;

namespace
{

/** A raw sd_bus that is "opening" on one end of a socketpair: enough for
 *  sd-bus to build and seal messages, no peer, no daemon. Messages are
 *  wrapped as sdbusplus::message_t for append/read, as the reply handler
 *  gets them. */
struct MessageFactory
{
    sd_bus* bus = nullptr;
    int fds[2] = {-1, -1};

    MessageFactory()
    {
        if (sd_bus_new(&bus) < 0 ||
            ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) < 0 ||
            sd_bus_set_fd(bus, fds[0], fds[0]) < 0 || sd_bus_start(bus) < 0)
        {
            if (bus != nullptr)
            {
                sd_bus_unref(bus);
                bus = nullptr;
            }
        }
    }
    ~MessageFactory()
    {
        if (bus != nullptr)
        {
            sd_bus_unref(bus);
        }
        for (int fd : fds)
        {
            if (fd >= 0)
            {
                ::close(fd);
            }
        }
    }

    /** An unsealed method call, owned by the returned wrapper. */
    sdbusplus::message_t call()
    {
        sd_bus_message* raw = nullptr;
        if (sd_bus_message_new_method_call(bus, &raw, "a.b", "/a/b",
                                           "org.freedesktop.DBus.Properties",
                                           "GetAll") < 0)
        {
            throw std::runtime_error("new_method_call failed");
        }
        return sdbusplus::message_t(raw, std::false_type{});
    }

    /** A sealed method call carrying `props` as a{sv}, rewound for reading:
     *  the same body shape as a Properties.GetAll reply. */
    sdbusplus::message_t getAll(const Properties& props)
    {
        auto msg = call();
        msg.append(props);
        seal(msg);
        return msg;
    }

    /** A sealed method error reply. */
    sdbusplus::message_t error(const char* name, const char* text)
    {
        auto req = call();
        seal(req);
        sd_bus_message* raw = nullptr;
        if (sd_bus_message_new_method_errorf(req.get(), &raw, name, "%s",
                                             text) < 0)
        {
            throw std::runtime_error("new_method_errorf failed");
        }
        sdbusplus::message_t reply(raw, std::false_type{});
        seal(reply);
        return reply;
    }

    static void seal(sdbusplus::message_t& msg)
    {
        if (sd_bus_message_seal(msg.get(), 1, 0) < 0 ||
            sd_bus_message_rewind(msg.get(), 1) < 0)
        {
            throw std::runtime_error("seal failed");
        }
    }
};

struct ParseGetAllReply : public ::testing::Test
{
    MessageFactory f;
    void SetUp() override
    {
        if (f.bus == nullptr)
        {
            GTEST_SKIP() << "sd-bus cannot build messages here";
        }
    }
};

} // namespace

TEST_F(ParseGetAllReply, ReadsEveryPropertyType)
{
    Properties in;
    in["Enabled"] = true;
    in["Address"] = std::string("172.31.13.1");
    in["Port"] = uint16_t{9091};
    in["Transport"] = std::string("com.nvidia.Telemetry.Nst.Transport.UDP");
    auto msg = f.getAll(in);
    const auto out = parseGetAllReply(msg);
    ASSERT_EQ(out.size(), 4u);
    EXPECT_EQ(std::get<bool>(out.at("Enabled")), true);
    EXPECT_EQ(std::get<std::string>(out.at("Address")), "172.31.13.1");
    EXPECT_EQ(std::get<uint16_t>(out.at("Port")), 9091u);
    EXPECT_EQ(std::get<std::string>(out.at("Transport")),
              "com.nvidia.Telemetry.Nst.Transport.UDP");
}

TEST_F(ParseGetAllReply, EmptyDictionaryIsEmptyProperties)
{
    auto msg = f.getAll({});
    EXPECT_TRUE(parseGetAllReply(msg).empty());
}

TEST_F(ParseGetAllReply, MethodErrorThrowsWithTheErrorName)
{
    auto msg = f.error("org.freedesktop.DBus.Error.ServiceUnknown",
                       "no settings service");
    try
    {
        parseGetAllReply(msg);
        FAIL() << "no exception";
    }
    catch (const std::runtime_error& e)
    {
        const std::string what = e.what();
        EXPECT_NE(what.find("ServiceUnknown"), std::string::npos) << what;
        EXPECT_NE(what.find("no settings service"), std::string::npos) << what;
    }
}

TEST_F(ParseGetAllReply, BodyOfAnotherShapeThrows)
{
    auto msg = f.call();
    msg.append(std::string("not a dictionary"));
    MessageFactory::seal(msg);
    EXPECT_THROW(parseGetAllReply(msg), std::runtime_error);
}

TEST(SettingsSource, ProductionSourceNeedsABusToRead)
{
    // No system bus in a unit test: attach() throws and read() before
    // attach() throws; neither may crash or block.
    auto source = tal::nst_settings::makeSdbusSource();
    ASSERT_NE(source, nullptr);
    EXPECT_THROW(source->read([](Properties, std::string) {}),
                 std::runtime_error);
    source->detach(); // never attached: a no-op
}

// --- endpoint composition from the typed properties ---

static Properties configuredHmc()
{
    Properties p;
    p["Enabled"] = true;
    p["Address"] = std::string("172.31.13.241");
    p["Port"] = uint16_t{10001};
    p["Transport"] = std::string(kTransportUdp);
    p["ActuationEnabled"] = true;
    return p;
}

TEST(EndpointsFrom, ComposesBothUris)
{
    const auto e = endpointsFrom(configuredHmc());
    EXPECT_TRUE(e.enabled);
    EXPECT_EQ(e.telemetry, "udp://172.31.13.241:10001");
    EXPECT_EQ(e.actuation, "tcp://172.31.13.241:10001");
    EXPECT_TRUE(e.problem.empty());
}

TEST(EndpointsFrom, InterfaceDefaultsWhenPropertiesAreAbsent)
{
    // Only Address set: Port defaults to 9091, Transport to UDP, Enabled
    // and ActuationEnabled to false.
    Properties p;
    p["Address"] = std::string("10.0.0.1");
    const auto e = endpointsFrom(p);
    EXPECT_FALSE(e.enabled);
    EXPECT_EQ(e.telemetry, "udp://10.0.0.1:9091");
    EXPECT_TRUE(e.actuation.empty());
    EXPECT_TRUE(e.problem.empty());
    EXPECT_EQ(endpointsFrom({}), Endpoints{});
}

TEST(EndpointsFrom, EmptyAddressMeansNoDestination)
{
    auto p = configuredHmc();
    p["Address"] = std::string();
    const auto e = endpointsFrom(p);
    EXPECT_TRUE(e.enabled);
    EXPECT_TRUE(e.telemetry.empty());
    EXPECT_TRUE(e.problem.empty());   // nothing configured is not a fault
    EXPECT_TRUE(e.actuation.empty()); // ActuationEnabled with no address
}

TEST(EndpointsFrom, NonUdpTransportAndPortZeroAreReported)
{
    auto p = configuredHmc();
    p["Transport"] =
        std::string("com.nvidia.Telemetry.Nst.Transport.QUICDatagram");
    auto e = endpointsFrom(p);
    EXPECT_TRUE(e.telemetry.empty());
    EXPECT_NE(e.problem.find("QUICDatagram"), std::string::npos) << e.problem;
    // The actuation channel is TCP whatever the telemetry transport.
    EXPECT_EQ(e.actuation, "tcp://172.31.13.241:10001");
    p = configuredHmc();
    p["Port"] = uint16_t{0};
    e = endpointsFrom(p);
    EXPECT_TRUE(e.telemetry.empty());
    EXPECT_NE(e.problem.find("port 0"), std::string::npos) << e.problem;
    EXPECT_TRUE(e.actuation.empty()); // same port: not configured either
}

TEST(EndpointsFrom, ActuationNeedsTheSwitchAndATelemetryDestination)
{
    auto p = configuredHmc();
    p["ActuationEnabled"] = false;
    EXPECT_TRUE(endpointsFrom(p).actuation.empty());
    EXPECT_EQ(endpointsFrom(p).telemetry, "udp://172.31.13.241:10001");
    p = configuredHmc();
    p["Address"] = std::string(); // enabled, no destination: nothing to dial
    EXPECT_TRUE(endpointsFrom(p).actuation.empty());
    EXPECT_TRUE(endpointsFrom(p).problem.empty());
    p.erase("ActuationEnabled"); // absent: default false
    p["Address"] = std::string("10.0.0.1");
    EXPECT_TRUE(endpointsFrom(p).actuation.empty());
}

TEST(EndpointsFrom, MistypedPropertiesTakeTheDefault)
{
    auto p = configuredHmc();
    p["Port"] = std::string("10001"); // not uint16: default 9091
    p["Enabled"] = uint16_t{1};       // not bool: default false
    const auto e = endpointsFrom(p);
    EXPECT_FALSE(e.enabled);
    EXPECT_EQ(e.telemetry, "udp://172.31.13.241:9091");
}

TEST(SettingsSource, AttachReadAndDetachOverAnOpeningBus)
{
    // The socketpair bus is "opening" (no peer): attach() installs the match
    // and read() queues the GetAll; no reply ever arrives, detach() cancels.
    MessageFactory f;
    if (f.bus == nullptr)
    {
        GTEST_SKIP() << "sd-bus cannot build messages here";
    }
    std::unique_ptr<tal::nst_settings::Source> source;
    try
    {
        source = tal::nst_settings::makeSdbusSource(
            [&] { return sdbusplus::bus_t(f.bus); });
        auto event = sdeventplus::Event::get_new();
        bool changed = false;
        source->attach(event.get(), [&] { changed = true; });
        bool replied = false;
        source->read([&](Properties, std::string) { replied = true; });
        source->read([&](Properties, std::string) { replied = true; });
        event.run(std::chrono::milliseconds(20));
        source->detach();
        EXPECT_FALSE(changed);
        EXPECT_FALSE(replied);
    }
    catch (const std::exception& e)
    {
        GTEST_SKIP() << "no usable bus here: " << e.what();
    }
}
