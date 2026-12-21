// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
#pragma once

#include <tal.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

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
/** The catalog row with this schema id and offset, or nullptr. */
const tal::nst::DefinitionRow* row(uint32_t schemaId, size_t idOffset) noexcept;
/** The unit entry of this D-Bus property (tal::nst::dbus_units), or nullptr
 *  when the property is in the unit of its catalog row. */
const tal::nst::DbusUnit* dbusUnit(std::string_view interface,
                                   std::string_view property) noexcept;
/** tal::nst::catalogue_revision of the build this module came from. */
const char* revision() noexcept;
} // namespace tal::nst_catalogue
