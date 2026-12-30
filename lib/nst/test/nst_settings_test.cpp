// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.

#include "nst_settings.hpp"

#include <sys/socket.h>
#include <systemd/sd-bus.h>
#include <systemd/sd-id128.h>

#include <sdbusplus/bus.hpp>
#include <sdbusplus/message.hpp>
#include <sdeventplus/event.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

using tal::nst_settings::applyIngress;
using tal::nst_settings::Endpoints;
using tal::nst_settings::endpointsFrom;
using tal::nst_settings::GetAllFn;
using tal::nst_settings::isObjectAbsentError;
using tal::nst_settings::kActuationAddress;
using tal::nst_settings::kActuationEnabled;
using tal::nst_settings::kActuationInterface;
using tal::nst_settings::kActuationPath;
using tal::nst_settings::kActuationPort;
using tal::nst_settings::kActuationTransport;
using tal::nst_settings::kActuationTransportTcp;
using tal::nst_settings::kIngressInterface;
using tal::nst_settings::kIngressPath;
using tal::nst_settings::kTelemetryInterface;
using tal::nst_settings::kTelemetryPath;
using tal::nst_settings::kTransportUdp;
using tal::nst_settings::mergeActuation;
using tal::nst_settings::parseGetAllReply;
using tal::nst_settings::Properties;
using tal::nst_settings::readChain;
using tal::nst_settings::transportName;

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
    in["Transport"] = std::string(kTransportUdp);
    in["AllowedTransports"] = std::vector<std::string>{kTransportUdp};
    auto msg = f.getAll(in);
    const auto out = parseGetAllReply(msg);
    ASSERT_EQ(out.size(), 5u);
    EXPECT_EQ(std::get<bool>(out.at("Enabled")), true);
    EXPECT_EQ(std::get<std::string>(out.at("Address")), "172.31.13.1");
    EXPECT_EQ(std::get<uint16_t>(out.at("Port")), 9091u);
    EXPECT_EQ(std::get<std::string>(out.at("Transport")), kTransportUdp);
    EXPECT_EQ(std::get<std::vector<std::string>>(out.at("AllowedTransports")),
              std::vector<std::string>{kTransportUdp});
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
        // The service is there or not: that is not the shape of the image.
        EXPECT_FALSE(isObjectAbsentError(what));
    }
    auto absent = f.error("org.freedesktop.DBus.Error.UnknownObject",
                          "Unknown object '/xyz/openbmc_project/telemetry/"
                          "nst/telemetry'.");
    try
    {
        parseGetAllReply(absent);
        FAIL() << "no exception";
    }
    catch (const std::runtime_error& e)
    {
        EXPECT_TRUE(isObjectAbsentError(e.what())) << e.what();
    }
}

TEST(ObjectAbsentError, NamesTheFourErrorsOfAMissingObjectOrInterface)
{
    for (const char* name : {"org.freedesktop.DBus.Error.UnknownObject",
                             "org.freedesktop.DBus.Error.UnknownInterface",
                             "org.freedesktop.DBus.Error.UnknownMethod",
                             "org.freedesktop.DBus.Error.UnknownProperty"})
    {
        EXPECT_TRUE(isObjectAbsentError(std::string("GetAll failed: ") + name))
            << name;
    }
    EXPECT_FALSE(isObjectAbsentError(
        "GetAll failed: org.freedesktop.DBus.Error.ServiceUnknown"));
    EXPECT_FALSE(isObjectAbsentError(
        "GetAll failed: org.freedesktop.DBus.Error.NoReply"));
    EXPECT_FALSE(isObjectAbsentError("GetAll reply: wrong type"));
    EXPECT_FALSE(isObjectAbsentError(""));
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

/** The two objects of a configured HMC as one read merges them: the
 *  telemetry object's properties and the actuation object's under the
 *  Actuation prefix. */
static Properties configuredHmcTwoObjects()
{
    Properties telemetry;
    telemetry["Enabled"] = true;
    telemetry["Address"] = std::string("172.31.13.241");
    telemetry["Port"] = uint16_t{9091};
    telemetry["Transport"] = std::string(kTransportUdp);
    telemetry["AllowedTransports"] = std::vector<std::string>{kTransportUdp};
    Properties actuation;
    actuation["Enabled"] = true;
    actuation["Address"] = std::string("172.31.13.241");
    actuation["Port"] = uint16_t{9091};
    actuation["Transport"] = std::string(kActuationTransportTcp);
    actuation["AllowedTransports"] =
        std::vector<std::string>{kActuationTransportTcp};
    return mergeActuation(telemetry, actuation);
}

TEST(MergeActuation, PrefixesEveryActuationPropertyAndKeepsTelemetry)
{
    const auto p = configuredHmcTwoObjects();
    ASSERT_EQ(p.size(), 10u);
    EXPECT_EQ(std::get<bool>(p.at("Enabled")), true);
    EXPECT_EQ(std::get<bool>(p.at(kActuationEnabled)), true);
    EXPECT_EQ(std::get<std::string>(p.at(kActuationAddress)), "172.31.13.241");
    EXPECT_EQ(std::get<uint16_t>(p.at(kActuationPort)), 9091u);
    EXPECT_EQ(std::get<std::string>(p.at(kActuationTransport)),
              kActuationTransportTcp);
    EXPECT_EQ(
        std::get<std::vector<std::string>>(p.at("ActuationAllowedTransports")),
        std::vector<std::string>{kActuationTransportTcp});
    // An empty actuation map leaves the telemetry map as it is.
    EXPECT_EQ(mergeActuation(p, {}), p);
}

TEST(TransportName, AcceptsThePerInterfacePrefixesOnly)
{
    EXPECT_EQ(transportName(kTransportUdp), "UDP");
    EXPECT_EQ(transportName(kActuationTransportTcp), "TCP");
    EXPECT_EQ(transportName(
                  "com.nvidia.Telemetry.Nst.Telemetry.Transport.QUICStream"),
              "QUICStream");
    EXPECT_EQ(transportName(
                  "com.nvidia.Telemetry.Nst.Actuation.Transport.QUICStream"),
              "QUICStream");
    // Another prefix (the common prefix of the single settings object of
    // images built before the split among them), a bare name or an empty
    // value is reported as it is.
    EXPECT_EQ(transportName("com.nvidia.Telemetry.Nst.Transport.UDP"),
              "com.nvidia.Telemetry.Nst.Transport.UDP");
    EXPECT_EQ(transportName("xyz.openbmc_project.Telemetry.Nst.Transport.UDP"),
              "xyz.openbmc_project.Telemetry.Nst.Transport.UDP");
    EXPECT_EQ(transportName("UDP"), "UDP");
    EXPECT_EQ(transportName(""), "");
    EXPECT_EQ(transportName("com.nvidia.Telemetry.Nst.Telemetry.Transport."),
              "com.nvidia.Telemetry.Nst.Telemetry.Transport.");
}

TEST(EndpointsFrom, TwoObjectsComposeBothUrisFromTheirOwnDestinations)
{
    auto p = configuredHmcTwoObjects();
    auto e = endpointsFrom(p);
    EXPECT_TRUE(e.enabled);
    EXPECT_EQ(e.telemetry, "udp://172.31.13.241:9091");
    EXPECT_EQ(e.actuation, "tcp://172.31.13.241:9091");
    EXPECT_TRUE(e.problem.empty());
    // The actuation destination is the actuation object's, not the
    // telemetry one (equal on the HMC by construction, not by code).
    p[kActuationAddress] = std::string("172.31.13.1");
    p[kActuationPort] = uint16_t{9092};
    e = endpointsFrom(p);
    EXPECT_EQ(e.telemetry, "udp://172.31.13.241:9091");
    EXPECT_EQ(e.actuation, "tcp://172.31.13.1:9092");
    // Its switch is the actuation object's Enabled.
    p[kActuationEnabled] = false;
    e = endpointsFrom(p);
    EXPECT_EQ(e.telemetry, "udp://172.31.13.241:9091");
    EXPECT_TRUE(e.actuation.empty());
}

TEST(EndpointsFrom, ActuationDestinationProblemsAreReported)
{
    // Port 0 on the actuation object alone: telemetry streams, no actuation.
    auto p = configuredHmcTwoObjects();
    p[kActuationPort] = uint16_t{0};
    auto e = endpointsFrom(p);
    EXPECT_EQ(e.telemetry, "udp://172.31.13.241:9091");
    EXPECT_TRUE(e.actuation.empty());
    EXPECT_NE(e.problem.find("actuation port"), std::string::npos) << e.problem;
    EXPECT_FALSE(e.transportProblem);
    // An actuation Transport the producer cannot dial (QUICStream): no
    // channel, reported as a transport problem.
    p = configuredHmcTwoObjects();
    p[kActuationTransport] =
        std::string("com.nvidia.Telemetry.Nst.Actuation.Transport.QUICStream");
    e = endpointsFrom(p);
    EXPECT_EQ(e.telemetry, "udp://172.31.13.241:9091");
    EXPECT_TRUE(e.actuation.empty());
    EXPECT_NE(e.problem.find("QUICStream"), std::string::npos) << e.problem;
    EXPECT_TRUE(e.transportProblem);
    // An empty actuation Address with the switch on: nothing to dial, no
    // problem (nothing configured is not a fault).
    p = configuredHmcTwoObjects();
    p[kActuationAddress] = std::string();
    e = endpointsFrom(p);
    EXPECT_TRUE(e.actuation.empty());
    EXPECT_TRUE(e.problem.empty());
    // A telemetry problem is reported first.
    p = configuredHmcTwoObjects();
    p["Port"] = uint16_t{0};
    p[kActuationPort] = uint16_t{0};
    e = endpointsFrom(p);
    EXPECT_NE(e.problem.find("telemetry port"), std::string::npos) << e.problem;
}

TEST(EndpointsFrom, OnlyThePerInterfacePrefixStreams)
{
    auto p = configuredHmcTwoObjects();
    EXPECT_EQ(endpointsFrom(p).telemetry, "udp://172.31.13.241:9091");
    p["Transport"] =
        std::string("com.nvidia.Telemetry.Nst.Telemetry.Transport.QUICStream");
    auto e = endpointsFrom(p);
    EXPECT_TRUE(e.telemetry.empty());
    EXPECT_TRUE(e.transportProblem);
    EXPECT_NE(e.problem.find("QUICStream"), std::string::npos) << e.problem;
    // The common prefix of the single object of images built before the
    // split is not read any more: not a transport the producer can use.
    p["Transport"] = std::string("com.nvidia.Telemetry.Nst.Transport.UDP");
    e = endpointsFrom(p);
    EXPECT_TRUE(e.telemetry.empty());
    EXPECT_TRUE(e.transportProblem);
    EXPECT_NE(e.problem.find("com.nvidia.Telemetry.Nst.Transport.UDP"),
              std::string::npos)
        << e.problem;
}

// --- the read chain over a scripted GetAll ---

namespace
{
/** Scripts the GetAll replies per object and records the order of the
 *  requests; replies are delivered synchronously, as the loop would, one
 *  after the other. */
struct ScriptedBus
{
    std::map<std::string, std::pair<Properties, std::string>> replies;
    std::vector<std::string> requests;

    GetAllFn getAll()
    {
        return [this](const char* path, const char* interface,
                      std::function<void(Properties, std::string)> reply) {
            requests.push_back(std::string(path) + " " + interface);
            const auto it = replies.find(path);
            if (it == replies.end())
            {
                reply({}, "GetAll failed: "
                          "org.freedesktop.DBus.Error.UnknownObject (Unknown "
                          "object '" +
                              std::string(path) + "'.)");
                return;
            }
            reply(it->second.first, it->second.second);
        };
    }
    void run(Properties& out, std::string& error)
    {
        bool called = false;
        readChain(getAll(), [&](Properties p, std::string e) {
            called = true;
            out = std::move(p);
            error = std::move(e);
        });
        ASSERT_TRUE(called) << "the chain did not answer";
    }
};
} // namespace

TEST(ReadChain, ReadsTheTelemetryThenTheActuationObjectAndMergesThem)
{
    ScriptedBus bus;
    Properties telemetry;
    telemetry["Enabled"] = true;
    telemetry["Address"] = std::string("172.31.13.241");
    Properties actuation;
    actuation["Enabled"] = true;
    actuation["Port"] = uint16_t{9091};
    bus.replies[kTelemetryPath] = {telemetry, ""};
    bus.replies[kActuationPath] = {actuation, ""};
    Properties out;
    std::string error;
    bus.run(out, error);
    EXPECT_TRUE(error.empty()) << error;
    // The third request is the ingress object; it is absent here (a
    // controller without the gateway), so the reply is the two as merged.
    ASSERT_EQ(bus.requests.size(), 3u);
    EXPECT_EQ(bus.requests[0],
              std::string(kTelemetryPath) + " " + kTelemetryInterface);
    EXPECT_EQ(bus.requests[1],
              std::string(kActuationPath) + " " + kActuationInterface);
    EXPECT_EQ(bus.requests[2],
              std::string(kIngressPath) + " " + kIngressInterface);
    EXPECT_EQ(out, mergeActuation(telemetry, actuation));
    EXPECT_EQ(std::get<bool>(out.at(kActuationEnabled)), true);
    EXPECT_EQ(std::get<uint16_t>(out.at(kActuationPort)), 9091u);
}

TEST(ReadChain, AnAbsentTelemetryObjectIsAnErrorLikeAnyOther)
{
    // No telemetry object (the single object of images built before the
    // split is gone from phosphor-dbus-interfaces, and nothing is read in
    // its place): the chain stops at the first step, nothing is applied,
    // the error names the telemetry object, and the module retries.
    ScriptedBus bus;
    Properties out;
    std::string error;
    bus.run(out, error);
    EXPECT_TRUE(out.empty());
    ASSERT_EQ(bus.requests.size(), 1u);
    EXPECT_EQ(bus.requests[0],
              std::string(kTelemetryPath) + " " + kTelemetryInterface);
    EXPECT_NE(error.find("telemetry object"), std::string::npos) << error;
    EXPECT_NE(error.find(kTelemetryPath), std::string::npos) << error;
    EXPECT_TRUE(isObjectAbsentError(error)) << error;
    // The interface missing on an object that exists: the same.
    bus.requests.clear();
    bus.replies[kTelemetryPath] = {
        {}, "GetAll failed: org.freedesktop.DBus.Error.UnknownInterface"};
    bus.replies[kActuationPath] = {configuredHmcTwoObjects(), ""};
    bus.run(out, error);
    EXPECT_TRUE(out.empty());
    EXPECT_EQ(bus.requests.size(), 1u);
    EXPECT_NE(error.find("UnknownInterface"), std::string::npos) << error;
}

TEST(ReadChain, AnErrorOfEitherStepEndsTheChain)
{
    // The settings service is not up: reported, retried by the module.
    ScriptedBus bus;
    bus.replies[kTelemetryPath] = {
        {}, "GetAll failed: org.freedesktop.DBus.Error.ServiceUnknown"};
    Properties out;
    std::string error;
    bus.run(out, error);
    EXPECT_NE(error.find("ServiceUnknown"), std::string::npos) << error;
    EXPECT_EQ(bus.requests.size(), 1u);
    // The telemetry object is there but the actuation object is not: an
    // image of a shape the module does not know; the error names it.
    bus.replies.clear();
    bus.replies[kTelemetryPath] = {configuredHmcTwoObjects(), ""};
    bus.run(out, error);
    EXPECT_TRUE(out.empty());
    EXPECT_NE(error.find("actuation object"), std::string::npos) << error;
    EXPECT_NE(error.find(kActuationPath), std::string::npos) << error;
    EXPECT_EQ(bus.requests.size(), 3u);
}

// --- a producer on the gateway's controller ---

namespace
{
/** The two objects as the gateway's controller holds them: the egress to a
 *  collector over QUIC, which a producer cannot use. */
Properties gatewayEgressTelemetry()
{
    Properties p;
    p["Enabled"] = true;
    p["Address"] = std::string("192.0.2.10");
    p["Port"] = uint16_t{9097};
    p["Transport"] =
        std::string("com.nvidia.Telemetry.Nst.Telemetry.Transport.QUIC");
    return p;
}
Properties gatewayEgressActuation()
{
    Properties p;
    p["Enabled"] = false;
    p["Address"] = std::string("192.0.2.10");
    p["Port"] = uint16_t{9097};
    p["Transport"] =
        std::string("com.nvidia.Telemetry.Nst.Actuation.Transport.QUIC");
    return p;
}
Properties gatewayIngress()
{
    Properties p;
    p["Address"] = std::string("172.31.13.241");
    p["Port"] = uint16_t{9091};
    p["TelemetryProtocol"] =
        std::string("com.nvidia.Telemetry.Nst.Ingress.Protocol.UDP");
    p["ActuationProtocol"] =
        std::string("com.nvidia.Telemetry.Nst.Ingress.Protocol.TCP");
    return p;
}
} // namespace

TEST(ReadChain, OnTheGatewaysControllerTheIngressIsTheDestination)
{
    ScriptedBus bus;
    bus.replies[kTelemetryPath] = {gatewayEgressTelemetry(), ""};
    bus.replies[kActuationPath] = {gatewayEgressActuation(), ""};
    Properties out;
    std::string error;
    // Without the ingress object the egress cannot be used by a producer.
    bus.run(out, error);
    EXPECT_TRUE(error.empty()) << error;
    EXPECT_TRUE(endpointsFrom(out).telemetry.empty());
    // With it, the destination is the ingress and the switches stay as
    // the two objects have them.
    bus.requests.clear();
    bus.replies[kIngressPath] = {gatewayIngress(), ""};
    bus.run(out, error);
    EXPECT_TRUE(error.empty()) << error;
    ASSERT_EQ(bus.requests.size(), 3u);
    EXPECT_EQ(bus.requests[2],
              std::string(kIngressPath) + " " + kIngressInterface);
    auto e = endpointsFrom(out);
    EXPECT_TRUE(e.enabled);
    EXPECT_EQ(e.telemetry, "udp://172.31.13.241:9091");
    EXPECT_TRUE(e.actuation.empty()); // ActuationEnabled is false
    EXPECT_TRUE(e.problem.empty()) << e.problem;
    out[kActuationEnabled] = true;
    EXPECT_EQ(endpointsFrom(out).actuation, "tcp://172.31.13.241:9091");
}

TEST(ReadChain, AnIngressErrorLeavesTheTwoObjectsAsRead)
{
    ScriptedBus bus;
    Properties telemetry;
    telemetry["Enabled"] = true;
    telemetry["Address"] = std::string("172.31.13.241");
    Properties actuation;
    actuation["Enabled"] = true;
    bus.replies[kTelemetryPath] = {telemetry, ""};
    bus.replies[kActuationPath] = {actuation, ""};
    bus.replies[kIngressPath] = {
        gatewayIngress(), "GetAll failed: org.freedesktop.DBus.Error.NoReply"};
    Properties out;
    std::string error;
    bus.run(out, error);
    EXPECT_TRUE(error.empty()) << error;
    EXPECT_EQ(out, mergeActuation(telemetry, actuation));
}

TEST(ApplyIngress, ReplacesBothDestinationsAndKeepsTheSwitches)
{
    auto p = mergeActuation(gatewayEgressTelemetry(), gatewayEgressActuation());
    applyIngress(p, gatewayIngress());
    EXPECT_EQ(std::get<std::string>(p.at("Address")), "172.31.13.241");
    EXPECT_EQ(std::get<uint16_t>(p.at("Port")), 9091u);
    EXPECT_EQ(std::get<std::string>(p.at("Transport")), kTransportUdp);
    EXPECT_EQ(std::get<std::string>(p.at(kActuationAddress)), "172.31.13.241");
    EXPECT_EQ(std::get<uint16_t>(p.at(kActuationPort)), 9091u);
    EXPECT_EQ(std::get<std::string>(p.at(kActuationTransport)),
              kActuationTransportTcp);
    EXPECT_EQ(std::get<bool>(p.at("Enabled")), true);
    EXPECT_EQ(std::get<bool>(p.at(kActuationEnabled)), false);
}

TEST(ApplyIngress, NoAddressChangesNothingAndThePortDefaults)
{
    const auto before = mergeActuation(gatewayEgressTelemetry(),
                                       gatewayEgressActuation());
    auto p = before;
    auto ingress = gatewayIngress();
    ingress.erase("Address");
    applyIngress(p, ingress);
    EXPECT_EQ(p, before);
    ingress = gatewayIngress();
    ingress.erase("Port");
    applyIngress(p, ingress);
    EXPECT_EQ(std::get<uint16_t>(p.at("Port")), 9091u);
    EXPECT_EQ(std::get<uint16_t>(p.at(kActuationPort)), 9091u);
}

TEST(EndpointsFrom, ComposesBothUris)
{
    const auto e = endpointsFrom(configuredHmcTwoObjects());
    EXPECT_TRUE(e.enabled);
    EXPECT_EQ(e.telemetry, "udp://172.31.13.241:9091");
    EXPECT_EQ(e.actuation, "tcp://172.31.13.241:9091");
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
    // The actuation switch on with no actuation Address: nothing to dial.
    // The telemetry Address is not taken in its place (the single object of
    // images built before the split, which had one destination, is gone).
    p[kActuationEnabled] = true;
    const auto a = endpointsFrom(p);
    EXPECT_EQ(a.telemetry, "udp://10.0.0.1:9091");
    EXPECT_TRUE(a.actuation.empty());
    EXPECT_TRUE(a.problem.empty());
}

TEST(EndpointsFrom, EmptyAddressMeansNoDestination)
{
    auto p = configuredHmcTwoObjects();
    p["Address"] = std::string();
    p[kActuationAddress] = std::string();
    const auto e = endpointsFrom(p);
    EXPECT_TRUE(e.enabled);
    EXPECT_TRUE(e.telemetry.empty());
    EXPECT_TRUE(e.problem.empty());   // nothing configured is not a fault
    EXPECT_TRUE(e.actuation.empty()); // ActuationEnabled with no address
}

TEST(EndpointsFrom, NonUdpTransportAndPortZeroAreReported)
{
    auto p = configuredHmcTwoObjects();
    p["Transport"] = std::string(
        "com.nvidia.Telemetry.Nst.Telemetry.Transport.QUICDatagram");
    auto e = endpointsFrom(p);
    EXPECT_TRUE(e.telemetry.empty());
    EXPECT_NE(e.problem.find("QUICDatagram"), std::string::npos) << e.problem;
    // The actuation channel is TCP whatever the telemetry transport.
    EXPECT_EQ(e.actuation, "tcp://172.31.13.241:9091");
    p = configuredHmcTwoObjects();
    p["Port"] = uint16_t{0};
    p[kActuationPort] = uint16_t{0}; // the same port number on the HMC
    e = endpointsFrom(p);
    EXPECT_TRUE(e.telemetry.empty());
    EXPECT_NE(e.problem.find("port 0"), std::string::npos) << e.problem;
    EXPECT_TRUE(e.actuation.empty()); // not configured either
}

TEST(EndpointsFrom, ActuationNeedsTheSwitchAndItsOwnDestination)
{
    auto p = configuredHmcTwoObjects();
    p[kActuationEnabled] = false;
    EXPECT_TRUE(endpointsFrom(p).actuation.empty());
    EXPECT_EQ(endpointsFrom(p).telemetry, "udp://172.31.13.241:9091");
    p = configuredHmcTwoObjects();
    p[kActuationAddress] = std::string(); // on, no destination: nothing to dial
    EXPECT_TRUE(endpointsFrom(p).actuation.empty());
    EXPECT_TRUE(endpointsFrom(p).problem.empty());
    EXPECT_EQ(endpointsFrom(p).telemetry, "udp://172.31.13.241:9091");
    p.erase(kActuationEnabled); // absent: default false
    p[kActuationAddress] = std::string("10.0.0.1");
    EXPECT_TRUE(endpointsFrom(p).actuation.empty());
}

TEST(EndpointsFrom, MistypedPropertiesTakeTheDefault)
{
    auto p = configuredHmcTwoObjects();
    p["Port"] = std::string("10001"); // not uint16: default 9091
    p["Enabled"] = uint16_t{1};       // not bool: default false
    const auto e = endpointsFrom(p);
    EXPECT_FALSE(e.enabled);
    EXPECT_EQ(e.telemetry, "udp://172.31.13.241:9091");
}

TEST(SettingsSource, AttachReadAndDetachOverAnOpeningBus)
{
    // The socketpair bus is "opening" (no peer): attach() installs the two
    // matches and read() queues the first GetAll of the chain; no reply ever
    // arrives, detach() cancels.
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

// --- the production source over a peer that answers like the settings
// service ---

namespace
{
/** The other end of a socketpair, run as an sd-bus server on its own
 *  thread (one connection, one thread). It answers Hello and AddMatch as
 *  the bus daemon would, so the client side is an ordinary bus client with
 *  a unique name; answers Properties.GetAll from a script per object path;
 *  emits a PropertiesChanged signal on request; and can hold the calls it
 *  receives until released. */
struct PeerBus
{
    struct Reply
    {
        Properties props;
        std::string error;       // D-Bus error name; empty: a method return
        bool wrongShape = false; // a method return whose body is not a{sv}
    };

    sd_bus* server = nullptr;
    int clientFd = -1;
    bool ok = false;
    std::thread thread;
    std::atomic<bool> stop{false};
    std::atomic<bool> emitChange{false};
    /** The same signal on the ingress object. */
    std::atomic<bool> emitIngressChange{false};
    std::atomic<bool> hold{false};
    std::mutex mutex;
    std::map<std::string, Reply> script;
    std::vector<std::string> requests;
    std::vector<sd_bus_message*> held;

    PeerBus()
    {
        int fds[2] = {-1, -1};
        sd_id128_t id{};
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) < 0)
        {
            return;
        }
        clientFd = fds[0];
        if (sd_bus_new(&server) < 0 ||
            sd_bus_set_fd(server, fds[1], fds[1]) < 0 ||
            sd_id128_randomize(&id) < 0 ||
            sd_bus_set_server(server, 1, id) < 0 ||
            sd_bus_set_anonymous(server, 1) < 0 ||
            sd_bus_add_filter(server, nullptr, onMessage, this) < 0 ||
            sd_bus_start(server) < 0)
        {
            return;
        }
        ok = true;
        thread = std::thread([this] { run(); });
    }
    ~PeerBus()
    {
        stop = true;
        if (thread.joinable())
        {
            thread.join();
        }
        for (sd_bus_message* m : held)
        {
            sd_bus_message_unref(m);
        }
        if (server != nullptr)
        {
            sd_bus_unref(server);
        }
        if (clientFd >= 0)
        {
            ::close(clientFd);
        }
    }

    /** The client end as the connection the source owns (BusOpener). */
    sdbusplus::bus_t open()
    {
        sd_bus* client = nullptr;
        if (sd_bus_new(&client) < 0 ||
            sd_bus_set_fd(client, clientFd, clientFd) < 0 ||
            sd_bus_set_bus_client(client, 1) < 0 || sd_bus_start(client) < 0)
        {
            throw std::runtime_error("client bus not started");
        }
        clientFd = -1; // the connection owns it now
        // The wrapper takes over this one reference (no second ref).
        return sdbusplus::bus_t(client, std::false_type{});
    }

    void answer(const char* path, Reply reply)
    {
        std::lock_guard<std::mutex> lock(mutex);
        script[path] = std::move(reply);
    }
    std::vector<std::string> requested()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return requests;
    }

    static int onMessage(sd_bus_message* m, void* userdata, sd_bus_error*)
    {
        auto* self = static_cast<PeerBus*>(userdata);
        if (sd_bus_message_is_method_call(m, "org.freedesktop.DBus", "Hello"))
        {
            sd_bus_reply_method_return(m, "s", ":1.7");
            return 1;
        }
        if (sd_bus_message_is_method_call(m, "org.freedesktop.DBus",
                                          "AddMatch") ||
            sd_bus_message_is_method_call(m, "org.freedesktop.DBus",
                                          "RemoveMatch"))
        {
            sd_bus_reply_method_return(m, nullptr);
            return 1;
        }
        if (sd_bus_message_is_method_call(m, "org.freedesktop.DBus.Properties",
                                          "GetAll"))
        {
            if (self->hold)
            {
                self->held.push_back(sd_bus_message_ref(m));
                return 1;
            }
            self->reply(m);
            return 1;
        }
        return 0;
    }

    void reply(sd_bus_message* m)
    {
        const char* iface = nullptr;
        sd_bus_message_read(m, "s", &iface);
        const std::string path = sd_bus_message_get_path(m);
        Reply r;
        {
            std::lock_guard<std::mutex> lock(mutex);
            requests.push_back(path + " " + (iface != nullptr ? iface : ""));
            const auto it = script.find(path);
            if (it == script.end())
            {
                r.error = "org.freedesktop.DBus.Error.UnknownObject";
            }
            else
            {
                r = it->second;
            }
        }
        if (!r.error.empty())
        {
            sd_bus_reply_method_errorf(m, r.error.c_str(), "scripted");
            return;
        }
        sd_bus_message* raw = nullptr;
        if (sd_bus_message_new_method_return(m, &raw) < 0)
        {
            return;
        }
        sdbusplus::message_t ret(raw, std::false_type{});
        if (r.wrongShape)
        {
            ret.append(std::string("not a dictionary"));
        }
        else
        {
            ret.append(r.props);
        }
        sd_bus_send(nullptr, raw, nullptr);
    }

    void run()
    {
        while (!stop)
        {
            while (sd_bus_process(server, nullptr) > 0)
            {}
            if (!hold && !held.empty())
            {
                for (sd_bus_message* m : held)
                {
                    reply(m);
                    sd_bus_message_unref(m);
                }
                held.clear();
            }
            if (emitChange.exchange(false))
            {
                sd_bus_message* sig = nullptr;
                if (sd_bus_message_new_signal(server, &sig, kTelemetryPath,
                                              "org.freedesktop.DBus.Properties",
                                              "PropertiesChanged") >= 0)
                {
                    sdbusplus::message_t signal(sig, std::false_type{});
                    signal.append(std::string(kTelemetryInterface),
                                  Properties{}, std::vector<std::string>{});
                    sd_bus_send(server, sig, nullptr);
                }
            }
            if (emitIngressChange.exchange(false))
            {
                sd_bus_message* sig = nullptr;
                if (sd_bus_message_new_signal(server, &sig, kIngressPath,
                                              "org.freedesktop.DBus.Properties",
                                              "PropertiesChanged") >= 0)
                {
                    sdbusplus::message_t signal(sig, std::false_type{});
                    signal.append(std::string(kIngressInterface), Properties{},
                                  std::vector<std::string>{});
                    sd_bus_send(server, sig, nullptr);
                }
            }
            if (sd_bus_wait(server, 2000) < 0)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
    }
};

struct SdbusSourceOverAPeer : public ::testing::Test
{
    PeerBus peer;
    sdeventplus::Event event = sdeventplus::Event::get_new();
    std::unique_ptr<tal::nst_settings::Source> source;
    std::vector<std::pair<Properties, std::string>> replies;
    unsigned changes = 0;

    void SetUp() override
    {
        if (!peer.ok)
        {
            GTEST_SKIP() << "sd-bus cannot serve a socketpair here";
        }
        source =
            tal::nst_settings::makeSdbusSource([this] { return peer.open(); });
        source->attach(event.get(), [this] { ++changes; });
    }
    void TearDown() override
    {
        if (source)
        {
            source->detach();
        }
    }
    void read()
    {
        source->read([this](Properties p, std::string e) {
            replies.emplace_back(std::move(p), std::move(e));
        });
    }
    /** Run the client's loop until `pred` holds or 3 s have passed. */
    template <typename Pred>
    bool runUntil(Pred pred)
    {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::seconds(3);
        while (!pred())
        {
            if (std::chrono::steady_clock::now() >= deadline)
            {
                return false;
            }
            event.run(std::chrono::milliseconds(5));
        }
        return true;
    }
    static Properties telemetry()
    {
        Properties p;
        p["Enabled"] = true;
        p["Address"] = std::string("172.31.13.241");
        p["Port"] = uint16_t{9091};
        return p;
    }
    static Properties actuation()
    {
        Properties p;
        p["Enabled"] = true;
        p["Address"] = std::string("172.31.13.241");
        return p;
    }
};
} // namespace

TEST_F(SdbusSourceOverAPeer, ReadsBothObjectsAndDeliversTheMergedView)
{
    peer.answer(kTelemetryPath, {telemetry(), {}, false});
    peer.answer(kActuationPath, {actuation(), {}, false});
    read();
    ASSERT_TRUE(runUntil([&] { return replies.size() == 1; }));
    EXPECT_TRUE(replies[0].second.empty()) << replies[0].second;
    EXPECT_EQ(replies[0].first, mergeActuation(telemetry(), actuation()));
    const auto requests = peer.requested();
    ASSERT_EQ(requests.size(), 3u);
    EXPECT_EQ(requests[0],
              std::string(kTelemetryPath) + " " + kTelemetryInterface);
    EXPECT_EQ(requests[1],
              std::string(kActuationPath) + " " + kActuationInterface);
    EXPECT_EQ(requests[2], std::string(kIngressPath) + " " + kIngressInterface);
    EXPECT_EQ(changes, 0u);
}

TEST_F(SdbusSourceOverAPeer, AnErrorReplyIsDeliveredWithItsName)
{
    // No telemetry object on the peer: the reply handler gets the D-Bus
    // error name, and nothing else is read.
    read();
    ASSERT_TRUE(runUntil([&] { return replies.size() == 1; }));
    EXPECT_TRUE(replies[0].first.empty());
    EXPECT_NE(replies[0].second.find("telemetry object"), std::string::npos)
        << replies[0].second;
    EXPECT_TRUE(isObjectAbsentError(replies[0].second)) << replies[0].second;
    EXPECT_EQ(peer.requested().size(), 1u);
    // The actuation object failing: named as well, the telemetry
    // properties are not delivered in part.
    peer.answer(kTelemetryPath, {telemetry(), {}, false});
    peer.answer(kActuationPath,
                {{}, "org.freedesktop.DBus.Error.UnknownInterface", false});
    read();
    ASSERT_TRUE(runUntil([&] { return replies.size() == 2; }));
    EXPECT_TRUE(replies[1].first.empty());
    EXPECT_NE(replies[1].second.find("actuation object"), std::string::npos)
        << replies[1].second;
    EXPECT_NE(replies[1].second.find("UnknownInterface"), std::string::npos)
        << replies[1].second;
}

TEST_F(SdbusSourceOverAPeer, AReplyOfAnotherShapeIsAnError)
{
    peer.answer(kTelemetryPath, {{}, {}, true});
    read();
    ASSERT_TRUE(runUntil([&] { return replies.size() == 1; }));
    EXPECT_TRUE(replies[0].first.empty());
    EXPECT_NE(replies[0].second.find("GetAll reply"), std::string::npos)
        << replies[0].second;
}

TEST_F(SdbusSourceOverAPeer, APropertiesChangedSignalRunsTheChangeHandler)
{
    peer.emitChange = true;
    ASSERT_TRUE(runUntil([&] { return changes == 1; }));
    EXPECT_TRUE(replies.empty());
    peer.emitChange = true;
    ASSERT_TRUE(runUntil([&] { return changes == 2; }));
}

TEST_F(SdbusSourceOverAPeer, AChangeOfTheIngressObjectRunsTheChangeHandler)
{
    // The destination of a producer on the gateway's controller is the
    // ingress object's, so a change of it is a change of the settings.
    peer.emitIngressChange = true;
    ASSERT_TRUE(runUntil([&] { return changes == 1; }));
    EXPECT_TRUE(replies.empty());
}

TEST_F(SdbusSourceOverAPeer, ASecondReadReplacesOneInFlightAndDetachCancels)
{
    peer.answer(kTelemetryPath, {telemetry(), {}, false});
    peer.answer(kActuationPath, {actuation(), {}, false});
    peer.hold = true;
    read();
    ASSERT_TRUE(runUntil(
        [&] { return peer.requested().size() == 0 && replies.empty(); }));
    read(); // the first read's reply is no longer delivered
    peer.hold = false;
    ASSERT_TRUE(runUntil([&] { return replies.size() == 1; }));
    EXPECT_TRUE(replies[0].second.empty()) << replies[0].second;
    event.run(std::chrono::milliseconds(50));
    EXPECT_EQ(replies.size(), 1u);
    // A read cancelled by detach() delivers nothing afterwards.
    peer.hold = true;
    read();
    event.run(std::chrono::milliseconds(20));
    source->detach();
    peer.hold = false;
    event.run(std::chrono::milliseconds(50));
    EXPECT_EQ(replies.size(), 1u);
}
