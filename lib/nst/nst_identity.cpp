// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.

#include "nst_identity.hpp"

#include <openssl/evp.h>

#include <array>
#include <cstdio>
#include <stdexcept>

namespace nst_identity
{

uint64_t deviceIdFromUuid(std::string_view uuid)
{
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int len = 0;
    if (EVP_Digest(uuid.data(), uuid.size(), digest.data(), &len, EVP_sha256(),
                   nullptr) != 1 ||
        len < 8)
    {
        throw std::runtime_error("nst identity: SHA-256 failed");
    }
    uint64_t v = 0;
    for (size_t i = len - 8; i < len; ++i)
    {
        v = (v << 8) | digest[i];
    }
    return v & deviceIdMask;
}

std::string deviceIdHex(uint64_t deviceId)
{
    char buf[2 + 16 + 1];
    std::snprintf(buf, sizeof(buf), "0x%016llx",
                  static_cast<unsigned long long>(deviceId));
    return buf;
}

std::optional<uint64_t> DeviceIdRegistry::claim(std::string_view uuid)
{
    const uint64_t id = deviceIdFromUuid(uuid);
    auto [it, inserted] = byId_.try_emplace(id, std::string{uuid});
    if (!inserted && it->second != uuid)
    {
        return std::nullopt;
    }
    return id;
}

std::optional<std::string> DeviceIdRegistry::uuidOf(uint64_t deviceId) const
{
    auto it = byId_.find(deviceId);
    if (it == byId_.end())
    {
        return std::nullopt;
    }
    return it->second;
}

} // namespace nst_identity
