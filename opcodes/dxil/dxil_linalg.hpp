/* Copyright (c) 2026 the amdgpu-wddm fork of dxil-spirv
// Copyright (c) 2026 D-Ogi
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * Shader model 6.10 Linear Algebra matrix types, validation, and translation.
 */

#pragma once

#include <stdint.h>
#include <utility>
#include "opcodes/opcodes.hpp"

namespace dxil_spv
{
/* The component types a matrix may have, in the numbering of DXIL IR. D3D12 numbers its own, smaller set
 * differently, so a value never crosses between the two without a table (GATE-0B-LINALG-CONTRACT.md section 5).
 *
 * The set and the numbers are those of the reference compiler at 0d6c7463: its HLSL header
 * tools\clang\lib\Headers\hlsl\dx\linalg.h, lines 71 to 94, holds the enumeration of the values that are valid
 * for a matrix component, each one taken from dxil::ComponentType, and include\dxc\DXIL\DxilConstants.h holds
 * those numbers, with 19 to 22 marked as new for shader model 6.9 and 23 for 6.10. */
enum class LinAlgComponentType : uint32_t
{
	I16 = 2,
	U16 = 3,
	I32 = 4,
	U32 = 5,
	I64 = 6,
	U64 = 7,
	F16 = 8,
	F32 = 9,
	F64 = 10,
	I8 = 19,
	U8 = 20,
	F8_E4M3FN = 21,
	F8_E5M2 = 22,
	BFloat16 = 23
};

/* Use, scope, and layout are not renumbered: the reference header and D3D12 hold the same values. */
enum class LinAlgMatrixUse : uint32_t
{
	A = 0,
	B = 1,
	Accumulator = 2
};

enum class LinAlgMatrixScope : uint32_t
{
	Thread = 0,
	Wave = 1,
	ThreadGroup = 2
};

enum class LinAlgMatrixLayout : uint32_t
{
	RowMajor = 0,
	ColMajor = 1,
	MulOptimal = 2,
	MulOptimalTranspose = 3,
	OuterProductOptimal = 4,
	OuterProductOptimalTranspose = 5
};

/* The five fields of one matrix type. The fields stay raw, because a module can hold a value that no enumeration
 * above has, and the refusal must be able to name the value it read. */
struct LinAlgMatrixType
{
	uint32_t component = 0;
	uint32_t rows = 0;
	uint32_t cols = 0;
	uint32_t use = 0;
	uint32_t scope = 0;
};

/* The matrix types of one module, read from !dx.targetTypes, which is the authoritative record of the five
 * fields. Cached once per module inside Converter::Impl. */
class LinAlgModuleTypes
{
public:
	/* Reads !dx.targetTypes. Returns false and logs when a tuple of that metadata is not a matrix tuple or does
	 * not name the struct its fields belong to, because such a module is malformed and no later refusal would
	 * say why. A module with no such metadata is not an error here: a module that uses no matrix type has none.
	 */
	bool parse(const llvm::Module &module);

	/* The record of a type, or nullptr where no tuple of the module holds that type. The match is the type
	 * itself, never its name: the name is the record this reader checks, not the one it goes by. */
	const LinAlgMatrixType *find(const llvm::Type *type) const;

	bool empty() const
	{
		return types.empty();
	}

private:
	Vector<const llvm::Type *> keys;
	Vector<LinAlgMatrixType> types;
};

struct LinAlgLdsScratch
{
	spv::Id elem_type = 0;
	uint32_t total_elems = 0;
	bool is_workgroup_scope = false;
	spv::Id var_id = 0;
};

struct LinAlgThreadMatrixView
{
	const llvm::Value *handle_val = nullptr;
	spv::Id byte_offset_id = 0;
	spv::Id byte_stride_id = 0;
	LinAlgMatrixLayout layout = LinAlgMatrixLayout::RowMajor;
	uint32_t alignment = 128;
	bool stride_aligned4 = false;
	LinAlgMatrixType mat = {};
};

struct CFGNode;

using LinAlgPtrUseMap = UnorderedMap<const llvm::Value *, Vector<const llvm::Instruction *>>;

struct LinAlgAllocaStoreCacheEntry
{
	bool valid = false;
	Vector<const llvm::Value *> stored_values;
};

struct LinAlgFunctionViewCache
{
	const Vector<llvm::BasicBlock *> *function_bbs = nullptr;
	LinAlgPtrUseMap ptr_use_map;
	bool ptr_use_map_built = false;
	UnorderedMap<const llvm::AllocaInst *, LinAlgAllocaStoreCacheEntry> alloca_stores;
	UnorderedMap<spv::Id, const CFGNode *> spv_id_def_node;
	UnorderedMap<const CFGNode *, std::pair<size_t, size_t>> spv_node_scanned;
	UnorderedMap<const CFGNode *, UnorderedMap<const CFGNode *, bool>> dom_cache;

	void reset(const Vector<llvm::BasicBlock *> *bbs = nullptr)
	{
		function_bbs = bbs;
		ptr_use_map.clear();
		ptr_use_map_built = false;
		alloca_stores.clear();
		spv_id_def_node.clear();
		spv_node_scanned.clear();
		dom_cache.clear();
	}
};

struct LinAlgState
{
	UnorderedMap<const llvm::Module *, LinAlgModuleTypes> module_types;
	spv::Id u8_array_bda_type = 0;
	spv::Id thread_a_struct_type = 0;
	UnorderedMap<spv::Id, spv::Id> bda_array_types;
	UnorderedMap<const llvm::Value *, LinAlgThreadMatrixView> thread_matrix_views;
	Vector<LinAlgLdsScratch> lds_scratches;
	LinAlgFunctionViewCache function_view_cache;
};

/* Returns true if type is an LLVM struct named dx.types.LinAlgMatrix*. */
bool linalg_is_matrix_struct_type(const llvm::Type *type);

/* Reads the five fields out of a struct name of the form dx.types.LinAlgMatrixC<c>M<m>N<n>U<u>S<s>. Returns
 * false when the name does not have that form. The name is a second record of what the tuple holds, and the two
 * must agree. */
bool linalg_matrix_type_from_name(const char *name, LinAlgMatrixType *out);

/* Lowers dx.types.LinAlgMatrix* struct types: Wave/ThreadGroup -> OpTypeCooperativeMatrixKHR,
 * Thread use A -> lightweight descriptor view struct, Thread use Accumulator -> O(M+N) outer-product struct.
 * Never emits OpTypeCooperativeMatrixKHR with ScopeInvocation. */
spv::Id get_linalg_matrix_type_id(Converter::Impl &impl, const llvm::StructType *struct_type);

/* Checks every matrix type and operation-level legality rule (BD-549 Rules 1 & 2: legal scopes, uses, layouts,
 * shader stages, resource kinds, and feature gates) for a Linear Algebra call. Logs the reason and returns
 * false on the first fault. */
bool validate_linalg_instruction(Converter::Impl &impl, const llvm::CallInst *instruction, uint32_t opcode);

/* Tracks buffer access widths (RawWidth::B8) and side effects for Linear Algebra descriptor ops during the
 * analysis pass before resource emission. */
bool analyze_linalg_instruction(Converter::Impl &impl, const llvm::CallInst *instruction, uint32_t opcode);

/* Dispatches DXIL 1.10 Linear Algebra opcodes 322..342. */
bool emit_linalg_instruction(Converter::Impl &impl, const llvm::CallInst *instruction);
} // namespace dxil_spv
