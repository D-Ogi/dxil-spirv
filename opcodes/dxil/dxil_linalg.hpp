/* Copyright (c) 2026 the amdgpu-wddm fork of dxil-spirv
 * SPDX-License-Identifier: MIT
 *
 * The matrix type of shader model 6.10 Linear Algebra, read from the module.
 */

#pragma once

#include <stdint.h>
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

/* Use and scope are not renumbered: the reference header and D3D12 hold the same values. */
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
 * fields. The caller builds this once and asks it for the type of a value.
 *
 * It is built where it is needed and thrown away, because the first Linear Algebra operation ends the
 * translation today. When the operations are translated, this becomes one member of Converter::Impl and the
 * call sites stay as they are. */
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

/* Reads the five fields out of a struct name of the form dx.types.LinAlgMatrixC<c>M<m>N<n>U<u>S<s>. Returns
 * false when the name does not have that form. The name is a second record of what the tuple holds, and the two
 * must agree. */
bool linalg_matrix_type_from_name(const char *name, LinAlgMatrixType *out);

/* Checks every matrix type of one Linear Algebra call: that the module records it, that its name agrees with
 * that record, that its five fields are values the shader model has, and that the components it uses are ones
 * the converter is allowed to emit. Logs the reason and returns false on the first fault.
 *
 * The check is here, and not left to the runtime or to a validation layer, because the runtime removes the
 * device for an illegal scope, use or layout with no message at all (DEFECTS.md BD-549, measured on retail
 * WARP 1.0.23 with the debug layer on). */
bool validate_linalg_instruction(Converter::Impl &impl, const llvm::CallInst *instruction, uint32_t opcode);
} // namespace dxil_spv
