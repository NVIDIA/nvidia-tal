// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.

#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>

/**
 * NST device identity inputs (spec 1.4 section 13.1.2 DeviceURN, section
 * 13.2.9 Device Schemas; libnst 0.4.0 Nst::AddDevice(iana, schema, device)).
 *
 * libnst packs (iana_id, schema_id <= 28 bits, device_id <= 62 bits) into the
 * UUIDv8 DeviceURN itself; nsmd only supplies the compact values. nst_defs.h
 * (IANA_NVIDIA_ID) is not installed by the libnst recipe, so the constant is
 * defined here.
 *
 * Pure code (OpenSSL only): no libnst, no D-Bus; shareable with pldmd.
 */
namespace nst_identity
{

/** NVIDIA IANA Private Enterprise Number (DeviceURN namespace).
 *  api: ::nst::Nst::AddDevice iana_id uint32_t;
 *  wire: zapp.fbs Namespace.iana_id uint32 (pin 5d3df0df) */
constexpr uint32_t ianaNvidia = 5703;

/** 62-bit device_id mask: AddDevice documents a "compact 62-bit device
 *  identifier" (the two UUIDv8 variant bits are the library's).
 *  api: ::nst::Nst::AddDevice device_id uint64_t;
 *  wire: zapp.fbs DeviceURN.device_id uint64 (pin 5d3df0df) */
constexpr uint64_t deviceIdMask = (1ULL << 62) - 1;

/** 28-bit schema_id mask: AddDevice documents a "compact 28-bit schema
 *  identifier" (the four UUIDv8 version bits are the library's).
 *  api: ::nst::Nst::AddDevice schema_id uint32_t;
 *  wire: zapp.fbs Namespace.schema_id uint32 (pin 5d3df0df) */
constexpr uint32_t schemaIdMask = (1U << 28) - 1;

/**
 * Identity gate tiers (producer contract, CH06/CH07): which stable value a
 * producer may derive a device identity from, best first. The same tier and
 * value feed the telemetry DeviceURN (deviceIdFromUuid) and the actuation
 * DeviceLocator (nst_knobs::locatorUuid), so one device has one identity
 * on both channels. The tier only selects the rule: it is neither sent nor
 * part of any digest, so the enum keeps the default underlying type.
 */
enum class Tier
{
    DeviceUuid = 1, /**< device-reported UUID text (nsmd GPUs, NVSwitches) */
    FruSerial = 2,  /**< FRU/module serial text (pldmd CPU termini) */
    Composed = 3,   /**< composed from parent identity + instance */
    Synthetic = 4   /**< stable per-process synthetic value; last resort */
};

/**
 * PROVISIONAL (open O2 in NSMD_LIBZAPP_0_4_0_INTEGRATION.md): derive the
 * compact device_id from the device UUID string as it appears in nsmd
 * (canonical 8-4-4-4-12 text, lower case as given by the device table):
 *   digest = SHA-256(uuid text bytes, no terminator)
 *   device_id = (last 8 digest bytes read big-endian) & deviceIdMask
 * i.e. the low 62 bits of the digest interpreted as a big-endian integer.
 * Deterministic across reboots as long as the device UUID is stable; the
 * NST team has to confirm the hash and the text normalization.
 */
uint64_t deviceIdFromUuid(std::string_view uuid); // masked by deviceIdMask

/** Hex "0x..." rendering used in logs (matches the schema-db device_id format).
 */
std::string deviceIdHex(uint64_t deviceId);

/**
 * Per-process registry of claimed device_ids. Two different UUIDs hashing to
 * the same 62-bit value would produce two devices with one DeviceURN, so the
 * second claim is REFUSED (nullopt) and the caller must not register it.
 */
class DeviceIdRegistry
{
  public:
    /** Returns the device_id for uuid; the same uuid may be claimed again
     *  (idempotent). nullopt on collision with a different uuid. */
    std::optional<uint64_t> claim(std::string_view uuid);

    /** UUID that owns a device_id, if any. */
    std::optional<std::string> uuidOf(uint64_t deviceId) const;

    size_t size() const
    {
        return byId_.size();
    }

  private:
    std::map<uint64_t, std::string> byId_;
};

} // namespace nst_identity
