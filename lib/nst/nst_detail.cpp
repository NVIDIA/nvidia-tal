// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.

#include "nst_detail.hpp"

#include <string_view>

namespace tal::nst_detail
{

bool sendsSerial(const tal::nst::SchemaInfo& schema) noexcept
{
    if (schema.name == nullptr)
    {
        return false;
    }
    const std::string_view name(schema.name);
    return name == "cpu" || name == "processor_module";
}

::nst::DeviceDetail initialDetail(const tal::nst::SchemaInfo& schema,
                                  const std::string& identity)
{
    ::nst::DeviceDetail detail;
    detail.type = schema.type != nullptr ? schema.type : "";
    detail.id = identity;
    // api: ::nst::DeviceDetail::model_name required non-empty (the library
    // refuses an empty one); the schema name is the fallback until the
    // producer (describeDevice) supplies the device's Model.
    detail.model_name = schema.name == nullptr ||
                                std::string_view(schema.name).empty()
                            ? detail.type
                            : schema.name;
    if (detail.model_name.empty())
    {
        detail.model_name = "unknown";
    }
    return detail;
}

} // namespace tal::nst_detail
