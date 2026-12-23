/* Copyright (c) 2026 the amdgpu-wddm fork of dxil-spirv
// Copyright (c) 2026 D-Ogi
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * The cooperative matrix helpers of dxil_ags.cpp that a second translator needs: the Linear Algebra
 * opcodes of shader model 6.10 (dxil_linalg.cpp) emit the same SPIR-V plumbing as the AGS WMMA
 * opcodes.
 *
 * Contract:
 * - The helpers stay where they are. Only the keyword static leaves them, and their names and
 *   signatures do not change, because every line moved inside an upstream file is a conflict on each
 *   forksync and upstream keeps working in that file (pull request 362 alone is +483/-2 in it).
 * - What is keyed by an AGS immediate stays private to dxil_ags.cpp. build_coopmat_type() and
 *   convert_matrix_use() read AGS modifier bits, so they are not here; the Linear Algebra translator
 *   builds its matrix types from the DXIL target type instead.
 * - make_fp8_type() answers the element type of an FP8 matrix from options.wmma_fp8, which the API
 *   sets from dxil_spv_option_float8_support: a statement about the device, not about AGS. With
 *   native FP8 the type is Float8E4M3 of SPV_EXT_float8. Without it, a load or a store works on
 *   8-bit integers (the bits as they lie in memory) and arithmetic works on 16-bit floats.
 * - emit_coopmat_saturate_fp8() and emit_coopmat_broken_saturation_fixup() call the helper functions
 *   of the SPIR-V module, one per matrix type, and pass the matrix through a function variable
 *   because NIR in RADV aborts on a cooperative matrix passed by value.
 * - emit_subgroup_barrier() emits a control barrier of subgroup scope with the memory semantics of a
 *   workgroup barrier, which a matrix moved through group shared memory needs.
 */

#pragma once

#include <stdint.h>
#include "opcodes/opcodes.hpp"

namespace dxil_spv
{
spv::Id make_fp8_type(Converter::Impl &impl, bool load_store);
spv::Id emit_coopmat_saturate_fp8(Converter::Impl &impl, spv::Id v, spv::Id type_id);
spv::Id emit_coopmat_broken_saturation_fixup(Converter::Impl &impl, spv::Id v, spv::Id type_id);
void emit_subgroup_barrier(Converter::Impl &impl);
} // namespace dxil_spv
