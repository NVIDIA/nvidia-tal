// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
//
// Wire-schema guard for the libnst pin.
//
// The real library is driven through its producer API exactly as the module
// drives it (AddDevice, AddSensor, AcquireReading, AddValue, Dispatch,
// Device::DispatchSensorManifest: the manifest goes out in per-device
// parts), with a UDP socket on 127.0.0.1 as the endpoint. The
// datagrams are then walked by an independent FlatBuffers reader written here
// (hand-written slot numbers, union tags and widths; zapp_generated.h is NOT
// used, it would move with the library) and compared with the layout recorded
// first recorded at zapp main 8118c782 (the wire bytes and the API
// fingerprint have not moved since). The library revision itself is not
// recorded here: nvidia-tal takes libnst from the platform recipe, and a
// recipe move needs no re-baseline unless the wire types changed; on a
// mismatch the test prints the installed library's own version string
// (::nst::Nst::Version()). Any difference means collectors built for the
// previous generation would misread this producer, so every assertion fails
// with the one sentence `changed()` builds. Re-baselining:
// lib/nst/WIRE_TYPES.md ("Wire-format change detection").
//
// The file compiles against the API of the previous pin too (no INT64/UINT64
// precision, uint64_t interval, no GPUMgmtUnits), so that against the wrong
// library the guard fails at run time with the sentence rather than at compile
// time.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <nst_api.h>
#include <openssl/evp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

namespace
{

// The revision the vendored schema-database format files were copied from
// (the format has not changed since; comments only).
constexpr std::string_view kVendoredPin = "8118c782";

/** The installed library's own version string (::nst::Nst::Version())
 *  and, when the build passed it, the pkg-config version of the libnst the
 *  test was linked against (NST_LIBNST_VERSION from meson). */
std::string installedLibraryVersion()
{
    std::string v = "version ";
    v += ::nst::Nst::Version();
    const char* pkg = std::getenv("NST_LIBNST_VERSION");
    if (pkg != nullptr && *pkg != '\0')
    {
        v += " (pkg-config ";
        v += pkg;
        v += ")";
    }
    return v;
}

std::string changed(std::string_view what)
{
    std::string s = "libnst wire schema changed (";
    s += what;
    s += "): collectors on the previous generation will misread this "
         "producer; re-baseline this test only after the NST spec revision "
         "and the collector pin are confirmed (see lib/nst/WIRE_TYPES.md); "
         "installed libnst ";
    s += installedLibraryVersion();
    return s;
}

// ---------------------------------------------------------------------------
// API compatibility shims: the names below differ between the previous pin
// and 8118c782. They let the file compile against both so the detection is a
// run-time failure with the sentence.
// ---------------------------------------------------------------------------

template <class M>
struct ThirdArg;
template <class R, class C, class A, class B, class D>
struct ThirdArg<R (C::*)(A, B, D)>
{
    using type = D;
};
// The interval type of Device::AcquireReading (uint64_t before, uint16_t at
// the pin).
using IntervalMs = ThirdArg<decltype(&::nst::Device::AcquireReading)>::type;

// Precision enumerators that the previous pin lacked: nullopt when absent.
template <class P = ::nst::Nst::Precision>
constexpr auto precisionInt64(int) -> decltype(P::INT64, std::optional<P>{})
{
    return P::INT64;
}
template <class P = ::nst::Nst::Precision>
constexpr std::optional<P> precisionInt64(long)
{
    return std::nullopt;
}
template <class P = ::nst::Nst::Precision>
constexpr auto precisionUint64(int) -> decltype(P::UINT64, std::optional<P>{})
{
    return P::UINT64;
}
template <class P = ::nst::Nst::Precision>
constexpr std::optional<P> precisionUint64(long)
{
    return std::nullopt;
}

// How long a test listens for a datagram that must NOT come (loopback
// delivery is immediate; this only bounds the wait).
constexpr std::chrono::milliseconds kNoFurtherDatagramWait{50};

// Device::DispatchSensorManifest, the call the module sends the manifest
// with (one part of one device): false when the library lacks it.
template <class D = ::nst::Device>
static auto dispatchSensors(D& device, const int32_t* ids, size_t count, int)
    -> decltype(device.DispatchSensorManifest(ids, count), bool{})
{
    device.DispatchSensorManifest(ids, count);
    return true;
}
template <class D = ::nst::Device>
static bool dispatchSensors(D&, const int32_t*, size_t, long)
{
    return false;
}

// Reading::AddValue with a type the previous pin's variant may not hold.
template <class T>
bool addTyped(::nst::Reading& reading, T value)
{
    if constexpr (std::is_constructible_v<::nst::Reading::Precision, T>)
    {
        reading.AddValue(::nst::Reading::Precision(value));
        return true;
    }
    else
    {
        (void)reading;
        (void)value;
        return false;
    }
}

// ---------------------------------------------------------------------------
// Independent wire reader: container, payload headers and FlatBuffers tables.
// Little endian, bounds checked; a read outside the buffer throws and fails
// the test with the position.
// ---------------------------------------------------------------------------

struct Buf
{
    const uint8_t* p = nullptr;
    size_t n = 0;

    void need(size_t off, size_t len) const
    {
        if (off > n || len > n - off)
        {
            throw std::out_of_range("wire read at " + std::to_string(off) +
                                    "+" + std::to_string(len) + " beyond " +
                                    std::to_string(n) + " bytes");
        }
    }
    /** A scalar at `off`, decoded from the wire's little-endian byte
     *  order (FlatBuffers stores every scalar little-endian): the bytes are
     *  reversed on a big-endian host before the bit_cast, so the reader
     *  never depends on host byte order. */
    template <class T>
    T at(size_t off) const
    {
        static_assert(std::is_trivially_copyable_v<T>);
        need(off, sizeof(T));
        std::array<uint8_t, sizeof(T)> bytes{};
        std::memcpy(bytes.data(), p + off, sizeof(T));
        if constexpr (std::endian::native == std::endian::big)
        {
            std::reverse(bytes.begin(), bytes.end());
        }
        return std::bit_cast<T>(bytes);
    }
};

// A FlatBuffers table: its position, vtable and the two vtable sizes.
struct Table
{
    const Buf* b = nullptr;
    size_t pos = 0;
    size_t vt = 0;
    uint16_t vtsize = 0;
    uint16_t objsize = 0;

    static Table at(const Buf& b, size_t pos)
    {
        Table t;
        t.b = &b;
        t.pos = pos;
        const auto soff = b.at<int32_t>(pos);
        t.vt = static_cast<size_t>(static_cast<int64_t>(pos) - soff);
        t.vtsize = b.at<uint16_t>(t.vt);
        t.objsize = b.at<uint16_t>(t.vt + 2);
        return t;
    }
    // Number of slots the vtable describes (trailing absent fields are
    // trimmed by the builder, so this is the last written field + 1).
    size_t slots() const
    {
        return vtsize < 4 ? 0 : (vtsize - 4) / 2;
    }
    // Byte offset of a field inside the table, 0 when absent.
    uint16_t fieldOff(size_t slot) const
    {
        if (slot >= slots())
        {
            return 0;
        }
        return b->at<uint16_t>(vt + 4 + 2 * slot);
    }
    bool has(size_t slot) const
    {
        return fieldOff(slot) != 0;
    }
    template <class T>
    std::optional<T> scalar(size_t slot) const
    {
        const auto off = fieldOff(slot);
        if (off == 0)
        {
            return std::nullopt;
        }
        return b->at<T>(pos + off);
    }
    // Absolute position of an inline struct field.
    std::optional<size_t> structPos(size_t slot) const
    {
        const auto off = fieldOff(slot);
        if (off == 0)
        {
            return std::nullopt;
        }
        return pos + off;
    }
    // Absolute position the offset field points at (table, vector, string).
    std::optional<size_t> indirect(size_t slot) const
    {
        const auto off = fieldOff(slot);
        if (off == 0)
        {
            return std::nullopt;
        }
        const size_t at = pos + off;
        return at + b->at<uint32_t>(at);
    }
    std::optional<Table> table(size_t slot) const
    {
        const auto p = indirect(slot);
        if (!p)
        {
            return std::nullopt;
        }
        return Table::at(*b, *p);
    }
};

struct Vec
{
    const Buf* b = nullptr;
    size_t pos = 0; // position of the length word
    uint32_t len = 0;
    size_t data() const
    {
        return pos + 4;
    }
    template <class T>
    T elem(size_t i) const
    {
        return b->at<T>(data() + i * sizeof(T));
    }
    // Element i of a vector of offsets to tables.
    Table tableAt(size_t i) const
    {
        const size_t at = data() + i * 4;
        return Table::at(*b, at + b->at<uint32_t>(at));
    }
};

std::optional<Vec> vector(const Table& t, size_t slot)
{
    const auto p = t.indirect(slot);
    if (!p)
    {
        return std::nullopt;
    }
    Vec v;
    v.b = t.b;
    v.pos = *p;
    v.len = t.b->at<uint32_t>(*p);
    return v;
}

std::optional<std::string> string(const Table& t, size_t slot)
{
    const auto v = vector(t, slot);
    if (!v)
    {
        return std::nullopt;
    }
    t.b->need(v->data(), v->len);
    return std::string(reinterpret_cast<const char*>(t.b->p + v->data()),
                       v->len);
}

// Bytes from a field's offset to the next field (or the end of the table).
uint16_t fieldGap(const Table& t, size_t slot)
{
    const uint16_t off = t.fieldOff(slot);
    uint16_t next = t.objsize;
    for (size_t i = 0; i < t.slots(); ++i)
    {
        const uint16_t o = t.fieldOff(i);
        if (o > off && o < next)
        {
            next = o;
        }
    }
    return static_cast<uint16_t>(next - off);
}

Table root(const Buf& b)
{
    return Table::at(b, b.at<uint32_t>(0));
}

// Container: 'TEL' + version byte, then payload headers {iana u32, type u32,
// size u16} each followed by its FlatBuffer.
constexpr size_t kContainerHeaderSize = 4;
constexpr size_t kPayloadHeaderSize = 10;
constexpr uint8_t kContainerVersion = 1;
constexpr uint32_t kIanaOcp = 42623;
constexpr uint32_t kIanaNvidia = 5703;
constexpr uint32_t kTypeTimeseries = 1;
constexpr uint32_t kTypeSensorManifest = 2;
constexpr uint32_t kTypeAggregateTimeseries = 3;

struct Payload
{
    uint32_t iana = 0;
    uint32_t type = 0;
    std::vector<uint8_t> bytes;
    Buf buf() const
    {
        return Buf{bytes.data(), bytes.size()};
    }
};

struct Frame
{
    std::array<uint8_t, 3> magic{};
    uint8_t version = 0;
    std::vector<Payload> payloads;
};

Frame parseFrame(const std::vector<uint8_t>& dgram)
{
    Buf b{dgram.data(), dgram.size()};
    Frame f;
    b.need(0, kContainerHeaderSize);
    std::memcpy(f.magic.data(), dgram.data(), 3);
    f.version = dgram[3];
    size_t cur = kContainerHeaderSize;
    while (cur < dgram.size())
    {
        Payload p;
        p.iana = b.at<uint32_t>(cur);
        p.type = b.at<uint32_t>(cur + 4);
        const auto size = b.at<uint16_t>(cur + 8);
        cur += kPayloadHeaderSize;
        b.need(cur, size);
        p.bytes.assign(dgram.begin() + static_cast<long>(cur),
                       dgram.begin() + static_cast<long>(cur + size));
        cur += size;
        f.payloads.push_back(std::move(p));
    }
    return f;
}

// ---------------------------------------------------------------------------
// Golden layout first recorded at zapp main 8118c782 (zapp.fbs,
// namespace zapp.schema.v1). Slot numbers count every field, a union taking two
// (type then value).
// ---------------------------------------------------------------------------

namespace golden
{
// table SensorManifest { sensors: [Sensor]; }
constexpr size_t kManifestSensors = 0;
// table Sensor { sensor_id: int32 = -1; device_uuidv8: DeviceURN;
//   sensor_label: [uint8]; unit: Unit; device_detail: DeviceDetail;
//   redfish_metadata: RedfishSensorMetadata; }
constexpr size_t kSensorId = 0;
constexpr size_t kSensorUrn = 1;
constexpr size_t kSensorLabel = 2;
constexpr size_t kSensorUnitType = 3;
constexpr size_t kSensorUnit = 4;
constexpr size_t kSensorDetail = 5;
constexpr size_t kSensorRedfish = 6;
// union Unit { PLDMUnit, GPUMgmtUnit }
constexpr uint8_t kUnitPldm = 1;
[[maybe_unused]] constexpr uint8_t kUnitGpuMgmt = 2;
// table PLDMUnit { unit: PLDMSensorUnits (uint16); }
constexpr size_t kPldmUnitValue = 0;
// table DeviceDetail { type, id, manufacturer, model_name, model_version,
//   serial_number, hw_revision: string }
constexpr size_t kDetailType = 0;
constexpr size_t kDetailId = 1;
constexpr size_t kDetailManufacturer = 2;
constexpr size_t kDetailModelName = 3;
constexpr size_t kDetailModelVersion = 4;
constexpr size_t kDetailSerial = 5;
constexpr size_t kDetailHwRevision = 6;
// struct DeviceURN { namespace: Namespace { iana_id: uint32;
//   schema_id: uint32 }; device_id: uint64; }  (16 bytes inline)
constexpr size_t kUrnIana = 0;
constexpr size_t kUrnSchema = 4;
constexpr size_t kUrnDevice = 8;
constexpr size_t kUrnSize = 16;
// The URN is a UUIDv8 as its 16 wire bytes stand (libnst rel/0.4.x e8479dd6;
// before that revision the markers sat at bit 15 of schema_id and bit 63 of
// device_id, which put them in the wrong bytes of the little-endian fields).
// The version nibble 1000b is byte 6: bits 23..20 of the schema_id field,
// with the 28-bit schema id split around it. The variant bits 10b are the
// top of byte 8: bits 7..6 of the device_id field, with the 62-bit device id
// split around them.
constexpr uint32_t urnSchemaField(uint32_t schemaId)
{
    return ((schemaId >> 20) << 24) | 0x00800000U | (schemaId & 0x000FFFFFU);
}
constexpr uint64_t urnDeviceField(uint64_t deviceId)
{
    return ((deviceId >> 6) << 8) | 0x80U | (deviceId & 0x3FU);
}
constexpr size_t kUrnVersionByte = 6;
constexpr size_t kUrnVariantByte = 8;
// table Timeseries { device_uuidv8: DeviceURN; readings: [Reading];
//   snapshots: [Snapshot]; }
constexpr size_t kTsUrn = 0;
constexpr size_t kTsReadings = 1;
constexpr size_t kTsSnapshots = 2;
// table Reading { sensor_id: int32 = -1; window: WindowReadings;
//   instance: InstanceReadings; }
constexpr size_t kReadingId = 0;
constexpr size_t kReadingWindowType = 1;
constexpr size_t kReadingWindow = 2;
constexpr size_t kReadingInstanceType = 3;
constexpr size_t kReadingInstance = 4;
// union InstanceReadings / SnapshotValue member order (tags)
constexpr uint8_t kInt16 = 1;
constexpr uint8_t kUint16 = 2;
constexpr uint8_t kInt32 = 3;
constexpr uint8_t kUint32 = 4;
constexpr uint8_t kInt64 = 5;
constexpr uint8_t kUint64 = 6;
constexpr uint8_t kFloat32 = 7;
constexpr uint8_t kFloat64 = 8;
constexpr uint8_t kByte = 9;
constexpr uint8_t kBool = 10;
// union WindowReadings: same order, no Bool member
constexpr uint8_t kWindowFloat32 = 7;
constexpr uint8_t kWindowFloat64 = 8;
// table InstanceReadingsArray<T> { items: [InstanceReadings<T>]; }
constexpr size_t kArrayItems = 0;
// table InstanceReadings<T> { start_ms: uint64; interval_ms: uint16;
//   time_offsets: [uint16]; values: [T]; }
constexpr size_t kIrStart = 0;
constexpr size_t kIrInterval = 1;
constexpr size_t kIrOffsets = 2;
constexpr size_t kIrValues = 3;
// Width of interval_ms: the gap from its offset to the next field inside
// the table (2 bytes plus at most 2 of padding); a uint64 would need 8.
constexpr uint16_t kIrIntervalMaxGap = 4;
// table WindowReading<T> { start_ms: uint64; end_ms: uint64;
//   nsamples: uint16; min: T; max: T; average: float64; }
constexpr size_t kWrStart = 0;
constexpr size_t kWrEnd = 1;
constexpr size_t kWrSamples = 2;
constexpr size_t kWrMin = 3;
constexpr size_t kWrMax = 4;
constexpr size_t kWrAverage = 5;
// table Snapshot { timestamp_ms: uint64; readings: [SnapshotReading]; }
constexpr size_t kSnapTimestamp = 0;
constexpr size_t kSnapReadings = 1;
// table SnapshotReading { sensor_id: int32 = -1; value: SnapshotValue; }
constexpr size_t kSrId = 0;
constexpr size_t kSrValueType = 1;
constexpr size_t kSrValue = 2;
// table SnapshotValue<T> { value: T; }
constexpr size_t kSvValue = 0;
// table AggregateSystemReadings { system_id: [uint8];
//   aggregate_readings: [AggregateReading]; }
constexpr size_t kAggSystemId = 0;
constexpr size_t kAggReadings = 1;
// table AggregateReading { value: AggregateReadingValue; }
constexpr size_t kArValueType = 0;
constexpr size_t kArValue = 1;
// union AggregateReadingValue { AggregateSystemReadings, Timeseries }
constexpr uint8_t kArTimeseries = 2;

// Enumerators the module puts on the wire (zapp.fbs PLDMSensorUnits).
constexpr uint16_t kDegreesC = 2;
constexpr uint16_t kWatts = 7;
constexpr uint16_t kJoules = 8;
constexpr uint16_t kOemUnit = 255;
constexpr int kPrecisionCount = 10;

// Fingerprints (SHA-256, hex). API header extract of the wire-facing
// declarations, unchanged since zapp main 8118c782: see apiExtract() below;
// print with
//   NST_WIRE_DUMP=<file> ./nst_wire_schema_test --gtest_filter=*Fingerprint*
constexpr std::string_view kApiFingerprint =
    "b401a18305702b5a5a2177f4017f4bfe517f617ac0e3ac30c8ffb67e34c2720c";
// api/flatbuffer/schemadb/v1/schema_db.fbs at kVendoredPin (8118c782) with the
// file identifier libnst rel/0.4.x e8479dd6 accepts ("NSDB"; it was "ZSDB")
constexpr std::string_view kSchemaDbFbsSha =
    "a08a9fbc6dd56c31713a038e93be638d226081e1045b573185d533e2a9c39efa";
// schema_db/zapp-manifest.schema.json of the library at kVendoredPin (now
// libnst/schema_db/nst-manifest.schema.json upstream; wording changes only)
constexpr std::string_view kManifestJsonSchemaSha =
    "9115ea9d982195f7f1b84803d3157d62c108351903ae8914e42fbb29311dd951";
} // namespace golden

// ---------------------------------------------------------------------------
// Producer over the real library with a loopback UDP endpoint.
// ---------------------------------------------------------------------------

class Producer
{
  public:
    static constexpr uint32_t kSchemaId = 1; // catalog "gpu"
    static constexpr uint64_t kDeviceId = 0x0123456789ABCDEFULL; // 62-bit
    static constexpr uint64_t kPacketSize = 8192;

    Producer()
    {
        fd_ = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (fd_ < 0)
        {
            throw std::runtime_error("socket");
        }
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        if (::bind(fd_, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0)
        {
            throw std::runtime_error("bind");
        }
        socklen_t len = sizeof(a);
        if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&a), &len) != 0)
        {
            throw std::runtime_error("getsockname");
        }
        port_ = ntohs(a.sin_port);

        nst_ = ::nst::Nst::Create();
        if (!nst_)
        {
            throw std::runtime_error("Nst::Create");
        }
        // The module's order (nst_module.cpp applySettings): endpoint and
        // packet size, no automatic sends, then active.
        nst_->SetConfig(::nst::ConfigKey::ACTIVE, false);
        nst_->SetConfig(::nst::ConfigKey::ENDPOINT_URL,
                        std::string("udp://127.0.0.1:") +
                            std::to_string(port_));
        nst_->SetConfig(::nst::ConfigKey::TRANSPORT_PACKET_SIZE, kPacketSize);
        nst_->SetConfig(::nst::ConfigKey::MANIFEST_AUTO_SEND, false);
        nst_->SetConfig(::nst::ConfigKey::TELEMETRY_AUTO_SEND, false);
        nst_->SetConfig(::nst::ConfigKey::ACTIVE, true);
        device_ = nst_->AddDevice(kIanaNvidia, kSchemaId, kDeviceId);
        if (device_ == nullptr)
        {
            throw std::runtime_error("AddDevice");
        }
    }
    ~Producer()
    {
        nst_.reset();
        ::close(fd_);
    }
    Producer(const Producer&) = delete;
    Producer& operator=(const Producer&) = delete;

    ::nst::Nst& lib()
    {
        return *nst_;
    }
    ::nst::Device& device()
    {
        return *device_;
    }

    // The manifest entries of `ids` as the module sends them: one part of
    // this device. False (and a failed test) when the library cannot.
    bool sendManifest(const std::vector<int32_t>& ids)
    {
        if (!dispatchSensors(*device_, ids.data(), ids.size(), 0))
        {
            ADD_FAILURE() << changed("Device::DispatchSensorManifest is gone");
            return false;
        }
        return true;
    }

    // One datagram, or empty after the timeout.
    std::vector<uint8_t> receive(
        std::chrono::milliseconds timeout = std::chrono::milliseconds(2000))
    {
        pollfd p{fd_, POLLIN, 0};
        const int rc = ::poll(&p, 1, static_cast<int>(timeout.count()));
        if (rc <= 0)
        {
            return {};
        }
        std::vector<uint8_t> buf(65536);
        const ssize_t n = ::recv(fd_, buf.data(), buf.size(), 0);
        if (n < 0)
        {
            return {};
        }
        buf.resize(static_cast<size_t>(n));
        return buf;
    }

    // A sensor with the detail the module sends (type, id, model_name,
    // serial_number; manufacturer, model_version, hw_revision empty).
    void addSensor(int32_t id, ::nst::PLDMSensorUnits unit)
    {
        ::nst::SensorInfo info;
        info.sensor_id = id;
        info.unit = unit;
        ::nst::DeviceDetail d;
        d.type = "GPU";
        d.id = "GPU_0";
        d.model_name = "gpu";
        d.serial_number = "SN0";
        info.device_detail = d;
        device_->AddSensor(std::move(info));
    }

  private:
    int fd_ = -1;
    uint16_t port_ = 0;
    ::nst::NstPtr nst_{nullptr, [](::nst::Nst*) noexcept {}};
    ::nst::Device* device_ = nullptr;
};

uint64_t nowMs()
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

// The only payload of a datagram with the expected ids, or a failed test.
std::optional<Payload> onePayload(const std::vector<uint8_t>& dgram,
                                  uint32_t iana, uint32_t type,
                                  std::string_view what)
{
    if (dgram.empty())
    {
        ADD_FAILURE() << changed(std::string(what) +
                                 ": no datagram was received");
        return std::nullopt;
    }
    Frame f;
    try
    {
        f = parseFrame(dgram);
    }
    catch (const std::exception& e)
    {
        ADD_FAILURE() << changed(std::string(what) +
                                 ": container does not "
                                 "parse: " +
                                 e.what());
        return std::nullopt;
    }
    EXPECT_EQ(
        std::string_view(reinterpret_cast<const char*>(f.magic.data()), 3),
        "TEL")
        << changed("container identifier is not 'TEL'");
    EXPECT_EQ(f.version, kContainerVersion)
        << changed("container version byte");
    EXPECT_EQ(f.payloads.size(), 1u)
        << changed(std::string(what) + ": payload count per datagram");
    if (f.payloads.size() != 1)
    {
        return std::nullopt;
    }
    EXPECT_EQ(f.payloads[0].iana, iana)
        << changed(std::string(what) + ": payload IANA id");
    EXPECT_EQ(f.payloads[0].type, type)
        << changed(std::string(what) + ": payload type id");
    return f.payloads[0];
}

void expectUrn(const Buf& b, std::optional<size_t> pos, std::string_view what)
{
    ASSERT_TRUE(pos.has_value()) << changed(std::string(what) + ": DeviceURN "
                                                                "absent");
    b.need(*pos, golden::kUrnSize);
    EXPECT_EQ(b.at<uint32_t>(*pos + golden::kUrnIana), kIanaNvidia)
        << changed(std::string(what) + ": DeviceURN iana_id position");
    EXPECT_EQ(b.at<uint32_t>(*pos + golden::kUrnSchema),
              golden::urnSchemaField(Producer::kSchemaId))
        << changed(std::string(what) +
                   ": DeviceURN schema_id position or UUIDv8 version bits");
    EXPECT_EQ(b.at<uint64_t>(*pos + golden::kUrnDevice),
              golden::urnDeviceField(Producer::kDeviceId))
        << changed(std::string(what) +
                   ": DeviceURN device_id position or UUIDv8 variant bits");
    // The same two markers read as UUID bytes, independent of the packing
    // above: version 8 in the high nibble of byte 6, variant 10b on top of
    // byte 8.
    EXPECT_EQ(b.at<uint8_t>(*pos + golden::kUrnVersionByte) >> 4, 0x8)
        << changed(std::string(what) + ": UUIDv8 version nibble byte");
    EXPECT_EQ(b.at<uint8_t>(*pos + golden::kUrnVariantByte) >> 6, 0x2)
        << changed(std::string(what) + ": UUIDv8 variant bits byte");
}

// ---------------------------------------------------------------------------
// SHA-256 helpers for the fingerprint tests.
// ---------------------------------------------------------------------------

std::string sha256Hex(std::string_view data)
{
    std::array<unsigned char, EVP_MAX_MD_SIZE> md{};
    unsigned int len = 0;
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (ctx == nullptr || EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) != 1 ||
        EVP_DigestUpdate(ctx, data.data(), data.size()) != 1 ||
        EVP_DigestFinal_ex(ctx, md.data(), &len) != 1)
    {
        EVP_MD_CTX_free(ctx);
        throw std::runtime_error("sha256");
    }
    EVP_MD_CTX_free(ctx);
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    for (unsigned int i = 0; i < len; ++i)
    {
        out += hex[md[i] >> 4];
        out += hex[md[i] & 0xF];
    }
    return out;
}

std::optional<std::string> readFile(const std::string& path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        return std::nullopt;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::string envOr(const char* name, const char* fallback)
{
    const char* v = std::getenv(name);
    return v != nullptr && *v != '\0' ? std::string(v) : std::string(fallback);
}

// Comments and whitespace removed: the declarations only.
std::string normalize(std::string_view src)
{
    std::string out;
    out.reserve(src.size());
    for (size_t i = 0; i < src.size();)
    {
        if (src[i] == '/' && i + 1 < src.size() && src[i + 1] == '/')
        {
            while (i < src.size() && src[i] != '\n')
            {
                ++i;
            }
        }
        else if (src[i] == '/' && i + 1 < src.size() && src[i + 1] == '*')
        {
            const auto end = src.find("*/", i + 2);
            i = end == std::string_view::npos ? src.size() : end + 2;
        }
        else
        {
            if (!std::isspace(static_cast<unsigned char>(src[i])))
            {
                out += src[i];
            }
            ++i;
        }
    }
    return out;
}

// From the first occurrence of `marker`, the declaration up to the ';' that
// closes it (brace-balanced), or a MISSING line.
std::string declaration(const std::string& text, std::string_view marker)
{
    const auto start = text.find(marker);
    if (start == std::string::npos)
    {
        return "MISSING:" + std::string(marker) + "\n";
    }
    int depth = 0;
    for (size_t i = start; i < text.size(); ++i)
    {
        if (text[i] == '{')
        {
            ++depth;
        }
        else if (text[i] == '}')
        {
            --depth;
        }
        else if (text[i] == ';' && depth == 0)
        {
            return text.substr(start, i + 1 - start) + "\n";
        }
    }
    return "UNTERMINATED:" + std::string(marker) + "\n";
}

// The wire-facing declarations of the installed API headers.
std::string apiExtract(const std::string& api, const std::string& common)
{
    const std::string a = normalize(api);
    const std::string c = normalize(common);
    std::string out;
    for (const auto* m : {
             "enumclassPLDMSensorUnits:uint16_t{",
             "enumclassGPUMgmtUnits",
             "usingSensorUnit=",
             "structDeviceDetail{",
             "structRedfishSensorMetadata{",
             "structSensorInfo{",
             "usingSystemUUID=",
             "enumclassKnobType:uint16_t{",
             "structDeviceLocator{",
             "enumclassActuationStatus:uint8_t{",
             "usingPrecision=std::variant<",
             "enumclassPrecision{",
             "virtualReading*AcquireReading(",
             "virtualvoidAddValue(int32_tsensor_id",
             "structSchemaSensor{",
             "structDeviceIdentity{",
         })
    {
        out += declaration(a, m);
    }
    out += declaration(c, "structnst_window_reading{");
    return out;
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

TEST(NstWireSchema, ContainerAndPayloadHeaders)
{
    Producer p;
    p.addSensor(1, ::nst::PLDMSensorUnits::DegreesC);
    auto* r = p.device().AcquireReading(1, ::nst::Nst::Precision::FLOAT32,
                                        IntervalMs{0});
    ASSERT_NE(r, nullptr);
    r->AddValue(42.5f);

    ASSERT_TRUE(p.sendManifest({1}));
    const auto manifest = p.receive();
    ASSERT_FALSE(manifest.empty()) << changed("no manifest datagram");
    EXPECT_GE(manifest.size(), kContainerHeaderSize + kPayloadHeaderSize);
    // Header bytes in place: 'T','E','L',1, then iana/type/size little endian.
    EXPECT_EQ(manifest[0], 'T') << changed("container byte 0");
    EXPECT_EQ(manifest[1], 'E') << changed("container byte 1");
    EXPECT_EQ(manifest[2], 'L') << changed("container byte 2");
    EXPECT_EQ(manifest[3], kContainerVersion) << changed("container version");
    Buf mb{manifest.data(), manifest.size()};
    EXPECT_EQ(mb.at<uint32_t>(4), kIanaOcp)
        << changed("manifest payload header iana_id (42623) at byte 4");
    EXPECT_EQ(mb.at<uint32_t>(8), kTypeSensorManifest)
        << changed("manifest payload header type id (2) at byte 8");
    EXPECT_EQ(mb.at<uint16_t>(12),
              manifest.size() - kContainerHeaderSize - kPayloadHeaderSize)
        << changed("manifest payload_size (uint16 at byte 12) does not cover "
                   "the rest of the datagram");
    const auto mp = onePayload(manifest, kIanaOcp, kTypeSensorManifest,
                               "manifest");
    ASSERT_TRUE(mp.has_value());

    EXPECT_TRUE(p.lib().Dispatch());
    const auto readings = p.receive();
    ASSERT_FALSE(readings.empty()) << changed("no readings datagram");
    Buf rb{readings.data(), readings.size()};
    EXPECT_EQ(rb.at<uint32_t>(4), kIanaOcp)
        << changed("readings payload header iana_id (42623)");
    EXPECT_EQ(rb.at<uint32_t>(8), kTypeTimeseries)
        << changed("readings payload header type id (1)");
    EXPECT_EQ(rb.at<uint16_t>(12),
              readings.size() - kContainerHeaderSize - kPayloadHeaderSize)
        << changed("readings payload_size does not cover the datagram");
    const auto rp = onePayload(readings, kIanaOcp, kTypeTimeseries, "readings");
    ASSERT_TRUE(rp.has_value());
    // The payload is a FlatBuffer whose root offset lies inside it.
    const Buf b = rp->buf();
    EXPECT_LT(b.at<uint32_t>(0), b.n) << changed("Timeseries root offset");
    p.device().ReleaseReading(r);
}

TEST(NstWireSchema, ManifestSensorLayout)
{
    Producer p;
    // The catalog's gpu rows the module registers: tavg (1,
    // float32, DegreesC), power (4, float32, Watts), energy (7, float64,
    // Joules); plus one sensor carrying the schema default id -1.
    p.addSensor(1, ::nst::PLDMSensorUnits::DegreesC);
    p.addSensor(4, ::nst::PLDMSensorUnits::Watts);
    p.addSensor(7, ::nst::PLDMSensorUnits::Joules);
    p.addSensor(-1, ::nst::PLDMSensorUnits::OEMUnit);
    ASSERT_TRUE(p.sendManifest({1, 4, 7, -1}));
    const auto mp = onePayload(p.receive(), kIanaOcp, kTypeSensorManifest,
                               "manifest");
    ASSERT_TRUE(mp.has_value());
    const Buf b = mp->buf();
    const Table manifest = root(b);
    EXPECT_EQ(manifest.slots(), 1u)
        << changed("SensorManifest has fields beyond `sensors`");
    const auto sensors = vector(manifest, golden::kManifestSensors);
    ASSERT_TRUE(sensors.has_value())
        << changed("SensorManifest.sensors is not slot 0");
    ASSERT_EQ(sensors->len, 4u) << changed("SensorManifest.sensors count");

    const struct
    {
        int32_t id;
        uint16_t unit;
    } expect[] = {{1, golden::kDegreesC},
                  {4, golden::kWatts},
                  {7, golden::kJoules},
                  {-1, golden::kOemUnit}};
    for (size_t i = 0; i < 4; ++i)
    {
        SCOPED_TRACE("sensor " + std::to_string(expect[i].id));
        const Table s = sensors->tableAt(i);
        // Written slots end at device_detail (redfish_metadata absent).
        EXPECT_EQ(s.slots(), golden::kSensorDetail + 1)
            << changed("Sensor table slot count (a field was inserted, "
                       "removed or redfish_metadata is now written)");
        if (expect[i].id == -1)
        {
            EXPECT_FALSE(s.has(golden::kSensorId))
                << changed("Sensor.sensor_id default is no longer -1");
        }
        else
        {
            EXPECT_EQ(s.scalar<int32_t>(golden::kSensorId), expect[i].id)
                << changed("Sensor.sensor_id is not slot 0 int32");
        }
        expectUrn(b, s.structPos(golden::kSensorUrn), "Sensor.device_uuidv8");
        EXPECT_FALSE(s.has(golden::kSensorLabel))
            << changed("Sensor.sensor_label (slot 2) is now written");
        EXPECT_EQ(s.scalar<uint8_t>(golden::kSensorUnitType), golden::kUnitPldm)
            << changed("Sensor.unit_type (slot 3) is not PLDMUnit = 1");
        const auto unit = s.table(golden::kSensorUnit);
        ASSERT_TRUE(unit.has_value()) << changed("Sensor.unit (slot 4) absent");
        EXPECT_EQ(unit->slots(), 1u) << changed("PLDMUnit field count");
        EXPECT_EQ(unit->scalar<uint16_t>(golden::kPldmUnitValue),
                  expect[i].unit)
            << changed("PLDMUnit.unit uint16 value or PLDMSensorUnits "
                       "ordinal");
        const auto detail = s.table(golden::kSensorDetail);
        ASSERT_TRUE(detail.has_value())
            << changed("Sensor.device_detail (slot 5) absent");
        EXPECT_EQ(detail->slots(), golden::kDetailSerial + 1)
            << changed("DeviceDetail slot count");
        EXPECT_EQ(string(*detail, golden::kDetailType), "GPU")
            << changed("DeviceDetail.type is not slot 0");
        EXPECT_EQ(string(*detail, golden::kDetailId), "GPU_0")
            << changed("DeviceDetail.id is not slot 1");
        EXPECT_FALSE(detail->has(golden::kDetailManufacturer))
            << changed("DeviceDetail.manufacturer written although empty");
        EXPECT_EQ(string(*detail, golden::kDetailModelName), "gpu")
            << changed("DeviceDetail.model_name is not slot 3");
        EXPECT_FALSE(detail->has(golden::kDetailModelVersion))
            << changed("DeviceDetail.model_version written although empty");
        EXPECT_EQ(string(*detail, golden::kDetailSerial), "SN0")
            << changed("DeviceDetail.serial_number is not slot 5");
        EXPECT_FALSE(detail->has(golden::kDetailHwRevision))
            << changed("DeviceDetail.hw_revision written although empty");
        EXPECT_FALSE(s.has(golden::kSensorRedfish))
            << changed("Sensor.redfish_metadata written although absent");
    }
}

// The module sends the manifest in parts of one device; a listener must
// read a part exactly as it reads the whole manifest. One part naming
// every sensor of the device carries the same payload bytes as the
// library's own whole-manifest send, and a part naming some of them
// carries those entries only.
TEST(NstWireSchema, ManifestPartEqualsTheWholeManifest)
{
    Producer p;
    p.addSensor(1, ::nst::PLDMSensorUnits::DegreesC);
    p.addSensor(4, ::nst::PLDMSensorUnits::Watts);
    p.addSensor(7, ::nst::PLDMSensorUnits::Joules);
    p.lib().DispatchManifest();
    const auto whole = onePayload(p.receive(), kIanaOcp, kTypeSensorManifest,
                                  "whole manifest");
    ASSERT_TRUE(whole.has_value());
    ASSERT_TRUE(p.sendManifest({1, 4, 7}));
    const auto part = onePayload(p.receive(), kIanaOcp, kTypeSensorManifest,
                                 "manifest part");
    ASSERT_TRUE(part.has_value());
    EXPECT_EQ(part->bytes, whole->bytes)
        << changed("a per-device manifest part differs from the whole "
                   "manifest of the same sensors");

    ASSERT_TRUE(p.sendManifest({4, 7}));
    const auto some = onePayload(p.receive(), kIanaOcp, kTypeSensorManifest,
                                 "manifest part of two sensors");
    ASSERT_TRUE(some.has_value());
    const Buf b = some->buf();
    const auto sensors = vector(root(b), golden::kManifestSensors);
    ASSERT_TRUE(sensors.has_value())
        << changed("SensorManifest.sensors is not slot 0");
    ASSERT_EQ(sensors->len, 2u) << changed("manifest part entry count");
    EXPECT_EQ(sensors->tableAt(0).scalar<int32_t>(golden::kSensorId), 4)
        << changed("manifest part entry order");
    EXPECT_EQ(sensors->tableAt(1).scalar<int32_t>(golden::kSensorId), 7)
        << changed("manifest part entry order");
    // Nothing else follows: one part, one datagram at this size.
    EXPECT_TRUE(p.receive(kNoFurtherDatagramWait).empty());
}

// One reading per precision; the union tag and the value's width and
// position per member.
TEST(NstWireSchema, ReadingsInstanceLayout)
{
    Producer p;
    using P = ::nst::Nst::Precision;
    struct Row
    {
        int32_t id;
        P precision;
        uint8_t tag;
    };
    std::vector<Row> rows = {
        {1, P::INT16, golden::kInt16},     {2, P::UINT16, golden::kUint16},
        {3, P::INT32, golden::kInt32},     {4, P::UINT32, golden::kUint32},
        {7, P::FLOAT32, golden::kFloat32}, {8, P::FLOAT64, golden::kFloat64},
        {9, P::BYTE, golden::kByte},       {10, P::BOOL, golden::kBool},
    };
    const auto i64 = precisionInt64(0);
    const auto u64 = precisionUint64(0);
    EXPECT_TRUE(i64.has_value())
        << changed("the library has no INT64 precision");
    EXPECT_TRUE(u64.has_value())
        << changed("the library has no UINT64 precision");
    if (i64)
    {
        rows.push_back({5, *i64, golden::kInt64});
    }
    if (u64)
    {
        rows.push_back({6, *u64, golden::kUint64});
    }

    std::vector<::nst::Reading*> readings;
    for (const auto& row : rows)
    {
        auto* r = p.device().AcquireReading(row.id, row.precision,
                                            IntervalMs{0});
        ASSERT_NE(r, nullptr);
        readings.push_back(r);
        bool added = true;
        switch (row.id)
        {
            case 1:
                r->AddValue(int16_t{-1234});
                break;
            case 2:
                r->AddValue(uint16_t{65000});
                break;
            case 3:
                r->AddValue(int32_t{-123456789});
                break;
            case 4:
                r->AddValue(uint32_t{4000000000u});
                break;
            case 5:
                added = addTyped(*r, int64_t{-(int64_t{1} << 40)});
                break;
            case 6:
                added = addTyped(*r, uint64_t{uint64_t{1} << 63});
                break;
            case 7:
                r->AddValue(42.5f);
                break;
            case 8:
                r->AddValue(123456.789);
                break;
            case 9:
                r->AddValue(uint8_t{200});
                break;
            case 10:
                r->AddValue(true);
                break;
        }
        EXPECT_TRUE(added) << changed("Reading::Precision cannot carry a "
                                      "64-bit value");
    }
    const uint64_t before = nowMs();
    EXPECT_TRUE(p.lib().Dispatch());
    const auto rp = onePayload(p.receive(), kIanaOcp, kTypeTimeseries,
                               "readings");
    ASSERT_TRUE(rp.has_value());
    const Buf b = rp->buf();
    const Table ts = root(b);
    expectUrn(b, ts.structPos(golden::kTsUrn), "Timeseries.device_uuidv8");
    EXPECT_FALSE(ts.has(golden::kTsSnapshots))
        << changed("Timeseries.snapshots written without a snapshot");
    const auto vec = vector(ts, golden::kTsReadings);
    ASSERT_TRUE(vec.has_value()) << changed("Timeseries.readings not slot 1");
    ASSERT_EQ(vec->len, rows.size()) << changed("Timeseries.readings count");

    for (size_t i = 0; i < rows.size(); ++i)
    {
        // The library emits readings in acquisition order.
        const Row& row = rows[i];
        SCOPED_TRACE("sensor " + std::to_string(row.id));
        const Table rd = vec->tableAt(i);
        EXPECT_EQ(rd.scalar<int32_t>(golden::kReadingId), row.id)
            << changed("Reading.sensor_id is not slot 0 int32");
        EXPECT_FALSE(rd.has(golden::kReadingWindowType))
            << changed("Reading.window_type written without windows");
        EXPECT_FALSE(rd.has(golden::kReadingWindow))
            << changed("Reading.window written without windows");
        EXPECT_EQ(rd.scalar<uint8_t>(golden::kReadingInstanceType), row.tag)
            << changed("InstanceReadings union tag for this precision");
        const auto arr = rd.table(golden::kReadingInstance);
        ASSERT_TRUE(arr.has_value()) << changed("Reading.instance absent");
        const auto items = vector(*arr, golden::kArrayItems);
        ASSERT_TRUE(items.has_value())
            << changed("InstanceReadingsArray.items not slot 0");
        ASSERT_EQ(items->len, 1u) << changed("one InstanceReadings expected");
        const Table ir = items->tableAt(0);
        const auto start = ir.scalar<uint64_t>(golden::kIrStart);
        ASSERT_TRUE(start.has_value())
            << changed("InstanceReadings.start_ms absent");
        EXPECT_EQ(*start & 0xFFFF, 0u)
            << changed("start_ms is not aligned to 65536 ms");
        EXPECT_LE(*start, before) << changed("start_ms after the dispatch");
        EXPECT_GE(*start + 0x10000, before - 1000)
            << changed("start_ms more than one window before the dispatch");
        EXPECT_FALSE(ir.has(golden::kIrInterval))
            << changed("interval_ms written although 0 (default changed)");
        const auto offsets = vector(ir, golden::kIrOffsets);
        ASSERT_TRUE(offsets.has_value())
            << changed("InstanceReadings.time_offsets not slot 2");
        EXPECT_EQ(offsets->len, 1u) << changed("time_offsets count");
        const auto values = vector(ir, golden::kIrValues);
        ASSERT_TRUE(values.has_value())
            << changed("InstanceReadings.values not slot 3");
        ASSERT_EQ(values->len, 1u) << changed("values count");
        // Width: the vector's byte extent is checked through the value read.
        switch (row.id)
        {
            case 1:
                EXPECT_EQ(values->elem<int16_t>(0), -1234)
                    << changed("int16 value");
                break;
            case 2:
                EXPECT_EQ(values->elem<uint16_t>(0), 65000)
                    << changed("uint16 value");
                break;
            case 3:
                EXPECT_EQ(values->elem<int32_t>(0), -123456789)
                    << changed("int32 value");
                break;
            case 4:
                EXPECT_EQ(values->elem<uint32_t>(0), 4000000000u)
                    << changed("uint32 value");
                break;
            case 5:
                EXPECT_EQ(values->elem<int64_t>(0), -(int64_t{1} << 40))
                    << changed("int64 value");
                break;
            case 6:
                EXPECT_EQ(values->elem<uint64_t>(0), uint64_t{1} << 63)
                    << changed("uint64 value");
                break;
            case 7:
                EXPECT_EQ(values->elem<float>(0), 42.5f)
                    << changed("float32 value (decoded as 4-byte float)");
                break;
            case 8:
                EXPECT_EQ(values->elem<double>(0), 123456.789)
                    << changed("float64 value (decoded as 8-byte double)");
                break;
            case 9:
                EXPECT_EQ(values->elem<uint8_t>(0), 200)
                    << changed("byte value");
                break;
            case 10:
                EXPECT_EQ(values->elem<uint8_t>(0), 1) << changed("bool value");
                break;
        }
    }
    for (auto* r : readings)
    {
        p.device().ReleaseReading(r);
    }
}

// A uniform-interval reading (interval_ms present, 2 bytes wide) and window
// readings for float32 and float64.
TEST(NstWireSchema, IntervalAndWindowLayout)
{
    Producer p;
    auto* f32 = p.device().AcquireReading(7, ::nst::Nst::Precision::FLOAT32,
                                          IntervalMs{100});
    auto* f64 = p.device().AcquireReading(8, ::nst::Nst::Precision::FLOAT64,
                                          IntervalMs{0});
    ASSERT_NE(f32, nullptr);
    ASSERT_NE(f64, nullptr);
    f32->AddValue(1.5f);
    f32->AddValue(2.5f);
    ::nst::WindowReading w{};
    w.start_ms = 1000;
    w.end_ms = 2000;
    w.nsamples = 2;
    w.min = 1.5;
    w.max = 2.5;
    w.average = 2.0;
    f32->AddWindowReading(w);
    f64->AddValue(10.25);
    w.min = -1.0e9;
    w.max = 1.0e9;
    w.average = 0.5;
    f64->AddWindowReading(w);

    EXPECT_TRUE(p.lib().Dispatch());
    const auto rp = onePayload(p.receive(), kIanaOcp, kTypeTimeseries,
                               "readings");
    ASSERT_TRUE(rp.has_value());
    const Buf b = rp->buf();
    const auto vec = vector(root(b), golden::kTsReadings);
    ASSERT_TRUE(vec.has_value());
    ASSERT_EQ(vec->len, 2u);

    // float32: interval 100, two values, one float32 window
    {
        const Table rd = vec->tableAt(0);
        EXPECT_EQ(rd.scalar<int32_t>(golden::kReadingId), 7);
        EXPECT_EQ(rd.scalar<uint8_t>(golden::kReadingWindowType),
                  golden::kWindowFloat32)
            << changed("WindowReadings union tag for float32");
        EXPECT_EQ(rd.scalar<uint8_t>(golden::kReadingInstanceType),
                  golden::kFloat32)
            << changed("InstanceReadings union tag for float32");
        const auto arr = rd.table(golden::kReadingInstance);
        ASSERT_TRUE(arr.has_value());
        const auto items = vector(*arr, golden::kArrayItems);
        ASSERT_TRUE(items.has_value());
        ASSERT_EQ(items->len, 1u);
        const Table ir = items->tableAt(0);
        EXPECT_EQ(ir.scalar<uint16_t>(golden::kIrInterval), 100)
            << changed("InstanceReadings.interval_ms not slot 1 or not the "
                       "value passed to AcquireReading");
        EXPECT_LE(fieldGap(ir, golden::kIrInterval), golden::kIrIntervalMaxGap)
            << changed("interval_ms occupies more than 2 bytes inside "
                       "InstanceReadings (width is no longer uint16)");
        EXPECT_FALSE(ir.has(golden::kIrOffsets))
            << changed("time_offsets written with a nonzero interval");
        const auto values = vector(ir, golden::kIrValues);
        ASSERT_TRUE(values.has_value());
        ASSERT_EQ(values->len, 2u);
        EXPECT_EQ(values->elem<float>(0), 1.5f);
        EXPECT_EQ(values->elem<float>(1), 2.5f);
        const auto start = ir.scalar<uint64_t>(golden::kIrStart);
        ASSERT_TRUE(start.has_value());
        EXPECT_NE(*start, 0u) << changed("start_ms not stamped with interval");

        const auto warr = rd.table(golden::kReadingWindow);
        ASSERT_TRUE(warr.has_value()) << changed("Reading.window absent");
        const auto witems = vector(*warr, golden::kArrayItems);
        ASSERT_TRUE(witems.has_value());
        ASSERT_EQ(witems->len, 1u);
        const Table wr = witems->tableAt(0);
        EXPECT_EQ(wr.scalar<uint64_t>(golden::kWrStart), 1000u)
            << changed("WindowReading.start_ms slot 0 uint64");
        EXPECT_EQ(wr.scalar<uint64_t>(golden::kWrEnd), 2000u)
            << changed("WindowReading.end_ms slot 1 uint64");
        EXPECT_EQ(wr.scalar<uint16_t>(golden::kWrSamples), 2)
            << changed("WindowReading.nsamples slot 2 uint16");
        EXPECT_EQ(wr.scalar<float>(golden::kWrMin), 1.5f)
            << changed("WindowReadingFloat32.min slot 3 float32");
        EXPECT_EQ(wr.scalar<float>(golden::kWrMax), 2.5f)
            << changed("WindowReadingFloat32.max slot 4 float32");
        EXPECT_EQ(wr.scalar<double>(golden::kWrAverage), 2.0)
            << changed("WindowReading.average slot 5 float64");
    }
    // float64: per-value timestamps, one float64 window
    {
        const Table rd = vec->tableAt(1);
        EXPECT_EQ(rd.scalar<int32_t>(golden::kReadingId), 8);
        EXPECT_EQ(rd.scalar<uint8_t>(golden::kReadingWindowType),
                  golden::kWindowFloat64)
            << changed("WindowReadings union tag for float64");
        const auto warr = rd.table(golden::kReadingWindow);
        ASSERT_TRUE(warr.has_value());
        const auto witems = vector(*warr, golden::kArrayItems);
        ASSERT_TRUE(witems.has_value());
        ASSERT_EQ(witems->len, 1u);
        const Table wr = witems->tableAt(0);
        EXPECT_EQ(wr.scalar<double>(golden::kWrMin), -1.0e9)
            << changed("WindowReadingFloat64.min slot 3 float64");
        EXPECT_EQ(wr.scalar<double>(golden::kWrMax), 1.0e9)
            << changed("WindowReadingFloat64.max slot 4 float64");
        EXPECT_EQ(wr.scalar<double>(golden::kWrAverage), 0.5);
    }
    p.device().ReleaseReading(f32);
    p.device().ReleaseReading(f64);
}

TEST(NstWireSchema, SnapshotLayout)
{
    Producer p;
    auto* snap = p.device().AcquireSnapshot();
    ASSERT_NE(snap, nullptr);
    const uint64_t before = nowMs();
    snap->AddValue(1, 42.5f);
    snap->AddValue(4, int32_t{7});
    EXPECT_TRUE(p.lib().Dispatch());
    const auto rp = onePayload(p.receive(), kIanaOcp, kTypeTimeseries,
                               "snapshot");
    ASSERT_TRUE(rp.has_value());
    const Buf b = rp->buf();
    const Table ts = root(b);
    // The pin writes an empty readings vector (and omits an empty snapshots
    // vector, see ReadingsInstanceLayout).
    const auto rvec = vector(ts, golden::kTsReadings);
    ASSERT_TRUE(rvec.has_value())
        << changed("Timeseries.readings omitted when only a snapshot is sent");
    EXPECT_EQ(rvec->len, 0u) << changed("Timeseries.readings not empty");
    const auto snaps = vector(ts, golden::kTsSnapshots);
    ASSERT_TRUE(snaps.has_value()) << changed("Timeseries.snapshots not "
                                              "slot 2");
    ASSERT_EQ(snaps->len, 1u);
    const Table s = snaps->tableAt(0);
    const auto tsms = s.scalar<uint64_t>(golden::kSnapTimestamp);
    ASSERT_TRUE(tsms.has_value()) << changed("Snapshot.timestamp_ms slot 0");
    EXPECT_GE(*tsms + 60000, before) << changed("Snapshot.timestamp_ms "
                                                "is not milliseconds now");
    EXPECT_LE(*tsms, before + 60000);
    const auto rds = vector(s, golden::kSnapReadings);
    ASSERT_TRUE(rds.has_value()) << changed("Snapshot.readings slot 1");
    ASSERT_EQ(rds->len, 2u);
    // Order is the AddValue order.
    const Table r0 = rds->tableAt(0);
    EXPECT_EQ(r0.scalar<int32_t>(golden::kSrId), 1)
        << changed("SnapshotReading.sensor_id slot 0");
    EXPECT_EQ(r0.scalar<uint8_t>(golden::kSrValueType), golden::kFloat32)
        << changed("SnapshotValue union tag for float32");
    const auto v0 = r0.table(golden::kSrValue);
    ASSERT_TRUE(v0.has_value());
    EXPECT_EQ(v0->scalar<float>(golden::kSvValue), 42.5f)
        << changed("SnapshotValueFloat32.value");
    const Table r1 = rds->tableAt(1);
    EXPECT_EQ(r1.scalar<int32_t>(golden::kSrId), 4);
    EXPECT_EQ(r1.scalar<uint8_t>(golden::kSrValueType), golden::kInt32)
        << changed("SnapshotValue union tag for int32");
    const auto v1 = r1.table(golden::kSrValue);
    ASSERT_TRUE(v1.has_value());
    EXPECT_EQ(v1->scalar<int32_t>(golden::kSvValue), 7)
        << changed("SnapshotValueInt32.value");
    p.device().ReleaseSnapshot(snap);
}

// With SYSTEM_UUID set the library wraps the Timeseries in an
// AggregateSystemReadings payload (5703/3); the module does not set it today,
// the layout is guarded for the day it does.
TEST(NstWireSchema, AggregateLayout)
{
    Producer p;
    ::nst::SystemUUID uuid{};
    for (size_t i = 0; i < uuid.size(); ++i)
    {
        uuid[i] = static_cast<uint8_t>(0xA0 + i);
    }
    p.lib().SetConfig(::nst::ConfigKey::SYSTEM_UUID,
                      std::optional<::nst::SystemUUID>(uuid));
    auto* r = p.device().AcquireReading(1, ::nst::Nst::Precision::FLOAT32,
                                        IntervalMs{0});
    ASSERT_NE(r, nullptr);
    r->AddValue(42.5f);
    EXPECT_TRUE(p.lib().Dispatch());
    const auto ap = onePayload(p.receive(), kIanaNvidia,
                               kTypeAggregateTimeseries, "aggregate");
    ASSERT_TRUE(ap.has_value());
    const Buf b = ap->buf();
    const Table agg = root(b);
    const auto sysId = vector(agg, golden::kAggSystemId);
    ASSERT_TRUE(sysId.has_value())
        << changed("AggregateSystemReadings.system_id slot 0");
    ASSERT_EQ(sysId->len, 16u) << changed("system_id length");
    for (size_t i = 0; i < 16; ++i)
    {
        EXPECT_EQ(sysId->elem<uint8_t>(i), uuid[i]) << changed("system_id "
                                                               "bytes");
    }
    const auto entries = vector(agg, golden::kAggReadings);
    ASSERT_TRUE(entries.has_value())
        << changed("AggregateSystemReadings.aggregate_readings slot 1");
    ASSERT_EQ(entries->len, 1u);
    const Table ar = entries->tableAt(0);
    EXPECT_EQ(ar.scalar<uint8_t>(golden::kArValueType), golden::kArTimeseries)
        << changed("AggregateReadingValue tag for Timeseries (2)");
    const auto ts = ar.table(golden::kArValue);
    ASSERT_TRUE(ts.has_value());
    expectUrn(b, ts->structPos(golden::kTsUrn),
              "Timeseries.device_uuidv8 inside the aggregate");
    p.device().ReleaseReading(r);
}

// API enumerators the module relies on or puts on the wire.
TEST(NstWireSchema, PrecisionAndUnitEnums)
{
    using P = ::nst::Nst::Precision;
    EXPECT_EQ(static_cast<int>(P::COUNT), golden::kPrecisionCount)
        << changed("Nst::Precision member count (the InstanceReadings "
                   "union gained or lost members)");
    EXPECT_EQ(static_cast<int>(P::INT16), 0) << changed("Precision::INT16");
    EXPECT_EQ(static_cast<int>(P::UINT16), 1) << changed("Precision::UINT16");
    EXPECT_EQ(static_cast<int>(P::INT32), 2) << changed("Precision::INT32");
    EXPECT_EQ(static_cast<int>(P::UINT32), 3) << changed("Precision::UINT32");
    EXPECT_EQ(static_cast<int>(P::FLOAT32), 4) << changed("Precision::FLOAT32");
    EXPECT_EQ(static_cast<int>(P::FLOAT64), 5) << changed("Precision::FLOAT64");
    EXPECT_EQ(static_cast<int>(P::BYTE), 6) << changed("Precision::BYTE");
    EXPECT_EQ(static_cast<int>(P::BOOL), 7) << changed("Precision::BOOL");
    const auto i64 = precisionInt64(0);
    const auto u64 = precisionUint64(0);
    ASSERT_TRUE(i64.has_value()) << changed("Precision::INT64 missing");
    ASSERT_TRUE(u64.has_value()) << changed("Precision::UINT64 missing");
    EXPECT_EQ(static_cast<int>(*i64), 8) << changed("Precision::INT64");
    EXPECT_EQ(static_cast<int>(*u64), 9) << changed("Precision::UINT64");

    EXPECT_EQ(sizeof(IntervalMs), 2u)
        << changed("AcquireReading interval_ms is not 16 bits wide");

    using U = ::nst::PLDMSensorUnits;
    EXPECT_EQ(static_cast<uint16_t>(U::DegreesC), golden::kDegreesC)
        << changed("PLDMSensorUnits::DegreesC");
    EXPECT_EQ(static_cast<uint16_t>(U::Watts), golden::kWatts)
        << changed("PLDMSensorUnits::Watts");
    EXPECT_EQ(static_cast<uint16_t>(U::Joules), golden::kJoules)
        << changed("PLDMSensorUnits::Joules");
    EXPECT_EQ(static_cast<uint16_t>(U::OEMUnit), golden::kOemUnit)
        << changed("PLDMSensorUnits::OEMUnit");
    EXPECT_EQ(static_cast<uint16_t>(U::SquareMeters), 86)
        << changed("PLDMSensorUnits last DSP0248 enumerator");
    EXPECT_EQ(sizeof(std::underlying_type_t<U>), 2u)
        << changed("PLDMSensorUnits width");

    EXPECT_EQ(static_cast<uint16_t>(::nst::KnobType::CPU_POWER), 1)
        << changed("KnobType::CPU_POWER");
    EXPECT_EQ(static_cast<uint16_t>(::nst::KnobType::GPU_POWER), 2)
        << changed("KnobType::GPU_POWER");
    using S = ::nst::ActuationStatus;
    EXPECT_EQ(static_cast<int>(S::OK), 0) << changed("ActuationStatus::OK");
    EXPECT_EQ(static_cast<int>(S::FAILED), 1)
        << changed("ActuationStatus::FAILED");
    EXPECT_EQ(static_cast<int>(S::INVALID_VALUE), 2)
        << changed("ActuationStatus::INVALID_VALUE");
    EXPECT_EQ(static_cast<int>(S::UNSUPPORTED), 6)
        << changed("ActuationStatus::UNSUPPORTED");
    EXPECT_EQ(static_cast<int>(S::INVALID_KNOB), 7)
        << changed("ActuationStatus::INVALID_KNOB");
}

// SHA-256 of the wire-facing declarations of the installed nst_api.h and
// nst_common.h (comments and whitespace removed). Prints the value it
// computed so a re-baseline is a copy of the printed line.
TEST(NstWireSchema, ApiHeaderFingerprint)
{
    const std::string dir = envOr("NST_INCLUDEDIR", "/usr/local/include");
    const auto api = readFile(dir + "/nst_api.h");
    const auto common = readFile(dir + "/nst_common.h");
    ASSERT_TRUE(api.has_value())
        << "nst_api.h not found under " << dir << " (set NST_INCLUDEDIR)";
    ASSERT_TRUE(common.has_value()) << "nst_common.h not found under " << dir;
    const std::string extract = apiExtract(*api, *common);
    const std::string fp = sha256Hex(extract);
    std::cout << "nst api fingerprint " << fp << " (expects "
              << golden::kApiFingerprint << "; installed libnst "
              << installedLibraryVersion() << ")\n";
    const char* dump = std::getenv("NST_WIRE_DUMP");
    if (dump != nullptr && *dump != '\0')
    {
        std::ofstream(dump) << extract;
    }
    EXPECT_EQ(extract.find("MISSING:"), std::string::npos)
        << changed("a wire-facing declaration left the API header: " +
                   extract.substr(extract.find("MISSING:"), 60));
    EXPECT_EQ(fp, golden::kApiFingerprint)
        << changed("installed nst_api.h/nst_common.h wire-facing "
                   "declarations differ from the recorded fingerprint");
}

// The vendored copies of libnst's schema-database format files must be the
// pin's, and PROVENANCE.md must name the pin.
TEST(NstWireSchema, VendoredSchemaDbFilesMatchPin)
{
    const std::string dir = envOr("NST_VENDORED_DIR",
                                  "catalogue/tools/libzapp");
    const auto fbs = readFile(dir + "/schema_db.fbs");
    const auto json = readFile(dir + "/zapp-manifest.schema.json");
    const auto prov = readFile(dir + "/PROVENANCE.md");
    ASSERT_TRUE(fbs.has_value()) << "schema_db.fbs not under " << dir;
    ASSERT_TRUE(json.has_value())
        << "zapp-manifest.schema.json not under " << dir;
    ASSERT_TRUE(prov.has_value()) << "PROVENANCE.md not under " << dir;
    EXPECT_EQ(sha256Hex(*fbs), golden::kSchemaDbFbsSha)
        << changed("vendored schema_db.fbs is not the pin's copy");
    EXPECT_EQ(sha256Hex(*json), golden::kManifestJsonSchemaSha)
        << changed("vendored zapp-manifest.schema.json is not the pin's "
                   "copy");
    EXPECT_NE(prov->find(kVendoredPin), std::string::npos) << changed(
        "PROVENANCE.md does not name the pin " + std::string(kVendoredPin));
}

// The pinned library accepts the schema database this build generated and
// resolves the catalog rows the module registers, with the unit namespace
// `pldm.*` mapped to PLDMSensorUnits.
TEST(NstWireSchema, SchemaDatabaseAccepted)
{
    const char* path = std::getenv("NST_CATALOGUE");
    ASSERT_NE(path, nullptr) << "NST_CATALOGUE not set";
    std::shared_ptr<const ::nst::SchemaDatabase> db;
    try
    {
        db = ::nst::SchemaDatabase::Load(path);
    }
    catch (const std::exception& e)
    {
        FAIL() << changed(std::string("the library refuses the generated "
                                      "schema database: ") +
                          e.what());
    }
    ASSERT_NE(db, nullptr);
    const struct
    {
        const char* name;
        int32_t id;
        ::nst::Nst::Precision precision;
        ::nst::PLDMSensorUnits unit;
    } rows[] = {
        {"tavg", 1, ::nst::Nst::Precision::FLOAT32,
         ::nst::PLDMSensorUnits::DegreesC},
        {"power", 4, ::nst::Nst::Precision::FLOAT32,
         ::nst::PLDMSensorUnits::Watts},
        {"energy", 7, ::nst::Nst::Precision::FLOAT64,
         ::nst::PLDMSensorUnits::Joules},
    };
    for (const auto& row : rows)
    {
        SCOPED_TRACE(row.name);
        const auto s = db->FindSensor(kIanaNvidia, Producer::kSchemaId, "",
                                      row.name);
        ASSERT_TRUE(s.has_value())
            << changed("FindSensor does not resolve a catalogue gpu row");
        EXPECT_EQ(s->sensor_id, row.id) << changed("sensor id from the DB");
        EXPECT_EQ(s->precision, row.precision)
            << changed("precision from the DB type string");
        const auto* pldm = std::get_if<::nst::PLDMSensorUnits>(&s->unit);
        ASSERT_NE(pldm, nullptr) << changed("pldm.* unit not a PLDM unit");
        EXPECT_EQ(*pldm, row.unit) << changed("pldm.* unit value");
    }
    Producer p;
    p.lib().SetSchemaDatabase(db);
    const auto viaDevice = p.device().FindSensor("", "power");
    ASSERT_TRUE(viaDevice.has_value())
        << changed("Device::FindSensor over the set database");
    EXPECT_EQ(viaDevice->sensor_id, 4);
    EXPECT_FALSE(p.lib().GetSensorManifestJson().empty())
        << changed("GetSensorManifestJson empty for a registered device");
}

} // namespace
