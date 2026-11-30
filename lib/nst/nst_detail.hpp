// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.

#pragma once

#include <nst_api.h>

#include <tal.hpp>

#include <string>

/**
 * The per-schema rules of the device detail a NST device carries on the
 * wire manifest (::nst::DeviceDetail). Every device's detail comes from its
 * producer through TelemetryAggregator::describeDevice (nsmd for the GPU,
 * SMA and processor module; pldmd for the CPU); the module itself
 * reads nothing. Until a producer describes a device, the detail is the
 * fallback initialDetail builds.
 */
namespace tal::nst_detail
{

/** The initial detail of a device before any describeDevice: type =
 *  schema.type, model_name = schema.name (fallback), id = the identity
 *  value, nothing else sent (binding design section 10). */
::nst::DeviceDetail initialDetail(const tal::nst::SchemaInfo& schema,
                                  const std::string& identity);

/** Whether DeviceDetail.serial_number is sent for this schema (binding design
 *  section 10, first cut): the CPU (its Redfish match field) and the processor
 *  module; not the GPU (module serial shared by two GPUs) nor the SMA. A
 *  producer may still hand the serial over; the module drops it here. */
bool sendsSerial(const tal::nst::SchemaInfo& schema) noexcept;

} // namespace tal::nst_detail
