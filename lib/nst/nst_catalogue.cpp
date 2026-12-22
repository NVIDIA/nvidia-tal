// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
#include "nst/nst_catalogue.hpp"

#include <nst/definitions.hpp>

namespace tal::nst_catalogue
{
const tal::nst::SchemaInfo* schemaInfo(uint32_t schemaId) noexcept
{
    return ::tal::nst::schemaInfo(schemaId);
}

size_t schemaCount() noexcept
{
    return std::size(::tal::nst::schema_infos);
}

std::span<const tal::nst::DefinitionRow> rows() noexcept
{
    return ::tal::nst::rows;
}

const tal::nst::DefinitionRow* row(uint32_t schemaId, size_t idOffset) noexcept
{
    for (const auto& r : ::tal::nst::rows)
    {
        if (r.definition.schemaId == schemaId &&
            static_cast<size_t>(r.definition.idOffset) == idOffset)
        {
            return &r;
        }
    }
    return nullptr;
}

const tal::nst::DbusUnit* dbusUnit(std::string_view interface,
                                   std::string_view property) noexcept
{
    for (const auto& u : ::tal::nst::dbus_units)
    {
        if (interface == u.interface && property == u.property)
        {
            return &u;
        }
    }
    return nullptr;
}

const char* revision() noexcept
{
    return ::tal::nst::catalogue_revision;
}
} // namespace tal::nst_catalogue
