// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
#pragma once

#include <tal.hpp>

#include <cstddef>
#include <cstdint>
#include <span>

/**
 * The generated catalog (lib/gen/nst/definitions.hpp) as the module sees
 * it. The generated header declares namespace tal::nst, which inside
 * namespace tal would shadow the library's ::nst; only nst_catalogue.cpp
 * includes it, and the module reaches the tables through these functions.
 */
namespace tal::nst_catalogue
{
/** The catalog schema with this id, or nullptr. */
const tal::nst::SchemaInfo* schemaInfo(uint32_t schemaId) noexcept;
/** Number of schemas in the generated catalog. */
size_t schemaCount() noexcept;
/** Every catalog row, active or not. */
std::span<const tal::nst::DefinitionRow> rows() noexcept;
/** tal::nst::catalogue_revision of the build this module came from. */
const char* revision() noexcept;
} // namespace tal::nst_catalogue
