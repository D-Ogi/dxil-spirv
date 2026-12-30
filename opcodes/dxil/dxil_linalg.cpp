/* Copyright (c) 2026 the amdgpu-wddm fork of dxil-spirv
// Copyright (c) 2026 D-Ogi
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * Shader model 6.10 Linear Algebra matrix types, validation, and translation.
 */

#include "dxil_linalg.hpp"
#include "dxil_common.hpp"
#include "opcodes/converter_impl.hpp"
#include "node.hpp"
#include "logging.hpp"
#include <stdio.h>
#include <string.h>

namespace dxil_spv
{
static const char *matrix_type_name_prefix = "dx.types.LinAlgMatrix";

enum LinAlgScopeMask : uint32_t
{
	LINALG_SCOPE_NONE = 0,
	LINALG_SCOPE_THREAD = 1u << uint32_t(LinAlgMatrixScope::Thread),
	LINALG_SCOPE_WAVE = 1u << uint32_t(LinAlgMatrixScope::Wave),
	LINALG_SCOPE_THREADGROUP = 1u << uint32_t(LinAlgMatrixScope::ThreadGroup),
	LINALG_SCOPE_WAVE_OR_TG = LINALG_SCOPE_WAVE | LINALG_SCOPE_THREADGROUP,
	LINALG_SCOPE_ANY = LINALG_SCOPE_THREAD | LINALG_SCOPE_WAVE | LINALG_SCOPE_THREADGROUP,
};

enum LinAlgUseMask : uint32_t
{
	LINALG_USE_NONE = 0,
	LINALG_USE_A = 1u << uint32_t(LinAlgMatrixUse::A),
	LINALG_USE_B = 1u << uint32_t(LinAlgMatrixUse::B),
	LINALG_USE_ACC = 1u << uint32_t(LinAlgMatrixUse::Accumulator),
	LINALG_USE_AB = LINALG_USE_A | LINALG_USE_B,
	LINALG_USE_ANY = LINALG_USE_A | LINALG_USE_B | LINALG_USE_ACC,
};

enum LinAlgLayoutMask : uint32_t
{
	LINALG_LAYOUT_NONE = 0,
	LINALG_LAYOUT_ROW_MAJOR = 1u << uint32_t(LinAlgMatrixLayout::RowMajor),
	LINALG_LAYOUT_COL_MAJOR = 1u << uint32_t(LinAlgMatrixLayout::ColMajor),
	LINALG_LAYOUT_MUL_OPT = 1u << uint32_t(LinAlgMatrixLayout::MulOptimal),
	LINALG_LAYOUT_MUL_OPT_T = 1u << uint32_t(LinAlgMatrixLayout::MulOptimalTranspose),
	LINALG_LAYOUT_OUTER_OPT = 1u << uint32_t(LinAlgMatrixLayout::OuterProductOptimal),
	LINALG_LAYOUT_OUTER_OPT_T = 1u << uint32_t(LinAlgMatrixLayout::OuterProductOptimalTranspose),
	LINALG_LAYOUT_ROW_COL = LINALG_LAYOUT_ROW_MAJOR | LINALG_LAYOUT_COL_MAJOR,
	LINALG_LAYOUT_OUTER = LINALG_LAYOUT_OUTER_OPT | LINALG_LAYOUT_OUTER_OPT_T,
	LINALG_LAYOUT_ANY = LINALG_LAYOUT_ROW_COL | LINALG_LAYOUT_MUL_OPT | LINALG_LAYOUT_MUL_OPT_T | LINALG_LAYOUT_OUTER,
};

enum class LinAlgResourceRule : uint8_t
{
	None = 0,
	RawBufferSrvOrUav,
	RawBufferUavOnly,
	TgsmPointer,
};

/* Single source of truth for DXIL 1.10 Linear Algebra operation legality (BD-549 Rules 1 & 2).
 * Legal scopes, uses, layouts, shader stages, and resource kinds are derived strictly from
 * each operation's definition rather than from any matrix construction enumeration table. */
struct LinAlgOpRule
{
	DXIL::Op op;
	const char *name;
	uint32_t min_operands;
	bool returns_matrix;
	uint32_t ret_scope_mask;
	uint32_t ret_use_mask;
	int8_t matrix_arg_index[3];
	uint32_t arg_scope_mask[3];
	uint32_t arg_use_mask[3];
	bool require_matching_scope;
	int8_t layout_operand;
	uint32_t wave_tg_layout_mask;
	uint32_t thread_layout_mask;
	int8_t align_operand;
	int8_t handle_operand;
	LinAlgResourceRule resource_rule;
	bool compute_only_for_wave_tg;
	bool thread_requires_srv;
	bool require_get_coordinate;
};

static const LinAlgOpRule kLinAlgOpRules[] = {
	/* 322 */ { DXIL::Op::LinAlgMatrixMultiplyAccumulate, "LinAlgMatrixMultiplyAccumulate", 4,
	            true, LINALG_SCOPE_WAVE_OR_TG, LINALG_USE_ACC,
	            { 1, 2, 3 }, { LINALG_SCOPE_WAVE_OR_TG, LINALG_SCOPE_WAVE_OR_TG, LINALG_SCOPE_WAVE_OR_TG },
	            { LINALG_USE_A, LINALG_USE_B, LINALG_USE_ACC }, true,
	            -1, LINALG_LAYOUT_NONE, LINALG_LAYOUT_NONE, -1, -1, LinAlgResourceRule::None, true, false, false },
	/* 323 */ { DXIL::Op::LinAlgFillMatrix, "LinAlgFillMatrix", 3,
	            true, LINALG_SCOPE_WAVE_OR_TG, LINALG_USE_ANY,
	            { -1, -1, -1 }, { 0, 0, 0 }, { 0, 0, 0 }, false,
	            -1, LINALG_LAYOUT_NONE, LINALG_LAYOUT_NONE, -1, -1, LinAlgResourceRule::None, true, false, false },
	/* 324 */ { DXIL::Op::LinAlgCopyConvertMatrix, "LinAlgCopyConvertMatrix", 3,
	            true, LINALG_SCOPE_WAVE_OR_TG, LINALG_USE_ANY,
	            { 1, -1, -1 }, { LINALG_SCOPE_WAVE_OR_TG, 0, 0 }, { LINALG_USE_ANY, 0, 0 }, true,
	            -1, LINALG_LAYOUT_NONE, LINALG_LAYOUT_NONE, -1, -1, LinAlgResourceRule::None, true, false, false },
	/* 325 */ { DXIL::Op::LinAlgMatrixLoadFromDescriptor, "LinAlgMatrixLoadFromDescriptor", 6,
	            true, LINALG_SCOPE_ANY, LINALG_USE_ANY,
	            { -1, -1, -1 }, { 0, 0, 0 }, { 0, 0, 0 }, false,
	            4, LINALG_LAYOUT_ANY, LINALG_LAYOUT_ROW_COL | LINALG_LAYOUT_MUL_OPT | LINALG_LAYOUT_MUL_OPT_T,
	            5, 1, LinAlgResourceRule::RawBufferSrvOrUav, true, true, false },
	/* 326 */ { DXIL::Op::LinAlgMatrixLoadFromMemory, "LinAlgMatrixLoadFromMemory", 5,
	            true, LINALG_SCOPE_WAVE_OR_TG, LINALG_USE_ANY,
	            { -1, -1, -1 }, { 0, 0, 0 }, { 0, 0, 0 }, false,
	            4, LINALG_LAYOUT_ROW_COL, LINALG_LAYOUT_NONE, -1, 1, LinAlgResourceRule::TgsmPointer, true, false, false },
	/* 327 */ { DXIL::Op::LinAlgMatrixLength, "LinAlgMatrixLength", 2,
	            false, LINALG_SCOPE_NONE, LINALG_USE_NONE,
	            { 1, -1, -1 }, { LINALG_SCOPE_WAVE_OR_TG, 0, 0 }, { LINALG_USE_ANY, 0, 0 }, false,
	            -1, LINALG_LAYOUT_NONE, LINALG_LAYOUT_NONE, -1, -1, LinAlgResourceRule::None, true, false, false },
	/* 328 */ { DXIL::Op::LinAlgMatrixGetCoordinate, "LinAlgMatrixGetCoordinate", 3,
	            false, LINALG_SCOPE_NONE, LINALG_USE_NONE,
	            { 1, -1, -1 }, { LINALG_SCOPE_WAVE_OR_TG, 0, 0 }, { LINALG_USE_ANY, 0, 0 }, false,
	            -1, LINALG_LAYOUT_NONE, LINALG_LAYOUT_NONE, -1, -1, LinAlgResourceRule::None, true, false, true },
	/* 329 */ { DXIL::Op::LinAlgMatrixGetElement, "LinAlgMatrixGetElement", 3,
	            false, LINALG_SCOPE_NONE, LINALG_USE_NONE,
	            { 1, -1, -1 }, { LINALG_SCOPE_WAVE_OR_TG, 0, 0 }, { LINALG_USE_ANY, 0, 0 }, false,
	            -1, LINALG_LAYOUT_NONE, LINALG_LAYOUT_NONE, -1, -1, LinAlgResourceRule::None, true, false, false },
	/* 330 */ { DXIL::Op::LinAlgMatrixSetElement, "LinAlgMatrixSetElement", 4,
	            true, LINALG_SCOPE_WAVE_OR_TG, LINALG_USE_ANY,
	            { 1, -1, -1 }, { LINALG_SCOPE_WAVE_OR_TG, 0, 0 }, { LINALG_USE_ANY, 0, 0 }, true,
	            -1, LINALG_LAYOUT_NONE, LINALG_LAYOUT_NONE, -1, -1, LinAlgResourceRule::None, true, false, false },
	/* 331 */ { DXIL::Op::LinAlgMatrixStoreToDescriptor, "LinAlgMatrixStoreToDescriptor", 7,
	            false, LINALG_SCOPE_NONE, LINALG_USE_NONE,
	            { 1, -1, -1 }, { LINALG_SCOPE_WAVE_OR_TG, 0, 0 }, { LINALG_USE_ANY, 0, 0 }, false,
	            5, LINALG_LAYOUT_ANY, LINALG_LAYOUT_NONE, 6, 2, LinAlgResourceRule::RawBufferUavOnly, true, false, false },
	/* 332 */ { DXIL::Op::LinAlgMatrixStoreToMemory, "LinAlgMatrixStoreToMemory", 6,
	            false, LINALG_SCOPE_NONE, LINALG_USE_NONE,
	            { 1, -1, -1 }, { LINALG_SCOPE_WAVE_OR_TG, 0, 0 }, { LINALG_USE_ANY, 0, 0 }, false,
	            5, LINALG_LAYOUT_ROW_COL, LINALG_LAYOUT_NONE, -1, 2, LinAlgResourceRule::TgsmPointer, true, false, false },
	/* 333 */ { DXIL::Op::LinAlgMatrixQueryAccumulatorLayout, "LinAlgMatrixQueryAccumulatorLayout", 1,
	            false, LINALG_SCOPE_NONE, LINALG_USE_NONE,
	            { -1, -1, -1 }, { 0, 0, 0 }, { 0, 0, 0 }, false,
	            -1, LINALG_LAYOUT_NONE, LINALG_LAYOUT_NONE, -1, -1, LinAlgResourceRule::None, false, false, false },
	/* 334 */ { DXIL::Op::LinAlgMatrixMultiply, "LinAlgMatrixMultiply", 3,
	            true, LINALG_SCOPE_WAVE_OR_TG, LINALG_USE_ACC,
	            { 1, 2, -1 }, { LINALG_SCOPE_WAVE_OR_TG, LINALG_SCOPE_WAVE_OR_TG, 0 },
	            { LINALG_USE_A, LINALG_USE_B, 0 }, true,
	            -1, LINALG_LAYOUT_NONE, LINALG_LAYOUT_NONE, -1, -1, LinAlgResourceRule::None, true, false, false },
	/* 335 */ { DXIL::Op::LinAlgMatrixAccumulate, "LinAlgMatrixAccumulate", 3,
	            true, LINALG_SCOPE_WAVE_OR_TG, LINALG_USE_ACC,
	            { 1, 2, -1 }, { LINALG_SCOPE_WAVE_OR_TG, LINALG_SCOPE_WAVE_OR_TG, 0 },
	            { LINALG_USE_ACC, LINALG_USE_AB, 0 }, true,
	            -1, LINALG_LAYOUT_NONE, LINALG_LAYOUT_NONE, -1, -1, LinAlgResourceRule::None, true, false, false },
	/* 336 */ { DXIL::Op::LinAlgMatVecMul, "LinAlgMatVecMul", 5,
	            false, LINALG_SCOPE_NONE, LINALG_USE_NONE,
	            { 1, -1, -1 }, { LINALG_SCOPE_THREAD, 0, 0 }, { LINALG_USE_A, 0, 0 }, false,
	            -1, LINALG_LAYOUT_NONE, LINALG_LAYOUT_NONE, -1, -1, LinAlgResourceRule::None, false, false, false },
	/* 337 */ { DXIL::Op::LinAlgMatVecMulAdd, "LinAlgMatVecMulAdd", 6,
	            false, LINALG_SCOPE_NONE, LINALG_USE_NONE,
	            { 1, -1, -1 }, { LINALG_SCOPE_THREAD, 0, 0 }, { LINALG_USE_A, 0, 0 }, false,
	            -1, LINALG_LAYOUT_NONE, LINALG_LAYOUT_NONE, -1, -1, LinAlgResourceRule::None, false, false, false },
	/* 338 */ { DXIL::Op::LinAlgMatrixAccumulateToDescriptor, "LinAlgMatrixAccumulateToDescriptor", 7,
	            false, LINALG_SCOPE_NONE, LINALG_USE_NONE,
	            { 1, -1, -1 }, { LINALG_SCOPE_ANY, 0, 0 }, { LINALG_USE_ACC, 0, 0 }, false,
	            5, LINALG_LAYOUT_ANY, LINALG_LAYOUT_OUTER_OPT, 6, 2, LinAlgResourceRule::RawBufferUavOnly, true, false, false },
	/* 339 */ { DXIL::Op::LinAlgMatrixAccumulateToMemory, "LinAlgMatrixAccumulateToMemory", 6,
	            false, LINALG_SCOPE_NONE, LINALG_USE_NONE,
	            { 1, -1, -1 }, { LINALG_SCOPE_WAVE_OR_TG, 0, 0 }, { LINALG_USE_ACC, 0, 0 }, false,
	            5, LINALG_LAYOUT_ROW_COL, LINALG_LAYOUT_NONE, -1, 2, LinAlgResourceRule::TgsmPointer, true, false, true },
	/* 340 */ { DXIL::Op::LinAlgMatrixOuterProduct, "LinAlgMatrixOuterProduct", 4,
	            true, LINALG_SCOPE_THREAD, LINALG_USE_ACC,
	            { -1, -1, -1 }, { 0, 0, 0 }, { 0, 0, 0 }, false,
	            -1, LINALG_LAYOUT_NONE, LINALG_LAYOUT_NONE, -1, -1, LinAlgResourceRule::None, false, false, false },
	/* 341 */ { DXIL::Op::LinAlgConvert, "LinAlgConvert", 4,
	            false, LINALG_SCOPE_NONE, LINALG_USE_NONE,
	            { -1, -1, -1 }, { 0, 0, 0 }, { 0, 0, 0 }, false,
	            -1, LINALG_LAYOUT_NONE, LINALG_LAYOUT_NONE, -1, -1, LinAlgResourceRule::None, false, false, false },
	/* 342 */ { DXIL::Op::LinAlgVectorAccumulateToDescriptor, "LinAlgVectorAccumulateToDescriptor", 5,
	            false, LINALG_SCOPE_NONE, LINALG_USE_NONE,
	            { -1, -1, -1 }, { 0, 0, 0 }, { 0, 0, 0 }, false,
	            -1, LINALG_LAYOUT_NONE, LINALG_LAYOUT_NONE, 3, 1, LinAlgResourceRule::RawBufferUavOnly, false, false, false },
};

static const LinAlgOpRule *find_linalg_op_rule(uint32_t opcode)
{
	uint32_t base = uint32_t(DXIL::Op::LinAlgMatrixMultiplyAccumulate);
	if (opcode < base)
		return nullptr;
	uint32_t index = opcode - base;
	if (index >= sizeof(kLinAlgOpRules) / sizeof(kLinAlgOpRules[0]))
		return nullptr;
	return &kLinAlgOpRules[index];
}

static const llvm::StructType *matrix_struct_type(const llvm::Type *type)
{
	auto *struct_type = llvm::dyn_cast<llvm::StructType>(type);
	if (!struct_type || !struct_type->hasName())
		return nullptr;
	if (struct_type->getName().compare(0, strlen(matrix_type_name_prefix), matrix_type_name_prefix) != 0)
		return nullptr;
	return struct_type;
}

bool linalg_is_matrix_struct_type(const llvm::Type *type)
{
	return matrix_struct_type(type) != nullptr;
}

/* Reads one letter and the decimal number behind it, and moves the cursor past both. */
static bool read_name_field(const char *&cursor, char letter, uint32_t *value)
{
	if (*cursor != letter)
		return false;
	cursor++;

	if (*cursor < '0' || *cursor > '9')
		return false;

	uint64_t number = 0;
	while (*cursor >= '0' && *cursor <= '9')
	{
		number = number * 10 + uint64_t(*cursor - '0');
		if (number > UINT32_MAX)
			return false;
		cursor++;
	}

	*value = uint32_t(number);
	return true;
}

bool linalg_matrix_type_from_name(const char *name, LinAlgMatrixType *out)
{
	if (!name || !out)
		return false;

	size_t prefix_length = strlen(matrix_type_name_prefix);
	if (strncmp(name, matrix_type_name_prefix, prefix_length) != 0)
		return false;

	const char *cursor = name + prefix_length;
	LinAlgMatrixType type = {};
	if (!read_name_field(cursor, 'C', &type.component) ||
	    !read_name_field(cursor, 'M', &type.rows) ||
	    !read_name_field(cursor, 'N', &type.cols) ||
	    !read_name_field(cursor, 'U', &type.use) ||
	    !read_name_field(cursor, 'S', &type.scope))
	{
		return false;
	}

	/* The five fields are the whole of the rest of the name. A name that carries more than them is not a name
	 * this shader model builds. */
	if (*cursor != '\0')
		return false;

	*out = type;
	return true;
}

bool LinAlgModuleTypes::parse(const llvm::Module &module)
{
	keys.clear();
	types.clear();

	auto *target_types = module.getNamedMetadata("dx.targetTypes");
	if (!target_types)
		return true;

	unsigned count = target_types->getNumOperands();
	for (unsigned i = 0; i < count; i++)
	{
		auto *tuple = target_types->getOperand(i);
		if (!tuple)
		{
			LOGE("!dx.targetTypes tuple %u is null.\n", i);
			return false;
		}

		/* One tuple is the undef value of the struct and the five fields. A tuple of another shape is not a
		 * matrix tuple, and !dx.targetTypes holds nothing else in this shader model. */
		if (tuple->getNumOperands() != 6)
		{
			LOGE("!dx.targetTypes tuple %u has %u operands, and a Linear Algebra matrix tuple has 6.\n",
			     i, tuple->getNumOperands());
			return false;
		}

		LinAlgMatrixType type = {};
		uint32_t *fields[5] = { &type.component, &type.rows, &type.cols, &type.use, &type.scope };
		for (unsigned f = 0; f < 5; f++)
		{
			auto *constant = llvm::dyn_cast<llvm::ConstantAsMetadata>(tuple->getOperand(f + 1));
			auto *const_int = constant ? llvm::dyn_cast<llvm::ConstantInt>(constant->getValue()) : nullptr;
			if (!const_int)
			{
				LOGE("!dx.targetTypes tuple %u field %u is not an integer constant.\n", i, f + 1);
				return false;
			}
			uint64_t raw = const_int->getUniqueInteger().getZExtValue();
			if (raw > UINT32_MAX)
			{
				LOGE("!dx.targetTypes tuple %u field %u value exceeds uint32 range.\n", i, f + 1);
				return false;
			}
			*fields[f] = uint32_t(raw);
		}

		/* The first operand names the struct the tuple belongs to, as an undef value of it. Without it the
		 * tuple records five numbers and no type, and only the name of a struct would be left to match them
		 * by, which is the record this module is not allowed to go by. */
		auto *value = llvm::dyn_cast<llvm::ConstantAsMetadata>(tuple->getOperand(0));
		const llvm::Type *key = (value && value->getValue()) ? value->getValue()->getType() : nullptr;
		if (!key)
		{
			LOGE("!dx.targetTypes tuple %u does not name the struct its five fields belong to.\n", i);
			return false;
		}
		if (find(key))
		{
			LOGE("!dx.targetTypes tuple %u duplicates an already-recorded struct type.\n", i);
			return false;
		}

		keys.push_back(key);
		types.push_back(type);
	}

	return true;
}

const LinAlgMatrixType *LinAlgModuleTypes::find(const llvm::Type *type) const
{
	for (size_t i = 0; i < keys.size(); i++)
		if (keys[i] == type)
			return &types[i];

	return nullptr;
}

static bool is_known_component(uint32_t component)
{
	switch (LinAlgComponentType(component))
	{
	case LinAlgComponentType::I16:
	case LinAlgComponentType::U16:
	case LinAlgComponentType::I32:
	case LinAlgComponentType::U32:
	case LinAlgComponentType::I64:
	case LinAlgComponentType::U64:
	case LinAlgComponentType::F16:
	case LinAlgComponentType::F32:
	case LinAlgComponentType::F64:
	case LinAlgComponentType::I8:
	case LinAlgComponentType::U8:
	case LinAlgComponentType::F8_E4M3FN:
	case LinAlgComponentType::F8_E5M2:
	case LinAlgComponentType::BFloat16:
		return true;

	default:
		return false;
	}
}

static uint32_t linalg_component_byte_size(LinAlgComponentType component)
{
	switch (component)
	{
	case LinAlgComponentType::I8:
	case LinAlgComponentType::U8:
	case LinAlgComponentType::F8_E4M3FN:
	case LinAlgComponentType::F8_E5M2:
		return 1;
	case LinAlgComponentType::I16:
	case LinAlgComponentType::U16:
	case LinAlgComponentType::F16:
	case LinAlgComponentType::BFloat16:
		return 2;
	case LinAlgComponentType::I32:
	case LinAlgComponentType::U32:
	case LinAlgComponentType::F32:
		return 4;
	case LinAlgComponentType::I64:
	case LinAlgComponentType::U64:
	case LinAlgComponentType::F64:
		return 8;
	default:
		return 0;
	}
}

static bool linalg_component_is_float(LinAlgComponentType component)
{
	switch (component)
	{
	case LinAlgComponentType::F16:
	case LinAlgComponentType::F32:
	case LinAlgComponentType::F64:
	case LinAlgComponentType::F8_E4M3FN:
	case LinAlgComponentType::F8_E5M2:
	case LinAlgComponentType::BFloat16:
		return true;
	default:
		return false;
	}
}

static bool linalg_component_is_signed_int(LinAlgComponentType component)
{
	switch (component)
	{
	case LinAlgComponentType::I8:
	case LinAlgComponentType::I16:
	case LinAlgComponentType::I32:
	case LinAlgComponentType::I64:
		return true;
	default:
		return false;
	}
}

static bool linalg_component_is_non_ieee_float(LinAlgComponentType component)
{
	switch (component)
	{
	case LinAlgComponentType::BFloat16:
	case LinAlgComponentType::F8_E4M3FN:
	case LinAlgComponentType::F8_E5M2:
		return true;
	default:
		return false;
	}
}

static spv::Id get_linalg_scalar_type_id(Converter::Impl &impl, uint32_t component)
{
	auto &builder = impl.builder();
	switch (LinAlgComponentType(component))
	{
	case LinAlgComponentType::I8:
		return builder.makeIntType(8);
	case LinAlgComponentType::U8:
		return builder.makeUintType(8);
	case LinAlgComponentType::I16:
		return builder.makeIntType(16);
	case LinAlgComponentType::U16:
		return builder.makeUintType(16);
	case LinAlgComponentType::I32:
		return builder.makeIntType(32);
	case LinAlgComponentType::U32:
		return builder.makeUintType(32);
	case LinAlgComponentType::I64:
		return builder.makeIntType(64);
	case LinAlgComponentType::U64:
		return builder.makeUintType(64);
	case LinAlgComponentType::F16:
		return builder.makeFloatType(16);
	case LinAlgComponentType::F32:
		return builder.makeFloatType(32);
	case LinAlgComponentType::F64:
		return builder.makeFloatType(64);
	case LinAlgComponentType::BFloat16:
		if (!impl.options.bfloat16)
		{
			LOGE("Linear Algebra BFloat16 matrix requires bfloat16 support.\n");
			return 0;
		}
		return builder.makeFloatType(16, spv::FPEncodingBFloat16KHR);
	case LinAlgComponentType::F8_E4M3FN:
		if (!impl.options.wmma_fp8)
		{
			LOGE("Linear Algebra FP8 E4M3FN matrix requires native FP8 cooperative matrix support.\n");
			return 0;
		}
		return builder.makeFloatType(8, spv::FPEncodingFloat8E4M3EXT);
	case LinAlgComponentType::F8_E5M2:
		if (!impl.options.wmma_fp8)
		{
			LOGE("Linear Algebra FP8 E5M2 matrix requires native FP8 cooperative matrix support.\n");
			return 0;
		}
		return builder.makeFloatType(8, spv::FPEncodingFloat8E5M2EXT);
	default:
		LOGE("Linear Algebra matrix component %u is not supported.\n", component);
		return 0;
	}
}

/* Checks one matrix type: that the module records it, that its name agrees with that record, and that its five
 * fields are values the shader model has. */
static bool validate_matrix_type(Converter::Impl &impl, const LinAlgModuleTypes &types, const llvm::Type *type,
                                 uint32_t opcode, const LinAlgMatrixType **out_recorded = nullptr)
{
	auto *struct_type = matrix_struct_type(type);
	if (!struct_type)
		return true;

	const char *name = struct_type->getName().c_str();

	const LinAlgMatrixType *recorded = types.find(type);
	if (!recorded)
	{
		LOGE("Linear Algebra opcode %u uses the matrix type %s, and no !dx.targetTypes tuple records it.\n",
		     opcode, name);
		return false;
	}

	/* The name is the second record of the same five fields. The tuple is the one to trust, so a module where
	 * the two disagree is refused and not guessed at: the overload of the operation is chosen by the name. */
	LinAlgMatrixType from_name = {};
	if (!linalg_matrix_type_from_name(name, &from_name))
	{
		LOGE("Linear Algebra opcode %u uses the matrix type %s, and that name does not hold the five fields of a "
		     "matrix type.\n", opcode, name);
		return false;
	}

	if (from_name.component != recorded->component || from_name.rows != recorded->rows ||
	    from_name.cols != recorded->cols || from_name.use != recorded->use || from_name.scope != recorded->scope)
	{
		LOGE("Linear Algebra opcode %u uses the matrix type %s, and the tuple of that type records "
		     "component %u, %u by %u, use %u, scope %u.\n", opcode, name,
		     recorded->component, recorded->rows, recorded->cols, recorded->use, recorded->scope);
		return false;
	}

	if (recorded->scope > uint32_t(LinAlgMatrixScope::ThreadGroup))
	{
		LOGE("Linear Algebra matrix %s: scope %u is not a scope of the shader model, which has thread 0, wave 1 "
		     "and thread group 2.\n", name, recorded->scope);
		return false;
	}

	if (recorded->use > uint32_t(LinAlgMatrixUse::Accumulator))
	{
		LOGE("Linear Algebra matrix %s: use %u is not a use of the shader model, which has A 0, B 1 and "
		     "accumulator 2.\n", name, recorded->use);
		return false;
	}

	if (recorded->rows == 0 || recorded->cols == 0)
	{
		LOGE("Linear Algebra matrix %s: a matrix of %u by %u has no elements.\n",
		     name, recorded->rows, recorded->cols);
		return false;
	}

	if (!is_known_component(recorded->component))
	{
		LOGE("Linear Algebra matrix %s: component %u is not a component type of the shader model.\n",
		     name, recorded->component);
		return false;
	}

	if (LinAlgComponentType(recorded->component) == LinAlgComponentType::BFloat16 && !impl.options.bfloat16)
	{
		LOGE("Linear Algebra matrix %s: component %u is BFLOAT16, and bfloat16 support is off.\n",
		     name, recorded->component);
		return false;
	}

	if (out_recorded)
		*out_recorded = recorded;
	return true;
}

static spv::Id make_linalg_coopmat_type_id(Converter::Impl &impl, const LinAlgMatrixType &mat,
                                           const char *debug_name = nullptr)
{
	spv::Scope spv_scope;
	if (mat.scope == uint32_t(LinAlgMatrixScope::Wave))
	{
		spv_scope = spv::ScopeSubgroup;
	}
	else if (mat.scope == uint32_t(LinAlgMatrixScope::ThreadGroup))
	{
		spv_scope = spv::ScopeWorkgroup;
	}
	else
	{
		LOGE("Linear Algebra matrix %s has thread scope and cannot be lowered to OpTypeCooperativeMatrixKHR.\n",
		     debug_name ? debug_name : "<matrix>");
		return 0;
	}

	spv::CooperativeMatrixUse spv_use;
	switch (LinAlgMatrixUse(mat.use))
	{
	case LinAlgMatrixUse::A:
		spv_use = spv::CooperativeMatrixUseMatrixAKHR;
		break;
	case LinAlgMatrixUse::B:
		spv_use = spv::CooperativeMatrixUseMatrixBKHR;
		break;
	case LinAlgMatrixUse::Accumulator:
		spv_use = spv::CooperativeMatrixUseMatrixAccumulatorKHR;
		break;
	default:
		return 0;
	}

	spv::Id scalar_type = get_linalg_scalar_type_id(impl, mat.component);
	if (!scalar_type)
		return 0;

	auto &builder = impl.builder();
	return builder.makeCooperativeMatrixType(
	    scalar_type,
	    builder.makeUintConstant(mat.rows),
	    builder.makeUintConstant(mat.cols),
	    builder.makeUintConstant(uint32_t(spv_use)),
	    spv_scope);
}

spv::Id get_linalg_matrix_type_id(Converter::Impl &impl, const llvm::StructType *struct_type)
{
	if (!struct_type)
		return 0;

	const LinAlgModuleTypes *types = impl.get_linalg_module_types();
	if (!types)
		return 0;

	const LinAlgMatrixType *mat = nullptr;
	if (!validate_matrix_type(impl, *types, struct_type, 0, &mat) || !mat)
		return 0;

	if (mat->scope == uint32_t(LinAlgMatrixScope::Thread))
	{
		auto &builder = impl.builder();
		if (mat->use == uint32_t(LinAlgMatrixUse::A))
		{
			/* Lightweight descriptor-view struct { byte_offset, byte_stride }; never ScopeInvocation. */
			if (!impl.linalg.thread_a_struct_type)
			{
				spv::Id u32_type = builder.makeUintType(32);
				impl.linalg.thread_a_struct_type =
				    builder.makeStructType({ u32_type, u32_type }, "LinAlgThreadMatrixView");
			}
			return impl.linalg.thread_a_struct_type;
		}
		if (mat->use == uint32_t(LinAlgMatrixUse::Accumulator))
		{
			/* O(M + N) outer-product representation: { vector<CT, M>, vector<CT, N> }. */
			if (mat->rows == 0 || mat->rows > 1024 || mat->cols == 0 || mat->cols > 1024)
			{
				LOGE("Linear Algebra thread-scope outer product %s dimensions %ux%u exceed vector limit 1024.\n",
				     struct_type->getName().c_str(), mat->rows, mat->cols);
				return 0;
			}
			spv::Id elem_type = get_linalg_scalar_type_id(impl, mat->component);
			if (!elem_type)
				return 0;
			spv::Id vec_a = builder.makeVectorType(elem_type, int(mat->rows));
			spv::Id vec_b = builder.makeVectorType(elem_type, int(mat->cols));
			return builder.makeStructType({ vec_a, vec_b }, struct_type->getName().c_str());
		}

		LOGE("Linear Algebra matrix %s has illegal thread-scope use %u.\n",
		     struct_type->getName().c_str(), mat->use);
		return 0;
	}

	return make_linalg_coopmat_type_id(impl, *mat, struct_type->getName().c_str());
}

static bool linalg_component_supports_atomic_add(LinAlgComponentType comp)
{
	switch (comp)
	{
	case LinAlgComponentType::F32:
	case LinAlgComponentType::F16:
	case LinAlgComponentType::I32:
	case LinAlgComponentType::U32:
		return true;
	default:
		return false;
	}
}

static bool linalg_component_is_fp8(LinAlgComponentType comp)
{
	return comp == LinAlgComponentType::F8_E4M3FN || comp == LinAlgComponentType::F8_E5M2;
}

static bool linalg_use_alu_fp8(const Converter::Impl &impl, LinAlgComponentType comp)
{
	return linalg_component_is_fp8(comp) && !impl.options.wmma_fp8;
}

static bool linalg_component_feature_enabled(const Converter::Impl &impl, uint32_t comp,
                                             const char *op_name, uint32_t opcode,
                                             bool allow_alu_fp8 = false)
{
	if (!is_known_component(comp))
	{
		LOGE("Linear Algebra %s (opcode %u): component interpretation %u is not supported.\n",
		     op_name, opcode, comp);
		return false;
	}
	if (LinAlgComponentType(comp) == LinAlgComponentType::BFloat16 && !impl.options.bfloat16)
	{
		LOGE("Linear Algebra %s (opcode %u): component %u is BFLOAT16, and bfloat16 support is off.\n",
		     op_name, opcode, comp);
		return false;
	}
	if (linalg_component_is_fp8(LinAlgComponentType(comp)) && !impl.options.wmma_fp8 && !allow_alu_fp8)
	{
		LOGE("Linear Algebra %s (opcode %u): FP8 component %u requires native FP8 support.\n",
		     op_name, opcode, comp);
		return false;
	}
	return true;
}

static bool is_valid_linalg_llvm_scalar_type(const llvm::Type *ty);

/* Resolves packed vs unpacked lane count for a DXIL Linear Algebra vector operand.
 * Packed 4x8-bit (I8/U8/F8_*) and 2x16-bit (BFloat16) vectors are carried in i32 lanes. */
static bool resolve_linalg_vector_packing(const llvm::Type *vec_llvm_type,
                                          LinAlgComponentType interp_comp,
                                          uint32_t expected_logical_n,
                                          uint32_t *out_elems_per_lane,
                                          uint32_t *out_logical_n)
{
	auto *vt = vec_llvm_type ? llvm::dyn_cast<llvm::VectorType>(vec_llvm_type) : nullptr;
	if (!vt)
		return false;
	const llvm::Type *elem_ty = vt->getVectorElementType();
	if (!is_valid_linalg_llvm_scalar_type(elem_ty))
		return false;

	uint32_t vec_n = vt->getVectorNumElements();
	if (vec_n == 0 || vec_n > 1024)
		return false;

	uint32_t elems_per_lane = 1;
	uint32_t logical_n = vec_n;

	if (elem_ty->isIntegerTy() && elem_ty->getIntegerBitWidth() == 32)
	{
		if (interp_comp == LinAlgComponentType::I8 ||
		    interp_comp == LinAlgComponentType::U8 ||
		    interp_comp == LinAlgComponentType::F8_E4M3FN ||
		    interp_comp == LinAlgComponentType::F8_E5M2)
		{
			if (expected_logical_n != 0 && expected_logical_n == vec_n &&
			    (interp_comp == LinAlgComponentType::I8 || interp_comp == LinAlgComponentType::U8))
			{
				elems_per_lane = 1;
				logical_n = vec_n;
			}
			else
			{
				elems_per_lane = 4;
				if (expected_logical_n != 0)
				{
					if (expected_logical_n > vec_n * 4 || expected_logical_n <= (vec_n - 1) * 4)
						return false;
					logical_n = expected_logical_n;
				}
				else
				{
					logical_n = vec_n * 4;
				}
			}
		}
		else if (interp_comp == LinAlgComponentType::BFloat16)
		{
			elems_per_lane = 2;
			if (expected_logical_n != 0)
			{
				if (expected_logical_n > vec_n * 2 || expected_logical_n <= (vec_n - 1) * 2)
					return false;
				logical_n = expected_logical_n;
			}
			else
			{
				logical_n = vec_n * 2;
			}
		}
	}

	if (expected_logical_n != 0 && logical_n != expected_logical_n)
		return false;
	if (logical_n == 0 || logical_n > 1024)
		return false;

	*out_elems_per_lane = elems_per_lane;
	*out_logical_n = logical_n;
	return true;
}

static bool is_packed_linalg_vector_type(const llvm::Type *vec_llvm_type,
                                         LinAlgComponentType interp_comp)
{
	auto *vt = vec_llvm_type ? llvm::dyn_cast<llvm::VectorType>(vec_llvm_type) : nullptr;
	if (!vt)
		return false;
	const llvm::Type *elem_ty = vt->getVectorElementType();
	if (!elem_ty || !elem_ty->isIntegerTy() || elem_ty->getIntegerBitWidth() != 32)
		return false;
	return interp_comp == LinAlgComponentType::I8 ||
	       interp_comp == LinAlgComponentType::U8 ||
	       interp_comp == LinAlgComponentType::F8_E4M3FN ||
	       interp_comp == LinAlgComponentType::F8_E5M2 ||
	       interp_comp == LinAlgComponentType::BFloat16;
}

static bool resolve_linalg_convert_packing(const llvm::Type *src_vec_ty, LinAlgComponentType src_comp,
                                           const llvm::Type *dst_vec_ty, LinAlgComponentType dst_comp,
                                           uint32_t *out_src_logical, uint32_t *out_dst_logical)
{
	bool src_packed = is_packed_linalg_vector_type(src_vec_ty, src_comp);
	bool dst_packed = is_packed_linalg_vector_type(dst_vec_ty, dst_comp);
	uint32_t src_per_lane = 0, src_logical = 0;
	uint32_t dst_per_lane = 0, dst_logical = 0;

	if (!src_packed && dst_packed)
	{
		if (!resolve_linalg_vector_packing(src_vec_ty, src_comp, 0, &src_per_lane, &src_logical))
			return false;
		if (!resolve_linalg_vector_packing(dst_vec_ty, dst_comp, src_logical, &dst_per_lane, &dst_logical))
		{
			*out_src_logical = src_logical;
			*out_dst_logical = dst_logical;
			return false;
		}
	}
	else if (src_packed && !dst_packed)
	{
		if (!resolve_linalg_vector_packing(dst_vec_ty, dst_comp, 0, &dst_per_lane, &dst_logical))
			return false;
		if (!resolve_linalg_vector_packing(src_vec_ty, src_comp, dst_logical, &src_per_lane, &src_logical))
		{
			*out_src_logical = src_logical;
			*out_dst_logical = dst_logical;
			return false;
		}
	}
	else
	{
		if (!resolve_linalg_vector_packing(src_vec_ty, src_comp, 0, &src_per_lane, &src_logical) ||
		    !resolve_linalg_vector_packing(dst_vec_ty, dst_comp, 0, &dst_per_lane, &dst_logical))
		{
			*out_src_logical = src_logical;
			*out_dst_logical = dst_logical;
			return false;
		}
	}

	*out_src_logical = src_logical;
	*out_dst_logical = dst_logical;
	return src_logical == dst_logical;
}

static bool resolve_linalg_layout_constant(const llvm::Value *value, uint32_t *out_layout)
{
	if (!value || !out_layout)
		return false;

	if (auto *const_int = llvm::dyn_cast<llvm::ConstantInt>(value))
	{
		uint64_t raw = const_int->getUniqueInteger().getZExtValue();
		if (raw > UINT32_MAX)
			return false;
		*out_layout = uint32_t(raw);
		return true;
	}

	return false;
}

static bool validate_linalg_op(Converter::Impl &impl, const llvm::CallInst *instruction,
                               uint32_t opcode, const LinAlgModuleTypes &types)
{
	const LinAlgOpRule *rule = find_linalg_op_rule(opcode);
	if (!rule)
	{
		LOGE("DXIL Linear Algebra opcode %u has no operation rule.\n", opcode);
		return false;
	}

	if (instruction->getNumOperands() < rule->min_operands)
	{
		LOGE("Linear Algebra %s (opcode %u) has %u operands, expected at least %u.\n",
		     rule->name, opcode, instruction->getNumOperands(), rule->min_operands);
		return false;
	}

	bool has_scope = false;
	uint32_t op_scope = 0;

	const LinAlgMatrixType *ret_mat = nullptr;
	if (rule->returns_matrix)
	{
		ret_mat = types.find(instruction->getType());
		if (!ret_mat)
		{
			LOGE("Linear Algebra %s (opcode %u) must return a Linear Algebra matrix.\n", rule->name, opcode);
			return false;
		}

		uint32_t scope_bit = 1u << ret_mat->scope;
		if ((rule->ret_scope_mask & scope_bit) == 0)
		{
			LOGE("Linear Algebra %s (opcode %u): return matrix scope %u is not legal for this operation.\n",
			     rule->name, opcode, ret_mat->scope);
			return false;
		}

		uint32_t use_bit = 1u << ret_mat->use;
		if ((rule->ret_use_mask & use_bit) == 0)
		{
			LOGE("Linear Algebra %s (opcode %u): return matrix use %u is not legal for this operation.\n",
			     rule->name, opcode, ret_mat->use);
			return false;
		}

		/* Thread-scope LoadFromDescriptor only supports Use::A (hlsl/dx/linalg.h). */
		if (rule->op == DXIL::Op::LinAlgMatrixLoadFromDescriptor &&
		    ret_mat->scope == uint32_t(LinAlgMatrixScope::Thread))
		{
			if (ret_mat->use != uint32_t(LinAlgMatrixUse::A))
			{
				LOGE("Linear Algebra %s (opcode %u): thread-scope matrix requires use A (0), got use %u.\n",
				     rule->name, opcode, ret_mat->use);
				return false;
			}
			if (ret_mat->rows > 1024 || ret_mat->cols > 1024)
			{
				LOGE("Linear Algebra %s (opcode %u): thread-scope dimensions %ux%u exceed vector limit 1024.\n",
				     rule->name, opcode, ret_mat->rows, ret_mat->cols);
				return false;
			}
		}

		has_scope = true;
		op_scope = ret_mat->scope;
	}

	const LinAlgMatrixType *arg_mats[3] = {};
	for (unsigned a = 0; a < 3; a++)
	{
		int8_t idx = rule->matrix_arg_index[a];
		if (idx < 0)
			continue;

		const llvm::Value *arg = instruction->getOperand(unsigned(idx));
		const LinAlgMatrixType *mat = arg ? types.find(arg->getType()) : nullptr;
		if (!mat)
		{
			LOGE("Linear Algebra %s (opcode %u): operand %d must be a Linear Algebra matrix.\n",
			     rule->name, opcode, int(idx));
			return false;
		}
		arg_mats[a] = mat;

		uint32_t scope_bit = 1u << mat->scope;
		if ((rule->arg_scope_mask[a] & scope_bit) == 0)
		{
			LOGE("Linear Algebra %s (opcode %u): operand %d matrix scope %u is not legal for this operation.\n",
			     rule->name, opcode, int(idx), mat->scope);
			return false;
		}

		uint32_t use_bit = 1u << mat->use;
		if ((rule->arg_use_mask[a] & use_bit) == 0)
		{
			LOGE("Linear Algebra %s (opcode %u): operand %d matrix use %u is not legal for this operation.\n",
			     rule->name, opcode, int(idx), mat->use);
			return false;
		}

		if (rule->require_matching_scope && has_scope && mat->scope != op_scope)
		{
			LOGE("Linear Algebra %s (opcode %u): mismatched matrix scopes %u and %u.\n",
			     rule->name, opcode, op_scope, mat->scope);
			return false;
		}

		if (!has_scope)
		{
			has_scope = true;
			op_scope = mat->scope;
		}
	}

	/* SetElement must preserve the exact matrix type. */
	if (rule->op == DXIL::Op::LinAlgMatrixSetElement &&
	    instruction->getType() != instruction->getOperand(1)->getType())
	{
		LOGE("Linear Algebra %s (opcode %u): return matrix type must match input matrix type.\n",
		     rule->name, opcode);
		return false;
	}

	/* MatrixMultiply / MatrixMultiplyAccumulate: A(M x K) * B(K x N) -> Ret(M x N); 322 requires C == Ret. */
	if (rule->op == DXIL::Op::LinAlgMatrixMultiply ||
	    rule->op == DXIL::Op::LinAlgMatrixMultiplyAccumulate)
	{
		const LinAlgMatrixType *mat_a = arg_mats[0];
		const LinAlgMatrixType *mat_b = arg_mats[1];
		if (mat_a->cols != mat_b->rows)
		{
			LOGE("Linear Algebra %s (opcode %u): inner dimension mismatch (A cols %u != B rows %u).\n",
			     rule->name, opcode, mat_a->cols, mat_b->rows);
			return false;
		}
		if (mat_a->rows != ret_mat->rows || mat_b->cols != ret_mat->cols)
		{
			LOGE("Linear Algebra %s (opcode %u): output shape %ux%u does not match A rows %u and B cols %u.\n",
			     rule->name, opcode, ret_mat->rows, ret_mat->cols, mat_a->rows, mat_b->cols);
			return false;
		}
		if (rule->op == DXIL::Op::LinAlgMatrixMultiplyAccumulate &&
		    instruction->getType() != instruction->getOperand(3)->getType())
		{
			LOGE("Linear Algebra %s (opcode %u): return matrix type must match accumulator C matrix type.\n",
			     rule->name, opcode);
			return false;
		}
		bool a_float = linalg_component_is_float(LinAlgComponentType(mat_a->component));
		bool b_float = linalg_component_is_float(LinAlgComponentType(mat_b->component));
		bool r_float = linalg_component_is_float(LinAlgComponentType(ret_mat->component));
		if (a_float != b_float || a_float != r_float)
		{
			LOGE("Linear Algebra %s (opcode %u): matrix operands and result must all be floating-point or all integer.\n",
			     rule->name, opcode);
			return false;
		}
	}

	/* CopyConvertMatrix: constant boolean transpose operand and matching (or swapped) dimensions. */
	if (rule->op == DXIL::Op::LinAlgCopyConvertMatrix)
	{
		uint32_t transpose_raw = 0;
		if (!get_constant_operand(instruction, 2, &transpose_raw) || transpose_raw > 1)
		{
			LOGE("Linear Algebra %s (opcode %u): transpose operand must be a constant boolean.\n",
			     rule->name, opcode);
			return false;
		}
		const LinAlgMatrixType *src_mat = arg_mats[0];
		bool transpose = transpose_raw != 0;
		uint32_t expected_rows = transpose ? src_mat->cols : src_mat->rows;
		uint32_t expected_cols = transpose ? src_mat->rows : src_mat->cols;
		if (ret_mat->rows != expected_rows || ret_mat->cols != expected_cols)
		{
			LOGE("Linear Algebra %s (opcode %u): %s destination shape %ux%u does not match expected %ux%u.\n",
			     rule->name, opcode, transpose ? "transposed" : "non-transposed",
			     ret_mat->rows, ret_mat->cols, expected_rows, expected_cols);
			return false;
		}
	}

	/* MatrixAccumulate: lhs[Acc] += rhs[A|B], return matches lhs, same dimensions. */
	if (rule->op == DXIL::Op::LinAlgMatrixAccumulate)
	{
		if (instruction->getType() != instruction->getOperand(1)->getType())
		{
			LOGE("Linear Algebra %s (opcode %u): return matrix type must match lhs accumulator matrix type.\n",
			     rule->name, opcode);
			return false;
		}
		if (arg_mats[0]->rows != arg_mats[1]->rows || arg_mats[0]->cols != arg_mats[1]->cols)
		{
			LOGE("Linear Algebra %s (opcode %u): matrix shape mismatch (%ux%u vs %ux%u).\n",
			     rule->name, opcode, arg_mats[0]->rows, arg_mats[0]->cols,
			     arg_mats[1]->rows, arg_mats[1]->cols);
			return false;
		}
	}

	/* MatVecMul / MatVecMulAdd: Thread-scope A(M x K) * inputVec(K) (+ biasVec(M)) -> outVec(M). */
	if (rule->op == DXIL::Op::LinAlgMatVecMul || rule->op == DXIL::Op::LinAlgMatVecMulAdd)
	{
		const LinAlgMatrixType *mat_a = arg_mats[0];
		auto *ret_vt = llvm::dyn_cast<llvm::VectorType>(instruction->getType());
		if (!ret_vt || !is_valid_linalg_llvm_scalar_type(ret_vt->getVectorElementType()) ||
		    ret_vt->getVectorNumElements() != mat_a->rows)
		{
			LOGE("Linear Algebra %s (opcode %u): return type must be a vector of length %u.\n",
			     rule->name, opcode, mat_a->rows);
			return false;
		}
		uint32_t out_signed = 0;
		if (!get_constant_operand(instruction, 2, &out_signed) || out_signed > 1)
		{
			LOGE("Linear Algebra %s (opcode %u): isOutputSigned must be a constant boolean.\n",
			     rule->name, opcode);
			return false;
		}
		uint32_t in_interp = 0;
		if (!get_constant_operand(instruction, 4, &in_interp) ||
		    !linalg_component_feature_enabled(impl, in_interp, rule->name, opcode, true))
		{
			return false;
		}
		uint32_t elems_per_lane = 0, logical_n = 0;
		if (!resolve_linalg_vector_packing(instruction->getOperand(3)->getType(),
		                                   LinAlgComponentType(in_interp),
		                                   mat_a->cols, &elems_per_lane, &logical_n))
		{
			LOGE("Linear Algebra %s (opcode %u): input vector type/packing does not match matrix cols %u.\n",
			     rule->name, opcode, mat_a->cols);
			return false;
		}
		if (rule->op == DXIL::Op::LinAlgMatVecMulAdd)
		{
			auto *bias_vt = llvm::dyn_cast<llvm::VectorType>(instruction->getOperand(5)->getType());
			if (!bias_vt || !is_valid_linalg_llvm_scalar_type(bias_vt->getVectorElementType()) ||
			    bias_vt->getVectorNumElements() != mat_a->rows)
			{
				LOGE("Linear Algebra %s (opcode %u): bias vector must have length %u.\n",
				     rule->name, opcode, mat_a->rows);
				return false;
			}
		}
	}

	/* MatrixOuterProduct: vecA(M) x vecB(N) -> Thread-scope Acc(M x N). */
	if (rule->op == DXIL::Op::LinAlgMatrixOuterProduct)
	{
		uint32_t in_signed = 0;
		if (!get_constant_operand(instruction, 1, &in_signed) || in_signed > 1)
		{
			LOGE("Linear Algebra %s (opcode %u): isInputSigned must be a constant boolean.\n",
			     rule->name, opcode);
			return false;
		}
		auto *va = llvm::dyn_cast<llvm::VectorType>(instruction->getOperand(2)->getType());
		auto *vb = llvm::dyn_cast<llvm::VectorType>(instruction->getOperand(3)->getType());
		if (!va || !vb ||
		    !is_valid_linalg_llvm_scalar_type(va->getVectorElementType()) ||
		    !is_valid_linalg_llvm_scalar_type(vb->getVectorElementType()) ||
		    va->getVectorNumElements() != ret_mat->rows ||
		    vb->getVectorNumElements() != ret_mat->cols)
		{
			LOGE("Linear Algebra %s (opcode %u): vector operands must match output outer-product shape %ux%u.\n",
			     rule->name, opcode, ret_mat->rows, ret_mat->cols);
			return false;
		}
		if ((va->getVectorElementType()->isFloatingPointTy() || vb->getVectorElementType()->isFloatingPointTy()) &&
		    in_signed == 0)
		{
			LOGE("Linear Algebra %s (opcode %u): floating-point vectors require isInputSigned=true.\n",
			     rule->name, opcode);
			return false;
		}
	}

	/* MatrixAccumulateToDescriptor / MatrixAccumulateToMemory: atomic type support + Thread stride==0 + Wave/TG get_coordinate. */
	if (rule->op == DXIL::Op::LinAlgMatrixAccumulateToDescriptor ||
	    rule->op == DXIL::Op::LinAlgMatrixAccumulateToMemory)
	{
		const LinAlgMatrixType *mat = arg_mats[0];
		if (!linalg_component_supports_atomic_add(LinAlgComponentType(mat->component)))
		{
			LOGE("Linear Algebra %s (opcode %u): component type %u does not support atomic accumulate.\n",
			     rule->name, opcode, mat->component);
			return false;
		}
		if (rule->op == DXIL::Op::LinAlgMatrixAccumulateToDescriptor)
		{
			if (mat->scope == uint32_t(LinAlgMatrixScope::Thread))
			{
				uint32_t stride_val = 0;
				if (!get_constant_operand(instruction, 4, &stride_val) || stride_val != 0)
				{
					LOGE("Linear Algebra %s (opcode %u): thread-scope accumulate requires constant byteStride == 0.\n",
					     rule->name, opcode);
					return false;
				}
			}
			else if (!impl.options.coopmat1.get_coordinate)
			{
				LOGE("Linear Algebra %s (opcode %u): wave/thread-group accumulate requires get_coordinate support.\n",
				     rule->name, opcode);
				return false;
			}
		}
	}

	/* LinAlgConvert: matching logical element counts + feature gates. */
	if (rule->op == DXIL::Op::LinAlgConvert)
	{
		uint32_t src_interp = 0, dst_interp = 0;
		if (!get_constant_operand(instruction, 2, &src_interp) ||
		    !get_constant_operand(instruction, 3, &dst_interp))
		{
			LOGE("Linear Algebra %s (opcode %u): interpretation operands must be integer constants.\n",
			     rule->name, opcode);
			return false;
		}
		if (!linalg_component_feature_enabled(impl, src_interp, rule->name, opcode, true) ||
		    !linalg_component_feature_enabled(impl, dst_interp, rule->name, opcode, true))
		{
			return false;
		}
		uint32_t src_logical = 0, dst_logical = 0;
		if (!resolve_linalg_convert_packing(instruction->getOperand(1)->getType(),
		                                    LinAlgComponentType(src_interp),
		                                    instruction->getType(),
		                                    LinAlgComponentType(dst_interp),
		                                    &src_logical, &dst_logical))
		{
			LOGE("Linear Algebra %s (opcode %u): incompatible vector types or logical counts (%u vs %u).\n",
			     rule->name, opcode, src_logical, dst_logical);
			return false;
		}
	}

	/* VectorAccumulateToDescriptor: vector element type must support atomic add. */
	if (rule->op == DXIL::Op::LinAlgVectorAccumulateToDescriptor)
	{
		auto *vt = llvm::dyn_cast<llvm::VectorType>(instruction->getOperand(4)->getType());
		if (!vt || vt->getVectorNumElements() == 0 || vt->getVectorNumElements() > 1024)
		{
			LOGE("Linear Algebra %s (opcode %u): vector operand must be a non-empty vector.\n",
			     rule->name, opcode);
			return false;
		}
		const llvm::Type *et = vt->getVectorElementType();
		bool ok = et && (et->getTypeID() == llvm::Type::TypeID::FloatTyID ||
		                 et->getTypeID() == llvm::Type::TypeID::HalfTyID ||
		                 (et->isIntegerTy() && et->getIntegerBitWidth() == 32));
		if (!ok)
		{
			LOGE("Linear Algebra %s (opcode %u): vector element type does not support atomic accumulate.\n",
			     rule->name, opcode);
			return false;
		}
	}

	/* FillMatrix: isInputSigned must be a constant boolean and true for floating-point values. */
	if (rule->op == DXIL::Op::LinAlgFillMatrix)
	{
		uint32_t is_signed = 0;
		if (!get_constant_operand(instruction, 1, &is_signed))
		{
			LOGE("Linear Algebra %s (opcode %u): isInputSigned must be an integer constant.\n",
			     rule->name, opcode);
			return false;
		}
		const llvm::Value *val = instruction->getOperand(2);
		if (val && val->getType()->isFloatingPointTy() && is_signed == 0)
		{
			LOGE("Linear Algebra %s (opcode %u): floating-point fill value requires isInputSigned=true.\n",
			     rule->name, opcode);
			return false;
		}
	}

	/* Shader stage check: Wave and ThreadGroup matrix operations are compute-only in DXIL 1.10. */
	bool uses_wave_or_tg = has_scope &&
	                       (op_scope == uint32_t(LinAlgMatrixScope::Wave) ||
	                        op_scope == uint32_t(LinAlgMatrixScope::ThreadGroup));
	if (rule->compute_only_for_wave_tg && uses_wave_or_tg &&
	    impl.execution_model != spv::ExecutionModelGLCompute)
	{
		LOGE("Linear Algebra %s (opcode %u): wave/thread-group matrix operation is only legal in compute shaders.\n",
		     rule->name, opcode);
		return false;
	}

	/* Feature gate check for GetCoordinate. */
	if (rule->require_get_coordinate && !impl.options.coopmat1.get_coordinate)
	{
		LOGE("Linear Algebra %s (opcode %u) requires SPV_EXT_cooperative_matrix_maintenance1 get_coordinate support.\n",
		     rule->name, opcode);
		return false;
	}

	/* Layout legality check. */
	if (rule->layout_operand >= 0)
	{
		uint32_t layout = 0;
		if (!resolve_linalg_layout_constant(instruction->getOperand(unsigned(rule->layout_operand)), &layout))
		{
			LOGE("Linear Algebra %s (opcode %u): layout operand must be a compile-time constant.\n",
			     rule->name, opcode);
			return false;
		}

		uint32_t allowed_mask = (has_scope && op_scope == uint32_t(LinAlgMatrixScope::Thread))
		                            ? rule->thread_layout_mask
		                            : rule->wave_tg_layout_mask;
		if (layout > uint32_t(LinAlgMatrixLayout::OuterProductOptimalTranspose) ||
		    (allowed_mask & (1u << layout)) == 0)
		{
			LOGE("Linear Algebra %s (opcode %u): layout %u is not legal for this operation and scope.\n",
			     rule->name, opcode, layout);
			return false;
		}
	}

	/* Alignment legality check. */
	if (rule->align_operand >= 0)
	{
		uint32_t align = 0;
		if (!get_constant_operand(instruction, unsigned(rule->align_operand), &align) ||
		    align == 0 || (align & (align - 1)) != 0)
		{
			LOGE("Linear Algebra %s (opcode %u): alignment %u must be a non-zero power-of-two constant.\n",
			     rule->name, opcode, align);
			return false;
		}
		if (has_scope && op_scope == uint32_t(LinAlgMatrixScope::Thread) && (align % 128) != 0)
		{
			LOGE("Linear Algebra %s (opcode %u): thread-scope alignment %u must be a multiple of 128.\n",
			     rule->name, opcode, align);
			return false;
		}
	}

	/* Resource / pointer legality check. */
	if (rule->resource_rule != LinAlgResourceRule::None && rule->handle_operand >= 0)
	{
		const llvm::Value *res_val = instruction->getOperand(unsigned(rule->handle_operand));
		if (rule->resource_rule == LinAlgResourceRule::TgsmPointer)
		{
			auto *ptr_type = res_val ? llvm::dyn_cast<llvm::PointerType>(res_val->getType()) : nullptr;
			if (!ptr_type ||
			    DXIL::AddressSpace(ptr_type->getPointerAddressSpace()) != DXIL::AddressSpace::GroupShared)
			{
				LOGE("Linear Algebra %s (opcode %u): memory operand must be a groupshared (addrspace 3) pointer.\n",
				     rule->name, opcode);
				return false;
			}
		}
		else
		{
			spv::Id handle_id = impl.get_id_for_value(res_val);
			auto meta_itr = impl.handle_to_resource_meta.find(handle_id);
			if (meta_itr == impl.handle_to_resource_meta.end())
			{
				LOGE("Linear Algebra %s (opcode %u): resource handle has no metadata.\n", rule->name, opcode);
				return false;
			}
			const auto &meta = meta_itr->second;
			if (meta.kind != DXIL::ResourceKind::RawBuffer)
			{
				LOGE("Linear Algebra %s (opcode %u): resource must be a RawBuffer (ByteAddressBuffer / RWByteAddressBuffer).\n",
				     rule->name, opcode);
				return false;
			}
			if (rule->resource_rule == LinAlgResourceRule::RawBufferUavOnly &&
			    meta.physical_pointer_meta.nonwritable)
			{
				LOGE("Linear Algebra %s (opcode %u): store/accumulate requires a writable UAV (RWByteAddressBuffer), not an SRV.\n",
				     rule->name, opcode);
				return false;
			}
			if (rule->thread_requires_srv && has_scope &&
			    op_scope == uint32_t(LinAlgMatrixScope::Thread) &&
			    !meta.physical_pointer_meta.nonwritable)
			{
				LOGE("Linear Algebra %s (opcode %u): thread-scope load requires a read-only SRV (ByteAddressBuffer).\n",
				     rule->name, opcode);
				return false;
			}
		}
	}

	return true;
}

bool validate_linalg_instruction(Converter::Impl &impl, const llvm::CallInst *instruction, uint32_t opcode)
{
	if (!instruction)
	{
		LOGE("Linear Algebra opcode %u is translated with no instruction.\n", opcode);
		return false;
	}

	if (!impl.current_module)
	{
		LOGE("Linear Algebra opcode %u is translated with no module.\n", opcode);
		return false;
	}

	const LinAlgModuleTypes *types = impl.get_linalg_module_types();
	if (!types)
		return false;

	if (!validate_matrix_type(impl, *types, instruction->getType(), opcode))
		return false;

	unsigned count = instruction->getNumOperands();
	for (unsigned i = 1; i < count; i++)
	{
		auto *operand = instruction->getOperand(i);
		if (!operand)
			continue;
		if (!validate_matrix_type(impl, *types, operand->getType(), opcode))
			return false;
	}

	return validate_linalg_op(impl, instruction, opcode, *types);
}

static AccessTracking *find_linalg_access_tracking(Converter::Impl &impl, const llvm::Value *handle, bool is_write)
{
	if (!handle)
		return nullptr;

	auto uav_itr = impl.llvm_value_to_uav_resource_index_map.find(handle);
	if (uav_itr != impl.llvm_value_to_uav_resource_index_map.end())
		return &impl.uav_access_tracking[uav_itr->second];

	if (!is_write)
	{
		auto srv_itr = impl.llvm_value_to_srv_resource_index_map.find(handle);
		if (srv_itr != impl.llvm_value_to_srv_resource_index_map.end())
			return &impl.srv_access_tracking[srv_itr->second];
	}

	auto ann_itr = impl.llvm_annotate_handle_uses.find(handle);
	if (ann_itr != impl.llvm_annotate_handle_uses.end())
		return &ann_itr->second.tracking;

	return nullptr;
}

static bool linalg_copy_convert_needs_lds(const Converter::Impl &impl,
                                          const LinAlgMatrixType &src_mat,
                                          const LinAlgMatrixType &dst_mat,
                                          bool transpose)
{
	if (!impl.options.coopmat1.conversions)
		return transpose || src_mat.use != dst_mat.use;

	if (!transpose)
		return false;

	return !(src_mat.use == uint32_t(LinAlgMatrixUse::Accumulator) &&
	         (dst_mat.use == uint32_t(LinAlgMatrixUse::A) ||
	          dst_mat.use == uint32_t(LinAlgMatrixUse::B)));
}

static bool parse_linalg_matrix_type_for_analysis(Converter::Impl &impl, const llvm::Type *type,
                                                  LinAlgMatrixType *out)
{
	auto *st = matrix_struct_type(type);
	if (!st)
		return false;
	if (impl.current_module)
	{
		if (const LinAlgModuleTypes *types = impl.get_linalg_module_types())
		{
			if (const LinAlgMatrixType *mat = types->find(st))
			{
				*out = *mat;
				return true;
			}
		}
	}
	return linalg_matrix_type_from_name(st->getName().c_str(), out);
}

bool analyze_linalg_instruction(Converter::Impl &impl, const llvm::CallInst *instruction, uint32_t opcode)
{
	if (!impl.options.linear_algebra)
		return true;

	impl.shader_analysis.require_linalg = true;

	switch (DXIL::Op(opcode))
	{
	case DXIL::Op::LinAlgCopyConvertMatrix:
		if (instruction->getNumOperands() >= 3)
		{
			LinAlgMatrixType src_mat = {};
			LinAlgMatrixType dst_mat = {};
			uint32_t transpose_raw = 0;
			if (parse_linalg_matrix_type_for_analysis(impl, instruction->getOperand(1)->getType(), &src_mat) &&
			    parse_linalg_matrix_type_for_analysis(impl, instruction->getType(), &dst_mat) &&
			    get_constant_operand(instruction, 2, &transpose_raw) &&
			    linalg_copy_convert_needs_lds(impl, src_mat, dst_mat, transpose_raw != 0))
			{
				impl.shader_analysis.has_group_shared_access = true;
				if (src_mat.scope == uint32_t(LinAlgMatrixScope::Wave))
					impl.shader_analysis.require_subgroups = true;
			}
		}
		break;

	case DXIL::Op::LinAlgMatrixAccumulate:
		if (instruction->getNumOperands() >= 3 && !impl.options.coopmat1.conversions)
		{
			LinAlgMatrixType lhs_mat = {};
			LinAlgMatrixType rhs_mat = {};
			if (parse_linalg_matrix_type_for_analysis(impl, instruction->getOperand(1)->getType(), &lhs_mat) &&
			    parse_linalg_matrix_type_for_analysis(impl, instruction->getOperand(2)->getType(), &rhs_mat) &&
			    linalg_copy_convert_needs_lds(impl, rhs_mat, lhs_mat, false))
			{
				impl.shader_analysis.has_group_shared_access = true;
				if (rhs_mat.scope == uint32_t(LinAlgMatrixScope::Wave))
					impl.shader_analysis.require_subgroups = true;
			}
		}
		break;

	case DXIL::Op::LinAlgMatrixLoadFromDescriptor:
		if (instruction->getNumOperands() > 1)
		{
			if (auto *tracking = find_linalg_access_tracking(impl, instruction->getOperand(1), false))
			{
				tracking->has_read = true;
				LinAlgMatrixType mat = {};
				if (parse_linalg_matrix_type_for_analysis(impl, instruction->getType(), &mat) &&
				    mat.scope == uint32_t(LinAlgMatrixScope::Thread))
				{
					tracking->add_accessed_vecsize(RawType::Integer, RawWidth::B32, 1);
					if (linalg_component_byte_size(LinAlgComponentType(mat.component)) == 1)
						tracking->add_accessed_vecsize(RawType::Integer, RawWidth::B8, 1);
				}
				else
				{
					tracking->add_accessed_vecsize(RawType::Integer, RawWidth::B8, 1);
				}
			}
		}
		break;

	case DXIL::Op::LinAlgMatrixStoreToDescriptor:
		impl.shader_analysis.has_side_effects = true;
		if (instruction->getNumOperands() > 2)
		{
			if (auto *tracking = find_linalg_access_tracking(impl, instruction->getOperand(2), true))
			{
				tracking->has_written = true;
				tracking->add_accessed_vecsize(RawType::Integer, RawWidth::B8, 1);
			}
		}
		break;

	case DXIL::Op::LinAlgMatrixAccumulateToDescriptor:
		impl.shader_analysis.has_side_effects = true;
		if (instruction->getNumOperands() > 2)
		{
			if (auto *tracking = find_linalg_access_tracking(impl, instruction->getOperand(2), true))
			{
				tracking->has_read = true;
				tracking->has_written = true;
				tracking->has_atomic = true;
				LinAlgMatrixType mat = {};
				if (parse_linalg_matrix_type_for_analysis(impl, instruction->getOperand(1)->getType(), &mat))
				{
					if (LinAlgComponentType(mat.component) == LinAlgComponentType::F32)
						tracking->add_accessed_vecsize(RawType::Float, RawWidth::B32, 1);
					else if (LinAlgComponentType(mat.component) == LinAlgComponentType::F16)
						tracking->add_accessed_vecsize(RawType::Float, RawWidth::B16, 1);
					else
						tracking->add_accessed_vecsize(RawType::Integer, RawWidth::B32, 1);
				}
				else
				{
					tracking->add_accessed_vecsize(RawType::Integer, RawWidth::B32, 1);
				}
			}
		}
		break;

	case DXIL::Op::LinAlgVectorAccumulateToDescriptor:
		impl.shader_analysis.has_side_effects = true;
		if (instruction->getNumOperands() > 4)
		{
			if (auto *tracking = find_linalg_access_tracking(impl, instruction->getOperand(1), true))
			{
				tracking->has_read = true;
				tracking->has_written = true;
				tracking->has_atomic = true;
				auto *vt = llvm::dyn_cast<llvm::VectorType>(instruction->getOperand(4)->getType());
				const llvm::Type *et = vt ? vt->getVectorElementType() : nullptr;
				if (et && et->getTypeID() == llvm::Type::TypeID::FloatTyID)
					tracking->add_accessed_vecsize(RawType::Float, RawWidth::B32, 1);
				else if (et && et->getTypeID() == llvm::Type::TypeID::HalfTyID)
					tracking->add_accessed_vecsize(RawType::Float, RawWidth::B16, 1);
				else
					tracking->add_accessed_vecsize(RawType::Integer, RawWidth::B32, 1);
			}
		}
		break;

	case DXIL::Op::LinAlgMatrixLoadFromMemory:
		impl.shader_analysis.has_group_shared_access = true;
		break;

	case DXIL::Op::LinAlgMatrixStoreToMemory:
	case DXIL::Op::LinAlgMatrixAccumulateToMemory:
		impl.shader_analysis.has_group_shared_access = true;
		impl.shader_analysis.has_side_effects = true;
		break;

	default:
		break;
	}

	return true;
}

static bool is_valid_linalg_llvm_scalar_type(const llvm::Type *ty)
{
	return ty && (ty->isFloatingPointTy() || (ty->isIntegerTy() && ty->getIntegerBitWidth() > 1));
}

/* Converts a DXIL scalar value (already lowered by get_id_for_value) to the exact SPIR-V scalar type
 * of a cooperative matrix component. Handles signedness, integer width, promoted sub-32-bit integers,
 * non-native FP16 promotion, and BFloat16/FP8 conversion rules. */
static spv::Id convert_dxil_scalar_to_linalg_component(Converter::Impl &impl, spv::Id src_id,
                                                       const llvm::Type *src_llvm_type,
                                                       bool src_is_signed,
                                                       LinAlgComponentType dst_comp)
{
	if (!src_id || !is_valid_linalg_llvm_scalar_type(src_llvm_type))
	{
		LOGE("Linear Algebra scalar conversion: invalid source LLVM scalar value or type.\n");
		return 0;
	}

	auto &builder = impl.builder();
	spv::Id dst_type_id = get_linalg_scalar_type_id(impl, uint32_t(dst_comp));
	if (!dst_type_id)
		return 0;

	spv::Id src_spv_type_id = impl.get_type_id(src_llvm_type);
	bool src_is_float = src_llvm_type->isFloatingPointTy();
	bool dst_is_float = linalg_component_is_float(dst_comp);

	/* When a sub-32-bit integer (e.g. i8 or non-native i16) was promoted to a wider SPIR-V integer,
	 * normalize its high bits according to src_is_signed before any conversion or passthrough. */
	if (!src_is_float)
	{
		unsigned llvm_bits = src_llvm_type->getIntegerBitWidth();
		unsigned src_bits = unsigned(builder.getScalarTypeWidth(src_spv_type_id));
		if (llvm_bits < src_bits)
		{
			auto *extract = impl.allocate(
			    src_is_signed ? spv::OpBitFieldSExtract : spv::OpBitFieldUExtract, src_spv_type_id);
			extract->add_id(src_id);
			extract->add_id(builder.makeUintConstant(0));
			extract->add_id(builder.makeUintConstant(llvm_bits));
			impl.add(extract);
			src_id = extract->id;
		}
	}

	if (src_spv_type_id == dst_type_id)
		return src_id;

	if (src_is_float && dst_is_float)
	{
		auto *conv = impl.allocate(spv::OpFConvert, dst_type_id);
		conv->add_id(src_id);
		impl.add(conv);
		return conv->id;
	}

	if (!src_is_float && dst_is_float)
	{
		/* BFloat16 and FP8 do not support OpConvertSToF/UToF directly in SPIR-V; route via f32. */
		spv::Id int_to_float_type = linalg_component_is_non_ieee_float(dst_comp)
		                                ? builder.makeFloatType(32)
		                                : dst_type_id;
		auto *conv = impl.allocate(src_is_signed ? spv::OpConvertSToF : spv::OpConvertUToF, int_to_float_type);
		conv->add_id(src_id);
		impl.add(conv);
		spv::Id result_id = conv->id;

		if (int_to_float_type != dst_type_id)
		{
			auto *fconv = impl.allocate(spv::OpFConvert, dst_type_id);
			fconv->add_id(result_id);
			impl.add(fconv);
			result_id = fconv->id;
		}
		return result_id;
	}

	if (src_is_float && !dst_is_float)
	{
		bool dst_signed = linalg_component_is_signed_int(dst_comp);
		auto *conv = impl.allocate(dst_signed ? spv::OpConvertFToS : spv::OpConvertFToU, dst_type_id);
		conv->add_id(src_id);
		impl.add(conv);
		return conv->id;
	}

	/* Integer -> Integer. In dxil-spirv, DXIL integer SSA values always have unsigned SPIR-V type. */
	unsigned src_bits = unsigned(builder.getScalarTypeWidth(src_spv_type_id));
	unsigned dst_bits = linalg_component_byte_size(dst_comp) * 8;
	bool dst_signed = linalg_component_is_signed_int(dst_comp);

	spv::Id cur_id = src_id;
	bool cur_signed = false;

	if (src_bits != dst_bits)
	{
		if (src_is_signed)
		{
			spv::Id s_dst_type = builder.makeIntType(int(dst_bits));
			auto *conv = impl.allocate(spv::OpSConvert, s_dst_type);
			conv->add_id(cur_id);
			impl.add(conv);
			cur_id = conv->id;
			cur_signed = true;
		}
		else
		{
			spv::Id u_dst_type = builder.makeUintType(int(dst_bits));
			auto *conv = impl.allocate(spv::OpUConvert, u_dst_type);
			conv->add_id(cur_id);
			impl.add(conv);
			cur_id = conv->id;
			cur_signed = false;
		}
	}

	if (cur_signed != dst_signed)
	{
		auto *cast = impl.allocate(spv::OpBitcast, dst_type_id);
		cast->add_id(cur_id);
		impl.add(cast);
		cur_id = cast->id;
	}

	return cur_id;
}

/* Converts a cooperative matrix element scalar back to the DXIL instruction result type
 * (handling non-native FP16 promotion and signed->unsigned integer bitcast). */
static spv::Id convert_linalg_component_to_dxil_scalar(Converter::Impl &impl, spv::Id elem_id,
                                                       LinAlgComponentType src_comp,
                                                       const llvm::Type *dst_llvm_type)
{
	if (!is_valid_linalg_llvm_scalar_type(dst_llvm_type))
	{
		LOGE("Linear Algebra GetElement: invalid destination LLVM scalar type.\n");
		return 0;
	}

	auto &builder = impl.builder();
	spv::Id src_type_id = get_linalg_scalar_type_id(impl, uint32_t(src_comp));
	spv::Id dst_type_id = impl.get_type_id(dst_llvm_type);
	if (!src_type_id || !dst_type_id)
		return 0;

	if (src_type_id == dst_type_id)
		return elem_id;

	bool src_is_float = linalg_component_is_float(src_comp);
	bool dst_is_float = dst_llvm_type->isFloatingPointTy();

	if (src_is_float && dst_is_float)
	{
		auto *conv = impl.allocate(spv::OpFConvert, dst_type_id);
		conv->add_id(elem_id);
		impl.add(conv);
		return conv->id;
	}

	if (!src_is_float && !dst_is_float)
	{
		unsigned src_bits = linalg_component_byte_size(src_comp) * 8;
		unsigned dst_bits = unsigned(builder.getScalarTypeWidth(dst_type_id));
		bool src_signed = linalg_component_is_signed_int(src_comp);

		spv::Id cur_id = elem_id;
		bool cur_signed = src_signed;

		if (src_bits != dst_bits)
		{
			if (src_signed)
			{
				spv::Id s_dst_type = builder.makeIntType(int(dst_bits));
				auto *conv = impl.allocate(spv::OpSConvert, s_dst_type);
				conv->add_id(cur_id);
				impl.add(conv);
				cur_id = conv->id;
				cur_signed = true;
			}
			else
			{
				auto *conv = impl.allocate(spv::OpUConvert, dst_type_id);
				conv->add_id(cur_id);
				impl.add(conv);
				cur_id = conv->id;
				cur_signed = false;
			}
		}

		if (cur_signed)
		{
			auto *cast = impl.allocate(spv::OpBitcast, dst_type_id);
			cast->add_id(cur_id);
			impl.add(cast);
			cur_id = cast->id;
		}
		return cur_id;
	}

	LOGE("Linear Algebra GetElement: incompatible matrix component %u for return type.\n", uint32_t(src_comp));
	return 0;
}

static uint32_t align_up_u32(uint32_t value, uint32_t alignment)
{
	return (value + alignment - 1u) & ~(alignment - 1u);
}

/* Matches vkd3d_linear_algebra_layout.h (VKD3D_LINEAR_ALGEBRA_MATRIX_ALIGNMENT = 16). */
static bool resolve_descriptor_layout_and_stride(Converter::Impl &impl,
                                                 const LinAlgMatrixType &mat,
                                                 LinAlgMatrixLayout layout,
                                                 const llvm::Value *stride_val,
                                                 spv::CooperativeMatrixLayout *out_spv_layout,
                                                 spv::Id *out_stride_id)
{
	auto &builder = impl.builder();
	uint32_t elem_bytes = linalg_component_byte_size(LinAlgComponentType(mat.component));
	if (elem_bytes == 0)
	{
		LOGE("Linear Algebra descriptor operation: unsupported matrix component %u.\n", mat.component);
		return false;
	}
	constexpr uint32_t kOptimalAlignment = 16u;

	switch (layout)
	{
	case LinAlgMatrixLayout::RowMajor:
		*out_spv_layout = spv::CooperativeMatrixLayoutRowMajorKHR;
		*out_stride_id = impl.get_id_for_value(stride_val);
		return true;

	case LinAlgMatrixLayout::ColMajor:
		*out_spv_layout = spv::CooperativeMatrixLayoutColumnMajorKHR;
		*out_stride_id = impl.get_id_for_value(stride_val);
		return true;

	case LinAlgMatrixLayout::MulOptimal:
	case LinAlgMatrixLayout::OuterProductOptimal:
	case LinAlgMatrixLayout::MulOptimalTranspose:
	case LinAlgMatrixLayout::OuterProductOptimalTranspose:
	{
		bool transposed = (layout == LinAlgMatrixLayout::MulOptimalTranspose ||
		                   layout == LinAlgMatrixLayout::OuterProductOptimalTranspose);
		uint32_t elems = transposed ? mat.rows : mat.cols;
		if (elems == 0 || elems > UINT32_MAX / elem_bytes)
		{
			LOGE("Linear Algebra descriptor operation: optimal layout stride overflows uint32.\n");
			return false;
		}
		uint32_t raw = elems * elem_bytes;
		uint32_t aligned = align_up_u32(raw, kOptimalAlignment);
		if (aligned < raw || aligned == 0)
		{
			LOGE("Linear Algebra descriptor operation: aligned optimal stride overflows uint32.\n");
			return false;
		}
		*out_spv_layout = transposed ? spv::CooperativeMatrixLayoutColumnMajorKHR
		                             : spv::CooperativeMatrixLayoutRowMajorKHR;
		*out_stride_id = builder.makeUintConstant(aligned);
		return true;
	}
	}

	return false;
}

struct LinAlgDescriptorChain
{
	spv::Id ptr_id = 0;
	uint32_t alignment = 0;
	ReferenceVkMemoryModel vkmm = {};
};

static bool build_linalg_descriptor_access_chain(Converter::Impl &impl,
                                                 const llvm::Value *handle_val,
                                                 const llvm::Value *offset_val,
                                                 uint32_t align_bytes,
                                                 LinAlgDescriptorChain *out_chain)
{
	auto &builder = impl.builder();
	spv::Id handle_id = impl.get_id_for_value(handle_val);
	auto meta_itr = impl.handle_to_resource_meta.find(handle_id);
	if (meta_itr == impl.handle_to_resource_meta.end())
	{
		LOGE("Linear Algebra descriptor operation: missing resource metadata.\n");
		return false;
	}

	const auto &meta = meta_itr->second;
	spv::Id offset_id = impl.get_id_for_value(offset_val);

	*out_chain = {};
	out_chain->vkmm = meta.vkmm;
	if (impl.execution_mode_meta.memory_model == spv::MemoryModelVulkan)
		out_chain->vkmm.non_private = true;

	if (meta.storage == spv::StorageClassStorageBuffer)
	{
		spv::Id buffer_id = get_buffer_alias_handle(impl, meta, handle_id, RawType::Integer, RawWidth::B8, 1);
		if (!buffer_id)
		{
			LOGE("Linear Algebra descriptor operation: failed to resolve 8-bit SSBO alias.\n");
			return false;
		}

		auto *chain = impl.allocate(spv::OpAccessChain,
		                            builder.makePointer(spv::StorageClassStorageBuffer, builder.makeUintType(8)));
		chain->add_id(buffer_id);
		chain->add_id(builder.makeUintConstant(0));
		chain->add_id(offset_id);
		impl.add(chain);

		out_chain->ptr_id = chain->id;
		out_chain->alignment = align_bytes;
		return true;
	}

	if (meta.storage == spv::StorageClassPhysicalStorageBuffer)
	{
		if (!impl.linalg.u8_array_bda_type)
		{
			impl.linalg.u8_array_bda_type = builder.makeRuntimeArray(builder.makeUintType(8));
			builder.addDecoration(impl.linalg.u8_array_bda_type, spv::DecorationArrayStride, 1);
		}

		auto *cast = impl.allocate(spv::OpBitcast,
		                           builder.makePointer(spv::StorageClassPhysicalStorageBuffer,
		                                               impl.linalg.u8_array_bda_type));
		cast->add_id(handle_id);
		impl.add(cast);

		auto *chain = impl.allocate(spv::OpAccessChain,
		                            builder.makePointer(spv::StorageClassPhysicalStorageBuffer,
		                                                builder.makeUintType(8)));
		chain->add_id(cast->id);
		chain->add_id(offset_id);
		impl.add(chain);

		out_chain->ptr_id = chain->id;
		out_chain->alignment = align_bytes ? align_bytes : 4u;
		return true;
	}

	LOGE("Linear Algebra descriptor operation: unsupported buffer storage class %u.\n",
	     unsigned(meta.storage));
	return false;
}

static bool extract_gep_operands(const llvm::Value *ptr, const llvm::Value **out_base,
                                 Vector<const llvm::Value *> &out_indices)
{
	if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(ptr))
	{
		*out_base = gep->getOperand(0);
		for (unsigned i = 1; i < gep->getNumOperands(); i++)
			out_indices.push_back(gep->getOperand(i));
		return true;
	}

	if (auto *ce = llvm::dyn_cast<llvm::ConstantExpr>(ptr))
	{
		if (ce->getOpcode() == llvm::Instruction::GetElementPtr)
		{
			*out_base = ce->getOperand(0);
			for (unsigned i = 1; i < ce->getNumOperands(); i++)
				out_indices.push_back(ce->getOperand(i));
			return true;
		}
	}

	return false;
}

static const llvm::GlobalVariable *find_tgsm_root_global(const llvm::Value *val)
{
	while (val)
	{
		if (auto *gv = llvm::dyn_cast<llvm::GlobalVariable>(val))
			return gv;
		if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(val))
		{
			val = gep->getOperand(0);
			continue;
		}
		if (auto *ce = llvm::dyn_cast<llvm::ConstantExpr>(val))
		{
			if (ce->getOpcode() == llvm::Instruction::GetElementPtr)
			{
				val = ce->getOperand(0);
				continue;
			}
		}
		break;
	}
	return nullptr;
}

static spv::Id get_tgsm_element_spv_type(Converter::Impl &impl, const llvm::Value *root_val,
                                         const llvm::Type *elem_type)
{
	const llvm::GlobalVariable *gv = find_tgsm_root_global(root_val);
	if (gv && impl.group_shared_raw_u32.count(gv))
		return impl.build_equivalent_u32_raw_type(elem_type);
	return impl.get_type_id(elem_type);
}

static spv::Id get_u32_index_id(Converter::Impl &impl, const llvm::Value *val)
{
	if (!val || !val->getType()->isIntegerTy() || val->getType()->getIntegerBitWidth() <= 1)
	{
		LOGE("Linear Algebra memory operation: GEP/offset index must be a scalar integer.\n");
		return 0;
	}

	auto &builder = impl.builder();
	spv::Id id = impl.get_id_for_value(val);
	spv::Id ty_id = impl.get_type_id(val->getType());
	if (builder.getScalarTypeWidth(ty_id) != 32)
	{
		auto *conv = impl.allocate(spv::OpUConvert, builder.makeUintType(32));
		conv->add_id(id);
		impl.add(conv);
		return conv->id;
	}
	return id;
}

static uint32_t tgsm_spv_element_byte_size(const spv::Builder &builder, spv::Id elem_spv_type)
{
	if (!elem_spv_type)
		return 0;
	if (builder.isVectorType(elem_spv_type))
		return (unsigned(builder.getScalarTypeWidth(elem_spv_type)) / 8u) *
		       unsigned(builder.getNumTypeComponents(elem_spv_type));
	if (builder.isScalarType(elem_spv_type))
		return unsigned(builder.getScalarTypeWidth(elem_spv_type)) / 8u;
	return 0;
}

static bool scale_tgsm_const_count(uint64_t raw, uint32_t mat_elem_bytes,
                                   uint32_t storage_elem_bytes, uint64_t *out_scaled)
{
	if (mat_elem_bytes == 0 || storage_elem_bytes == 0)
		return false;
	if (storage_elem_bytes == mat_elem_bytes)
	{
		*out_scaled = raw;
		return true;
	}
	if (storage_elem_bytes > mat_elem_bytes)
	{
		if ((storage_elem_bytes % mat_elem_bytes) != 0)
			return false;
		uint32_t ratio = storage_elem_bytes / mat_elem_bytes;
		if ((raw % ratio) != 0)
		{
			LOGE("Linear Algebra memory operation: groupshared offset/stride %llu is not aligned to %u-byte storage elements.\n",
			     static_cast<unsigned long long>(raw), storage_elem_bytes);
			return false;
		}
		*out_scaled = raw / ratio;
		return true;
	}
	if ((mat_elem_bytes % storage_elem_bytes) != 0)
		return false;
	uint32_t ratio = mat_elem_bytes / storage_elem_bytes;
	if (raw > UINT32_MAX / ratio)
	{
		LOGE("Linear Algebra memory operation: scaled groupshared offset/stride overflows uint32.\n");
		return false;
	}
	*out_scaled = raw * ratio;
	return true;
}

static spv::Id scale_tgsm_matrix_count_to_storage(Converter::Impl &impl,
                                                  const llvm::Value *val,
                                                  uint32_t mat_elem_bytes,
                                                  uint32_t storage_elem_bytes)
{
	auto &builder = impl.builder();
	if (auto *ci = llvm::dyn_cast<llvm::ConstantInt>(val))
	{
		uint64_t scaled = 0;
		if (!scale_tgsm_const_count(ci->getUniqueInteger().getZExtValue(),
		                            mat_elem_bytes, storage_elem_bytes, &scaled) ||
		    scaled > UINT32_MAX)
			return 0;
		return builder.makeUintConstant(uint32_t(scaled));
	}

	spv::Id id = get_u32_index_id(impl, val);
	if (!id)
		return 0;
	if (mat_elem_bytes == storage_elem_bytes)
		return id;

	spv::Id u32_type = builder.makeUintType(32);
	if (storage_elem_bytes > mat_elem_bytes)
	{
		if ((storage_elem_bytes % mat_elem_bytes) != 0)
			return 0;
		uint32_t ratio = storage_elem_bytes / mat_elem_bytes;
		if ((ratio & (ratio - 1u)) == 0u)
		{
			uint32_t shift = 0;
			while ((1u << shift) < ratio)
				shift++;
			auto *shr = impl.allocate(spv::OpShiftRightLogical, u32_type);
			shr->add_id(id);
			shr->add_id(builder.makeUintConstant(shift));
			impl.add(shr);
			return shr->id;
		}
		auto *div = impl.allocate(spv::OpUDiv, u32_type);
		div->add_id(id);
		div->add_id(builder.makeUintConstant(ratio));
		impl.add(div);
		return div->id;
	}

	if ((mat_elem_bytes % storage_elem_bytes) != 0)
		return 0;
	uint32_t ratio = mat_elem_bytes / storage_elem_bytes;
	if ((ratio & (ratio - 1u)) == 0u)
	{
		uint32_t shift = 0;
		while ((1u << shift) < ratio)
			shift++;
		auto *shl = impl.allocate(spv::OpShiftLeftLogical, u32_type);
		shl->add_id(id);
		shl->add_id(builder.makeUintConstant(shift));
		impl.add(shl);
		return shl->id;
	}
	auto *mul = impl.allocate(spv::OpIMul, u32_type);
	mul->add_id(id);
	mul->add_id(builder.makeUintConstant(ratio));
	impl.add(mul);
	return mul->id;
}

static spv::Id build_linalg_tgsm_access_chain(Converter::Impl &impl,
                                              const llvm::Value *memory_val,
                                              const llvm::Value *offset_val,
                                              uint32_t mat_elem_bytes,
                                              uint32_t *out_storage_elem_bytes)
{
	auto &builder = impl.builder();
	auto *ptr_type = llvm::dyn_cast<llvm::PointerType>(memory_val->getType());
	if (!ptr_type || mat_elem_bytes == 0)
		return 0;

	const llvm::Type *pointee_type = ptr_type->getPointerElementType();
	auto *const_off = llvm::dyn_cast<llvm::ConstantInt>(offset_val);
	bool zero_offset = const_off && const_off->getUniqueInteger().getZExtValue() == 0;

	/* Direct array pointer [N x T] addrspace(3)* */
	if (auto *arr_type = llvm::dyn_cast<llvm::ArrayType>(pointee_type))
	{
		spv::Id elem_spv_type = get_tgsm_element_spv_type(impl, memory_val, arr_type->getArrayElementType());
		uint32_t storage_elem_bytes = tgsm_spv_element_byte_size(builder, elem_spv_type);
		if (storage_elem_bytes == 0)
			return 0;
		spv::Id off_id = scale_tgsm_matrix_count_to_storage(impl, offset_val, mat_elem_bytes, storage_elem_bytes);
		if (!off_id)
			return 0;
		if (out_storage_elem_bytes)
			*out_storage_elem_bytes = storage_elem_bytes;
		auto *chain = impl.allocate(spv::OpInBoundsAccessChain,
		                            builder.makePointer(spv::StorageClassWorkgroup, elem_spv_type));
		chain->add_id(impl.get_id_for_value(memory_val));
		chain->add_id(off_id);
		impl.add(chain);
		return chain->id;
	}

	spv::Id direct_elem_spv_type = get_tgsm_element_spv_type(impl, memory_val, pointee_type);
	uint32_t direct_storage_bytes = tgsm_spv_element_byte_size(builder, direct_elem_spv_type);

	/* Scalar/vector element pointer with zero offset and already-emitted instruction GEP: reuse directly. */
	if (zero_offset && !llvm::isa<llvm::ConstantExpr>(memory_val))
	{
		if (direct_storage_bytes == 0)
			return 0;
		if (out_storage_elem_bytes)
			*out_storage_elem_bytes = direct_storage_bytes;
		return impl.get_id_for_value(memory_val);
	}

	/* Unwrap GEP / ConstantExpr GEP back to the enclosing array so we can fold/add element offset. */
	const llvm::Value *gep_base = nullptr;
	Vector<const llvm::Value *> indices;
	if (!extract_gep_operands(memory_val, &gep_base, indices) || indices.size() < 2)
	{
		if (zero_offset)
		{
			if (direct_storage_bytes == 0)
				return 0;
			if (out_storage_elem_bytes)
				*out_storage_elem_bytes = direct_storage_bytes;
			return impl.get_id_for_value(memory_val);
		}
		LOGE("Linear Algebra memory operation: non-zero offset requires a groupshared array GEP.\n");
		return 0;
	}

	auto *first_idx = llvm::dyn_cast<llvm::ConstantInt>(indices[0]);
	if (!first_idx || first_idx->getUniqueInteger().getZExtValue() != 0)
	{
		LOGE("Linear Algebra memory operation: first GEP index must be constant 0.\n");
		return 0;
	}

	/* Walk the base type down to the container of the last index to verify it is an array. */
	auto *base_ptr_type = llvm::dyn_cast<llvm::PointerType>(gep_base->getType());
	if (!base_ptr_type)
		return 0;
	const llvm::Type *cur_type = base_ptr_type->getPointerElementType();
	for (size_t i = 1; i + 1 < indices.size(); i++)
	{
		if (auto *at = llvm::dyn_cast<llvm::ArrayType>(cur_type))
			cur_type = at->getArrayElementType();
		else if (auto *st = llvm::dyn_cast<llvm::StructType>(cur_type))
		{
			auto *field_ci = llvm::dyn_cast<llvm::ConstantInt>(indices[i]);
			if (!field_ci)
				return 0;
			uint64_t field_idx = field_ci->getUniqueInteger().getZExtValue();
			if (field_idx >= st->getStructNumElements())
			{
				LOGE("Linear Algebra memory operation: struct GEP field index out of bounds.\n");
				return 0;
			}
			cur_type = st->getStructElementType(unsigned(field_idx));
		}
		else
			return 0;
	}

	if (!llvm::isa<llvm::ArrayType>(cur_type))
	{
		if (zero_offset)
		{
			if (direct_storage_bytes == 0)
				return 0;
			if (out_storage_elem_bytes)
				*out_storage_elem_bytes = direct_storage_bytes;
			return impl.get_id_for_value(memory_val);
		}
		LOGE("Linear Algebra memory operation: non-zero offset requires indexing into a groupshared array.\n");
		return 0;
	}

	spv::Id elem_spv_type = get_tgsm_element_spv_type(impl, gep_base, pointee_type);
	uint32_t storage_elem_bytes = tgsm_spv_element_byte_size(builder, elem_spv_type);
	if (storage_elem_bytes == 0)
		return 0;
	if (out_storage_elem_bytes)
		*out_storage_elem_bytes = storage_elem_bytes;

	const llvm::Value *last_idx = indices.back();
	auto *last_ci = llvm::dyn_cast<llvm::ConstantInt>(last_idx);
	spv::Id final_idx_id = 0;

	if (last_ci && const_off)
	{
		uint64_t base_u64 = last_ci->getUniqueInteger().getZExtValue();
		uint64_t off_u64 = 0;
		if (!scale_tgsm_const_count(const_off->getUniqueInteger().getZExtValue(),
		                            mat_elem_bytes, storage_elem_bytes, &off_u64))
			return 0;
		if (base_u64 > UINT32_MAX || off_u64 > UINT32_MAX || base_u64 > UINT32_MAX - off_u64)
		{
			LOGE("Linear Algebra memory operation: groupshared element offset overflows uint32.\n");
			return 0;
		}
		final_idx_id = builder.makeUintConstant(uint32_t(base_u64 + off_u64));
	}
	else if (last_ci && last_ci->getUniqueInteger().getZExtValue() == 0)
	{
		final_idx_id = scale_tgsm_matrix_count_to_storage(impl, offset_val, mat_elem_bytes, storage_elem_bytes);
		if (!final_idx_id)
			return 0;
	}
	else if (zero_offset)
	{
		final_idx_id = get_u32_index_id(impl, last_idx);
		if (!final_idx_id)
			return 0;
	}
	else
	{
		spv::Id last_u32 = get_u32_index_id(impl, last_idx);
		spv::Id off_u32 = scale_tgsm_matrix_count_to_storage(impl, offset_val, mat_elem_bytes, storage_elem_bytes);
		if (!last_u32 || !off_u32)
			return 0;
		auto *add_op = impl.allocate(spv::OpIAdd, builder.makeUintType(32));
		add_op->add_id(last_u32);
		add_op->add_id(off_u32);
		impl.add(add_op);
		final_idx_id = add_op->id;
	}

	auto *chain = impl.allocate(spv::OpInBoundsAccessChain,
	                            builder.makePointer(spv::StorageClassWorkgroup, elem_spv_type));
	chain->add_id(impl.get_id_for_value(gep_base));
	for (size_t i = 1; i + 1 < indices.size(); i++)
		chain->add_id(impl.get_id_for_value(indices[i]));
	chain->add_id(final_idx_id);
	impl.add(chain);
	return chain->id;
}

static bool emit_linalg_fill_matrix(Converter::Impl &impl, const llvm::CallInst *instruction,
                                    const LinAlgModuleTypes &types)
{
	const LinAlgMatrixType *mat = types.find(instruction->getType());
	if (!mat)
		return false;

	uint32_t is_signed = 0;
	if (!get_constant_operand(instruction, 1, &is_signed))
		return false;

	const llvm::Value *scalar_val = instruction->getOperand(2);
	spv::Id scalar_id = convert_dxil_scalar_to_linalg_component(
	    impl, impl.get_id_for_value(scalar_val), scalar_val->getType(),
	    is_signed != 0, LinAlgComponentType(mat->component));
	if (!scalar_id)
		return false;

	spv::Id mat_type_id = impl.get_type_id(instruction->getType());
	if (!mat_type_id)
		return false;

	auto *op = impl.allocate(spv::OpCompositeConstruct, instruction, mat_type_id);
	op->add_id(scalar_id);
	impl.add(op);
	return true;
}

static spv::Id get_or_create_linalg_bda_array_type(Converter::Impl &impl, spv::Id elem_type_id, uint32_t elem_bytes)
{
	auto itr = impl.linalg.bda_array_types.find(elem_type_id);
	if (itr != impl.linalg.bda_array_types.end())
		return itr->second;

	auto &builder = impl.builder();
	spv::Id arr_type = builder.makeRuntimeArray(elem_type_id);
	builder.addDecoration(arr_type, spv::DecorationArrayStride, int(elem_bytes));
	impl.linalg.bda_array_types[elem_type_id] = arr_type;
	return arr_type;
}

static bool emit_linalg_load_from_descriptor(Converter::Impl &impl, const llvm::CallInst *instruction,
                                             const LinAlgModuleTypes &types)
{
	const LinAlgMatrixType *mat = types.find(instruction->getType());
	if (!mat)
		return false;

	uint32_t layout_raw = 0;
	uint32_t align_bytes = 0;
	if (!resolve_linalg_layout_constant(instruction->getOperand(4), &layout_raw) ||
	    !get_constant_operand(instruction, 5, &align_bytes))
		return false;

	spv::Id mat_type_id = impl.get_type_id(instruction->getType());
	if (!mat_type_id)
		return false;

	spv::CooperativeMatrixLayout spv_layout = spv::CooperativeMatrixLayoutRowMajorKHR;
	spv::Id stride_id = 0;
	if (!resolve_descriptor_layout_and_stride(impl, *mat, LinAlgMatrixLayout(layout_raw),
	                                          instruction->getOperand(3), &spv_layout, &stride_id))
		return false;

	/* Thread-scope use=A matrix: record lightweight descriptor view for 336/337, never ScopeInvocation. */
	if (mat->scope == uint32_t(LinAlgMatrixScope::Thread))
	{
		spv::Id offset_id = impl.get_id_for_value(instruction->getOperand(2));
		LinAlgThreadMatrixView view = {};
		view.handle_val = instruction->getOperand(1);
		view.byte_offset_id = offset_id;
		view.byte_stride_id = stride_id;
		view.layout = LinAlgMatrixLayout(layout_raw);
		view.alignment = align_bytes;
		if (view.layout == LinAlgMatrixLayout::MulOptimal ||
		    view.layout == LinAlgMatrixLayout::MulOptimalTranspose ||
		    view.layout == LinAlgMatrixLayout::OuterProductOptimal ||
		    view.layout == LinAlgMatrixLayout::OuterProductOptimalTranspose)
		{
			view.stride_aligned4 = true;
		}
		else if (auto *ci = llvm::dyn_cast<llvm::ConstantInt>(instruction->getOperand(3)))
		{
			view.stride_aligned4 = (ci->getUniqueInteger().getZExtValue() % 4u) == 0u;
		}
		view.mat = *mat;
		impl.linalg.thread_matrix_views[instruction] = view;

		auto *ctor = impl.allocate(spv::OpCompositeConstruct, instruction, mat_type_id);
		ctor->add_id(offset_id);
		ctor->add_id(stride_id);
		impl.add(ctor);
		return true;
	}

	LinAlgDescriptorChain chain = {};
	if (!build_linalg_descriptor_access_chain(impl, instruction->getOperand(1),
	                                          instruction->getOperand(2), align_bytes, &chain))
		return false;

	auto &builder = impl.builder();
	auto *load = impl.allocate(spv::OpCooperativeMatrixLoadKHR, instruction, mat_type_id);
	load->add_id(chain.ptr_id);
	load->add_id(builder.makeUintConstant(uint32_t(spv_layout)));
	load->add_id(stride_id);
	if (chain.alignment)
	{
		load->add_literal(spv::MemoryAccessAlignedMask);
		load->add_literal(chain.alignment);
	}
	add_vkmm_access_qualifiers(impl, load, chain.vkmm);
	impl.add(load);
	return true;
}

static bool emit_linalg_store_to_descriptor(Converter::Impl &impl, const llvm::CallInst *instruction,
                                            const LinAlgModuleTypes &types)
{
	const llvm::Value *mat_val = instruction->getOperand(1);
	const LinAlgMatrixType *mat = types.find(mat_val->getType());
	if (!mat)
		return false;

	uint32_t layout_raw = 0;
	uint32_t align_bytes = 0;
	if (!resolve_linalg_layout_constant(instruction->getOperand(5), &layout_raw) ||
	    !get_constant_operand(instruction, 6, &align_bytes))
		return false;

	LinAlgDescriptorChain chain = {};
	if (!build_linalg_descriptor_access_chain(impl, instruction->getOperand(2),
	                                          instruction->getOperand(3), align_bytes, &chain))
		return false;

	spv::CooperativeMatrixLayout spv_layout = spv::CooperativeMatrixLayoutRowMajorKHR;
	spv::Id stride_id = 0;
	if (!resolve_descriptor_layout_and_stride(impl, *mat, LinAlgMatrixLayout(layout_raw),
	                                          instruction->getOperand(4), &spv_layout, &stride_id))
		return false;

	auto &builder = impl.builder();
	auto *store = impl.allocate(spv::OpCooperativeMatrixStoreKHR);
	store->add_id(chain.ptr_id);
	store->add_id(impl.get_id_for_value(mat_val));
	store->add_id(builder.makeUintConstant(uint32_t(spv_layout)));
	store->add_id(stride_id);
	if (chain.alignment)
	{
		store->add_literal(spv::MemoryAccessAlignedMask);
		store->add_literal(chain.alignment);
	}
	add_vkmm_access_qualifiers(impl, store, chain.vkmm);
	impl.add(store);
	return true;
}

static bool emit_linalg_load_from_memory(Converter::Impl &impl, const llvm::CallInst *instruction,
                                         const LinAlgModuleTypes &types)
{
	const LinAlgMatrixType *mat = types.find(instruction->getType());
	if (!mat)
		return false;

	uint32_t layout_raw = 0;
	if (!resolve_linalg_layout_constant(instruction->getOperand(4), &layout_raw))
		return false;

	spv::Id mat_type_id = impl.get_type_id(instruction->getType());
	if (!mat_type_id)
		return false;

	uint32_t mat_elem_bytes = linalg_component_byte_size(LinAlgComponentType(mat->component));
	uint32_t storage_elem_bytes = 0;
	spv::Id ptr_id = build_linalg_tgsm_access_chain(impl, instruction->getOperand(1),
	                                                instruction->getOperand(2),
	                                                mat_elem_bytes, &storage_elem_bytes);
	if (!ptr_id)
		return false;

	spv::Id stride_id = scale_tgsm_matrix_count_to_storage(impl, instruction->getOperand(3),
	                                                       mat_elem_bytes, storage_elem_bytes);
	if (!stride_id)
		return false;

	auto &builder = impl.builder();
	auto spv_layout = (LinAlgMatrixLayout(layout_raw) == LinAlgMatrixLayout::ColMajor)
	                      ? spv::CooperativeMatrixLayoutColumnMajorKHR
	                      : spv::CooperativeMatrixLayoutRowMajorKHR;

	auto *load = impl.allocate(spv::OpCooperativeMatrixLoadKHR, instruction, mat_type_id);
	load->add_id(ptr_id);
	load->add_id(builder.makeUintConstant(uint32_t(spv_layout)));
	load->add_id(stride_id);
	bool non_private = impl.execution_mode_meta.memory_model == spv::MemoryModelVulkan;
	add_vkmm_access_qualifiers(impl, load, { non_private, false, spv::ScopeWorkgroup });
	impl.add(load);
	return true;
}

static bool emit_linalg_store_to_memory(Converter::Impl &impl, const llvm::CallInst *instruction,
                                        const LinAlgModuleTypes &types)
{
	const llvm::Value *mat_val = instruction->getOperand(1);
	const LinAlgMatrixType *mat = types.find(mat_val->getType());
	if (!mat)
		return false;

	uint32_t layout_raw = 0;
	if (!resolve_linalg_layout_constant(instruction->getOperand(5), &layout_raw))
		return false;

	uint32_t mat_elem_bytes = linalg_component_byte_size(LinAlgComponentType(mat->component));
	uint32_t storage_elem_bytes = 0;
	spv::Id ptr_id = build_linalg_tgsm_access_chain(impl, instruction->getOperand(2),
	                                                instruction->getOperand(3),
	                                                mat_elem_bytes, &storage_elem_bytes);
	if (!ptr_id)
		return false;

	spv::Id stride_id = scale_tgsm_matrix_count_to_storage(impl, instruction->getOperand(4),
	                                                       mat_elem_bytes, storage_elem_bytes);
	if (!stride_id)
		return false;

	auto &builder = impl.builder();
	auto spv_layout = (LinAlgMatrixLayout(layout_raw) == LinAlgMatrixLayout::ColMajor)
	                      ? spv::CooperativeMatrixLayoutColumnMajorKHR
	                      : spv::CooperativeMatrixLayoutRowMajorKHR;

	auto *store = impl.allocate(spv::OpCooperativeMatrixStoreKHR);
	store->add_id(ptr_id);
	store->add_id(impl.get_id_for_value(mat_val));
	store->add_id(builder.makeUintConstant(uint32_t(spv_layout)));
	store->add_id(stride_id);
	bool non_private = impl.execution_mode_meta.memory_model == spv::MemoryModelVulkan;
	add_vkmm_access_qualifiers(impl, store, { non_private, false, spv::ScopeWorkgroup });
	impl.add(store);
	return true;
}

static bool emit_linalg_matrix_length(Converter::Impl &impl, const llvm::CallInst *instruction)
{
	spv::Id mat_type_id = impl.get_type_id(instruction->getOperand(1)->getType());
	if (!mat_type_id)
		return false;

	auto *op = impl.allocate(spv::OpCooperativeMatrixLengthKHR, instruction, impl.builder().makeUintType(32));
	op->add_id(mat_type_id);
	impl.add(op);
	return true;
}

static bool emit_linalg_matrix_get_coordinate(Converter::Impl &impl, const llvm::CallInst *instruction)
{
	auto &builder = impl.builder();
	builder.addExtension("SPV_EXT_cooperative_matrix_maintenance1");
	builder.addCapability(spv::CapabilityCooperativeMatrixGetCoordinateEXT);

	spv::Id ret_type_id = builder.makeVectorType(builder.makeUintType(32), 2);
	auto *op = impl.allocate(spv::OpCooperativeMatrixGetCoordinateEXT, instruction, ret_type_id);
	op->add_id(impl.get_id_for_value(instruction->getOperand(1)));
	op->add_id(impl.get_id_for_value(instruction->getOperand(2)));
	impl.add(op);
	return true;
}

static bool emit_linalg_matrix_get_element(Converter::Impl &impl, const llvm::CallInst *instruction,
                                           const LinAlgModuleTypes &types)
{
	const llvm::Value *mat_val = instruction->getOperand(1);
	const llvm::Value *idx_val = instruction->getOperand(2);
	const LinAlgMatrixType *mat = types.find(mat_val->getType());
	if (!mat)
		return false;

	spv::Id mat_id = impl.get_id_for_value(mat_val);
	spv::Id mat_type_id = impl.get_type_id(mat_val->getType());
	spv::Id elem_type_id = get_linalg_scalar_type_id(impl, mat->component);
	spv::Id idx_u32 = get_u32_index_id(impl, idx_val);
	if (!mat_type_id || !elem_type_id || !idx_u32)
		return false;

	auto &builder = impl.builder();
	spv::Id u32_type = builder.makeUintType(32);
	spv::Id bool_type = builder.makeBoolType();

	auto *len_op = impl.allocate(spv::OpCooperativeMatrixLengthKHR, u32_type);
	len_op->add_id(mat_type_id);
	impl.add(len_op);

	auto *in_bounds = impl.allocate(spv::OpULessThan, bool_type);
	in_bounds->add_id(idx_u32);
	in_bounds->add_id(len_op->id);
	impl.add(in_bounds);

	auto *safe_idx = impl.allocate(spv::OpSelect, u32_type);
	safe_idx->add_id(in_bounds->id);
	safe_idx->add_id(idx_u32);
	safe_idx->add_id(builder.makeUintConstant(0));
	impl.add(safe_idx);

	spv::Id temp_var = impl.create_variable(spv::StorageClassFunction, mat_type_id);

	auto *store = impl.allocate(spv::OpStore);
	store->add_id(temp_var);
	store->add_id(mat_id);
	impl.add(store);

	auto *chain = impl.allocate(spv::OpInBoundsAccessChain,
	                            builder.makePointer(spv::StorageClassFunction, elem_type_id));
	chain->add_id(temp_var);
	chain->add_id(safe_idx->id);
	impl.add(chain);

	auto *load = impl.allocate(spv::OpLoad, elem_type_id);
	load->add_id(chain->id);
	impl.add(load);

	auto *masked = impl.allocate(spv::OpSelect, elem_type_id);
	masked->add_id(in_bounds->id);
	masked->add_id(load->id);
	masked->add_id(builder.makeNullConstant(elem_type_id));
	impl.add(masked);

	spv::Id result_id = convert_linalg_component_to_dxil_scalar(
	    impl, masked->id, LinAlgComponentType(mat->component), instruction->getType());
	if (!result_id)
		return false;

	impl.rewrite_value(instruction, result_id);
	return true;
}

static bool emit_linalg_matrix_set_element(Converter::Impl &impl, const llvm::CallInst *instruction,
                                           const LinAlgModuleTypes &types)
{
	const llvm::Value *mat_val = instruction->getOperand(1);
	const llvm::Value *idx_val = instruction->getOperand(2);
	const llvm::Value *elem_val = instruction->getOperand(3);
	const LinAlgMatrixType *mat = types.find(mat_val->getType());
	if (!mat)
		return false;

	spv::Id mat_id = impl.get_id_for_value(mat_val);
	spv::Id mat_type_id = impl.get_type_id(mat_val->getType());
	spv::Id elem_type_id = get_linalg_scalar_type_id(impl, mat->component);
	spv::Id idx_u32 = get_u32_index_id(impl, idx_val);
	if (!mat_type_id || !elem_type_id || !idx_u32)
		return false;

	bool elem_is_signed = linalg_component_is_signed_int(LinAlgComponentType(mat->component));
	spv::Id converted_elem = convert_dxil_scalar_to_linalg_component(
	    impl, impl.get_id_for_value(elem_val), elem_val->getType(),
	    elem_is_signed, LinAlgComponentType(mat->component));
	if (!converted_elem)
		return false;

	auto &builder = impl.builder();
	spv::Id u32_type = builder.makeUintType(32);
	spv::Id bool_type = builder.makeBoolType();

	auto *len_op = impl.allocate(spv::OpCooperativeMatrixLengthKHR, u32_type);
	len_op->add_id(mat_type_id);
	impl.add(len_op);

	auto *in_bounds = impl.allocate(spv::OpULessThan, bool_type);
	in_bounds->add_id(idx_u32);
	in_bounds->add_id(len_op->id);
	impl.add(in_bounds);

	auto *safe_idx = impl.allocate(spv::OpSelect, u32_type);
	safe_idx->add_id(in_bounds->id);
	safe_idx->add_id(idx_u32);
	safe_idx->add_id(builder.makeUintConstant(0));
	impl.add(safe_idx);

	spv::Id temp_var = impl.create_variable(spv::StorageClassFunction, mat_type_id);

	auto *store_mat = impl.allocate(spv::OpStore);
	store_mat->add_id(temp_var);
	store_mat->add_id(mat_id);
	impl.add(store_mat);

	auto *chain = impl.allocate(spv::OpInBoundsAccessChain,
	                            builder.makePointer(spv::StorageClassFunction, elem_type_id));
	chain->add_id(temp_var);
	chain->add_id(safe_idx->id);
	impl.add(chain);

	auto *old_elem = impl.allocate(spv::OpLoad, elem_type_id);
	old_elem->add_id(chain->id);
	impl.add(old_elem);

	auto *write_elem = impl.allocate(spv::OpSelect, elem_type_id);
	write_elem->add_id(in_bounds->id);
	write_elem->add_id(converted_elem);
	write_elem->add_id(old_elem->id);
	impl.add(write_elem);

	auto *store_elem = impl.allocate(spv::OpStore);
	store_elem->add_id(chain->id);
	store_elem->add_id(write_elem->id);
	impl.add(store_elem);

	auto *load_mat = impl.allocate(spv::OpLoad, instruction, mat_type_id);
	load_mat->add_id(temp_var);
	impl.add(load_mat);
	return true;
}

static bool emit_linalg_query_accumulator_layout(Converter::Impl &impl, const llvm::CallInst *instruction)
{
	/* Per DXC hlsl/dx/linalg.h and DxilConstants.h, MatrixQueryAccumulatorLayout returns
	 * LinAlgMatrixUse (0 = A, 1 = B), not LinAlgMatrixLayout. */
	impl.rewrite_value(instruction, impl.builder().makeUintConstant(uint32_t(LinAlgMatrixUse::A)));
	return true;
}

static LinAlgComponentType linalg_unsigned_component_for_bits(unsigned bits)
{
	switch (bits)
	{
	case 8:
		return LinAlgComponentType::U8;
	case 16:
		return LinAlgComponentType::U16;
	case 32:
		return LinAlgComponentType::U32;
	case 64:
		return LinAlgComponentType::U64;
	default:
		return LinAlgComponentType::U32;
	}
}

/* Emits a register-level cooperative matrix conversion (component conversion, Acc <-> A|B use conversion,
 * and optional DecorationCooperativeMatrixTransposeEXT for Acc -> A|B).
 * Precondition: the (src_mat -> dst_mat, apply_transpose_decoration) shape/use transition is directly valid
 * in SPIR-V (same use without transpose, or Acc <-> A|B with CapabilityCooperativeMatrixConversionsEXT). */
static spv::Id emit_linalg_coopmat_component_convert(Converter::Impl &impl, spv::Id src_id,
                                                     const LinAlgMatrixType &src_mat,
                                                     const LinAlgMatrixType &dst_mat,
                                                     bool apply_transpose_decoration)
{
	auto &builder = impl.builder();
	auto src_comp = LinAlgComponentType(src_mat.component);
	auto dst_comp = LinAlgComponentType(dst_mat.component);
	bool use_changes = src_mat.use != dst_mat.use;

	if (use_changes || apply_transpose_decoration)
	{
		builder.addExtension("SPV_EXT_cooperative_matrix_maintenance1");
		builder.addCapability(spv::CapabilityCooperativeMatrixConversionsEXT);
	}

	if (src_comp == dst_comp)
	{
		if (!use_changes && !apply_transpose_decoration)
			return src_id;

		spv::Id dst_type_id = make_linalg_coopmat_type_id(impl, dst_mat);
		if (!dst_type_id)
			return 0;

		auto *op = impl.allocate(spv::OpCooperativeMatrixConvertUseEXT, dst_type_id);
		op->add_id(src_id);
		impl.add(op);
		if (apply_transpose_decoration)
			builder.addDecoration(op->id, spv::DecorationCooperativeMatrixTransposeEXT);
		return op->id;
	}

	auto emit_unary = [&](spv::Op spv_op, const LinAlgMatrixType &out_mat, spv::Id in_id, bool transpose_dec) -> spv::Id {
		spv::Id out_type_id = make_linalg_coopmat_type_id(impl, out_mat);
		if (!out_type_id)
			return 0;
		auto *op = impl.allocate(spv_op, out_type_id);
		op->add_id(in_id);
		impl.add(op);
		if (transpose_dec)
			builder.addDecoration(op->id, spv::DecorationCooperativeMatrixTransposeEXT);
		return op->id;
	};

	bool src_is_float = linalg_component_is_float(src_comp);
	bool dst_is_float = linalg_component_is_float(dst_comp);

	if (src_is_float && dst_is_float)
		return emit_unary(spv::OpFConvert, dst_mat, src_id, apply_transpose_decoration);

	if (!src_is_float && dst_is_float)
	{
		bool src_signed = linalg_component_is_signed_int(src_comp);
		spv::Op int_to_f_op = src_signed ? spv::OpConvertSToF : spv::OpConvertUToF;
		if (linalg_component_is_non_ieee_float(dst_comp))
		{
			/* BFloat16 and FP8 cannot be direct targets of OpConvertSToF/UToF; route via F32. */
			LinAlgMatrixType f32_mat = src_mat;
			f32_mat.component = uint32_t(LinAlgComponentType::F32);
			spv::Id f32_id = emit_unary(int_to_f_op, f32_mat, src_id, false);
			if (!f32_id)
				return 0;
			return emit_unary(spv::OpFConvert, dst_mat, f32_id, apply_transpose_decoration);
		}
		return emit_unary(int_to_f_op, dst_mat, src_id, apply_transpose_decoration);
	}

	if (src_is_float && !dst_is_float)
	{
		bool dst_signed = linalg_component_is_signed_int(dst_comp);
		spv::Op f_to_int_op = dst_signed ? spv::OpConvertFToS : spv::OpConvertFToU;
		if (linalg_component_is_non_ieee_float(src_comp))
		{
			/* BFloat16 and FP8 cannot be direct sources of OpConvertFToS/FToU; route via F32. */
			LinAlgMatrixType f32_mat = src_mat;
			f32_mat.component = uint32_t(LinAlgComponentType::F32);
			spv::Id f32_id = emit_unary(spv::OpFConvert, f32_mat, src_id, false);
			if (!f32_id)
				return 0;
			return emit_unary(f_to_int_op, dst_mat, f32_id, apply_transpose_decoration);
		}
		return emit_unary(f_to_int_op, dst_mat, src_id, apply_transpose_decoration);
	}

	/* Integer -> Integer. */
	unsigned src_bits = linalg_component_byte_size(src_comp) * 8;
	unsigned dst_bits = linalg_component_byte_size(dst_comp) * 8;
	bool src_signed = linalg_component_is_signed_int(src_comp);
	bool dst_signed = linalg_component_is_signed_int(dst_comp);

	if (src_bits == dst_bits)
	{
		/* Signedness-only difference: OpBitcast when use matches, OpCooperativeMatrixConvertUseEXT when use changes. */
		if (!use_changes && !apply_transpose_decoration)
			return emit_unary(spv::OpBitcast, dst_mat, src_id, false);
		return emit_unary(spv::OpCooperativeMatrixConvertUseEXT, dst_mat, src_id, apply_transpose_decoration);
	}

	if (src_bits < dst_bits)
	{
		if (src_signed)
		{
			/* OpSConvert sign-extends and accepts both signed and unsigned integer cooperative matrix results. */
			return emit_unary(spv::OpSConvert, dst_mat, src_id, apply_transpose_decoration);
		}

		/* Unsigned widening requires OpUConvert, whose SPIR-V result type must be unsigned. */
		if (!dst_signed)
			return emit_unary(spv::OpUConvert, dst_mat, src_id, apply_transpose_decoration);

		LinAlgMatrixType unsigned_mid = src_mat;
		unsigned_mid.component = uint32_t(linalg_unsigned_component_for_bits(dst_bits));
		spv::Id u_id = emit_unary(spv::OpUConvert, unsigned_mid, src_id, false);
		if (!u_id)
			return 0;
		if (!use_changes && !apply_transpose_decoration)
			return emit_unary(spv::OpBitcast, dst_mat, u_id, false);
		return emit_unary(spv::OpCooperativeMatrixConvertUseEXT, dst_mat, u_id, apply_transpose_decoration);
	}

	/* Integer narrowing: truncation is sign-independent, match result signedness rule for OpUConvert vs OpSConvert. */
	return emit_unary(dst_signed ? spv::OpSConvert : spv::OpUConvert, dst_mat, src_id, apply_transpose_decoration);
}

static spv::Id get_or_create_linalg_lds_scratch(Converter::Impl &impl, spv::Id elem_type_id,
                                                uint32_t total_elems, bool is_workgroup_scope)
{
	for (const auto &entry : impl.linalg.lds_scratches)
	{
		if (entry.elem_type == elem_type_id &&
		    entry.total_elems == total_elems &&
		    entry.is_workgroup_scope == is_workgroup_scope)
		{
			return entry.var_id;
		}
	}

	auto &builder = impl.builder();
	spv::Id array_type_id = builder.makeArrayType(elem_type_id, builder.makeUintConstant(total_elems), 0);
	spv::Id var_id = impl.create_variable(spv::StorageClassWorkgroup, array_type_id, "LinAlgScratch");
	impl.linalg.lds_scratches.push_back({ elem_type_id, total_elems, is_workgroup_scope, var_id });
	return var_id;
}

/* Generalized race-free LDS round-trip for matrix use changes and transposes that cannot execute in registers
 * (all transposes other than Acc -> A|B, plus any use change or transpose when coopmat1.conversions is off). */
static spv::Id emit_linalg_lds_roundtrip(Converter::Impl &impl, spv::Id src_id,
                                         const LinAlgMatrixType &src_mat,
                                         const LinAlgMatrixType &dst_mat,
                                         bool transpose)
{
	uint64_t slot_elems64 = uint64_t(src_mat.rows) * uint64_t(src_mat.cols);
	if (slot_elems64 == 0 || slot_elems64 > UINT32_MAX)
	{
		LOGE("Linear Algebra LDS round-trip: matrix element count overflow (%ux%u).\n",
		     src_mat.rows, src_mat.cols);
		return 0;
	}
	uint32_t slot_elems = uint32_t(slot_elems64);

	bool is_workgroup_scope = (src_mat.scope == uint32_t(LinAlgMatrixScope::ThreadGroup));
	spv::Scope barrier_scope = is_workgroup_scope ? spv::ScopeWorkgroup : spv::ScopeSubgroup;

	uint32_t max_slots = 1;
	if (!is_workgroup_scope)
	{
		uint64_t tx = impl.execution_mode_meta.workgroup_threads[0];
		uint64_t ty = impl.execution_mode_meta.workgroup_threads[1];
		uint64_t tz = impl.execution_mode_meta.workgroup_threads[2];
		if (tx == 0 || ty == 0 || tz == 0 || tx > UINT64_MAX / ty || (tx * ty) > UINT64_MAX / tz)
		{
			LOGE("Linear Algebra Wave-scope LDS round-trip requires a valid non-zero compute workgroup size.\n");
			return 0;
		}
		uint64_t total_threads = tx * ty * tz;

		uint32_t min_wave = impl.execution_mode_meta.wave_size_min;
		if (!min_wave)
			min_wave = impl.options.subgroup_size.implementation_minimum;
		if (!min_wave)
		{
			LOGE("Linear Algebra Wave-scope LDS round-trip requires a known minimum subgroup size.\n");
			return 0;
		}

		uint64_t max_subgroups64 = (total_threads + uint64_t(min_wave) - 1) / uint64_t(min_wave);
		if (max_subgroups64 == 0 || max_subgroups64 > UINT32_MAX)
		{
			LOGE("Linear Algebra Wave-scope LDS round-trip: subgroup slot count overflow.\n");
			return 0;
		}
		max_slots = uint32_t(max_subgroups64);
	}

	uint64_t total_elems64 = slot_elems64 * uint64_t(max_slots);
	if (total_elems64 > UINT32_MAX)
	{
		LOGE("Linear Algebra LDS round-trip: scratch element count overflow (%llu).\n",
		     static_cast<unsigned long long>(total_elems64));
		return 0;
	}

	spv::Id elem_type_id = get_linalg_scalar_type_id(impl, src_mat.component);
	if (!elem_type_id)
		return 0;

	auto &builder = impl.builder();
	spv::Id scratch_var = get_or_create_linalg_lds_scratch(
	    impl, elem_type_id, uint32_t(total_elems64), is_workgroup_scope);

	spv::Id base_index_id = builder.makeUintConstant(0);
	if (!is_workgroup_scope && max_slots > 1)
	{
		spv::Id subgroup_id_var = impl.spirv_module.get_builtin_shader_input(spv::BuiltInSubgroupId);
		auto *subgroup_id = impl.allocate(spv::OpLoad, builder.makeUintType(32));
		subgroup_id->add_id(subgroup_id_var);
		impl.add(subgroup_id);

		auto *offset = impl.allocate(spv::OpIMul, builder.makeUintType(32));
		offset->add_id(subgroup_id->id);
		offset->add_id(builder.makeUintConstant(slot_elems));
		impl.add(offset);
		base_index_id = offset->id;
	}

	auto *ptr = impl.allocate(spv::OpInBoundsAccessChain,
	                          builder.makePointer(spv::StorageClassWorkgroup, elem_type_id));
	ptr->add_id(scratch_var);
	ptr->add_id(base_index_id);
	impl.add(ptr);

	auto emit_scratch_barrier = [&]() {
		auto *barrier = impl.allocate(spv::OpControlBarrier);
		barrier->add_id(builder.makeUintConstant(uint32_t(barrier_scope)));
		barrier->add_id(builder.makeUintConstant(uint32_t(barrier_scope)));
		barrier->add_id(builder.getWorkgroupBarrierSemanticsId());
		impl.add(barrier);
	};

	/* Pre-store barrier prevents WAR hazards when the same scratch slot is reused across calls or loops. */
	emit_scratch_barrier();

	bool non_private = impl.execution_mode_meta.memory_model == spv::MemoryModelVulkan;
	auto *store = impl.allocate(spv::OpCooperativeMatrixStoreKHR);
	store->add_id(ptr->id);
	store->add_id(src_id);
	store->add_id(builder.makeUintConstant(uint32_t(spv::CooperativeMatrixLayoutRowMajorKHR)));
	store->add_id(builder.makeUintConstant(src_mat.cols));
	add_vkmm_access_qualifiers(impl, store, { non_private, false, spv::ScopeWorkgroup });
	impl.add(store);

	/* Post-store barrier makes stored elements visible before the cooperative reload. */
	emit_scratch_barrier();

	LinAlgMatrixType loaded_mat = dst_mat;
	loaded_mat.component = src_mat.component;
	spv::Id loaded_type_id = make_linalg_coopmat_type_id(impl, loaded_mat);
	if (!loaded_type_id)
		return 0;

	/* RowMajor(M x N, stride N) reloaded as ColumnMajor(N x M, stride N) yields the exact transpose. */
	auto load_layout = transpose ? spv::CooperativeMatrixLayoutColumnMajorKHR
	                             : spv::CooperativeMatrixLayoutRowMajorKHR;
	auto *load = impl.allocate(spv::OpCooperativeMatrixLoadKHR, loaded_type_id);
	load->add_id(ptr->id);
	load->add_id(builder.makeUintConstant(uint32_t(load_layout)));
	load->add_id(builder.makeUintConstant(src_mat.cols));
	add_vkmm_access_qualifiers(impl, load, { non_private, false, spv::ScopeWorkgroup });
	impl.add(load);

	if (loaded_mat.component == dst_mat.component)
		return load->id;

	return emit_linalg_coopmat_component_convert(impl, load->id, loaded_mat, dst_mat, false);
}

/* Converts a Wave or ThreadGroup cooperative matrix between component types, uses, and optional transpose.
 * Uses SPV_EXT_cooperative_matrix_maintenance1 register paths where legal under spirv-val and falls back
 * to a race-free LDS round-trip for all remaining transpose or non-maintenance1 cases. */
static spv::Id convert_linalg_matrix(Converter::Impl &impl, spv::Id src_id,
                                     const LinAlgMatrixType &src_mat,
                                     const LinAlgMatrixType &dst_mat,
                                     bool transpose)
{
	if (!transpose && src_mat.component == dst_mat.component && src_mat.use == dst_mat.use)
		return src_id;

	if (!transpose && src_mat.use == dst_mat.use)
		return emit_linalg_coopmat_component_convert(impl, src_id, src_mat, dst_mat, false);

	if (impl.options.coopmat1.conversions)
	{
		if (!transpose)
		{
			if (src_mat.use == uint32_t(LinAlgMatrixUse::Accumulator) ||
			    dst_mat.use == uint32_t(LinAlgMatrixUse::Accumulator))
			{
				return emit_linalg_coopmat_component_convert(impl, src_id, src_mat, dst_mat, false);
			}

			/* A <-> B requires two steps via Accumulator under SPV_EXT_cooperative_matrix_maintenance1. */
			LinAlgMatrixType acc_mat = src_mat;
			acc_mat.use = uint32_t(LinAlgMatrixUse::Accumulator);
			spv::Id acc_id = emit_linalg_coopmat_component_convert(impl, src_id, src_mat, acc_mat, false);
			if (!acc_id)
				return 0;
			return emit_linalg_coopmat_component_convert(impl, acc_id, acc_mat, dst_mat, false);
		}

		if (src_mat.use == uint32_t(LinAlgMatrixUse::Accumulator) &&
		    (dst_mat.use == uint32_t(LinAlgMatrixUse::A) ||
		     dst_mat.use == uint32_t(LinAlgMatrixUse::B)))
		{
			return emit_linalg_coopmat_component_convert(impl, src_id, src_mat, dst_mat, true);
		}
	}

	return emit_linalg_lds_roundtrip(impl, src_id, src_mat, dst_mat, transpose);
}

static bool emit_linalg_matrix_mul_add(Converter::Impl &impl, const llvm::CallInst *instruction,
                                       const LinAlgModuleTypes &types, bool is_accumulate)
{
	const LinAlgMatrixType *mat_a = types.find(instruction->getOperand(1)->getType());
	const LinAlgMatrixType *mat_b = types.find(instruction->getOperand(2)->getType());
	const LinAlgMatrixType *mat_ret = types.find(instruction->getType());
	if (!mat_a || !mat_b || !mat_ret)
		return false;

	spv::Id ret_type_id = impl.get_type_id(instruction->getType());
	if (!ret_type_id)
		return false;

	auto &builder = impl.builder();
	spv::Id a_id = impl.get_id_for_value(instruction->getOperand(1));
	spv::Id b_id = impl.get_id_for_value(instruction->getOperand(2));
	spv::Id c_id = is_accumulate ? impl.get_id_for_value(instruction->getOperand(3))
	                             : builder.makeNullConstant(ret_type_id);

	uint32_t operands_mask = 0;
	if (linalg_component_is_signed_int(LinAlgComponentType(mat_a->component)))
		operands_mask |= spv::CooperativeMatrixOperandsMatrixASignedComponentsKHRMask;
	if (linalg_component_is_signed_int(LinAlgComponentType(mat_b->component)))
		operands_mask |= spv::CooperativeMatrixOperandsMatrixBSignedComponentsKHRMask;
	if (linalg_component_is_signed_int(LinAlgComponentType(mat_ret->component)))
	{
		operands_mask |= spv::CooperativeMatrixOperandsMatrixCSignedComponentsKHRMask;
		operands_mask |= spv::CooperativeMatrixOperandsMatrixResultSignedComponentsKHRMask;
	}

	auto *op = impl.allocate(spv::OpCooperativeMatrixMulAddKHR, instruction, ret_type_id);
	op->add_id(a_id);
	op->add_id(b_id);
	op->add_id(c_id);
	if (operands_mask != 0)
		op->add_literal(operands_mask);
	impl.add(op);
	return true;
}

static bool emit_linalg_copy_convert_matrix(Converter::Impl &impl, const llvm::CallInst *instruction,
                                            const LinAlgModuleTypes &types)
{
	const LinAlgMatrixType *src_mat = types.find(instruction->getOperand(1)->getType());
	const LinAlgMatrixType *dst_mat = types.find(instruction->getType());
	if (!src_mat || !dst_mat)
		return false;

	uint32_t transpose_raw = 0;
	if (!get_constant_operand(instruction, 2, &transpose_raw))
		return false;

	spv::Id src_id = impl.get_id_for_value(instruction->getOperand(1));
	spv::Id dst_id = convert_linalg_matrix(impl, src_id, *src_mat, *dst_mat, transpose_raw != 0);
	if (!dst_id)
		return false;

	impl.rewrite_value(instruction, dst_id);
	return true;
}

static bool emit_linalg_matrix_accumulate(Converter::Impl &impl, const llvm::CallInst *instruction,
                                          const LinAlgModuleTypes &types)
{
	const LinAlgMatrixType *lhs_mat = types.find(instruction->getOperand(1)->getType());
	const LinAlgMatrixType *rhs_mat = types.find(instruction->getOperand(2)->getType());
	if (!lhs_mat || !rhs_mat)
		return false;

	spv::Id lhs_id = impl.get_id_for_value(instruction->getOperand(1));
	spv::Id rhs_id = impl.get_id_for_value(instruction->getOperand(2));
	auto lhs_comp = LinAlgComponentType(lhs_mat->component);

	if (linalg_component_is_non_ieee_float(lhs_comp))
	{
		/* OpFAdd does not accept BFloat16/FP8 without BFloat16ArithmeticEXT; accumulate in F32. */
		LinAlgMatrixType f32_acc = *lhs_mat;
		f32_acc.component = uint32_t(LinAlgComponentType::F32);
		spv::Id f32_type_id = make_linalg_coopmat_type_id(impl, f32_acc);
		if (!f32_type_id)
			return false;

		spv::Id lhs_f32 = convert_linalg_matrix(impl, lhs_id, *lhs_mat, f32_acc, false);
		spv::Id rhs_f32 = convert_linalg_matrix(impl, rhs_id, *rhs_mat, f32_acc, false);
		if (!lhs_f32 || !rhs_f32)
			return false;

		auto *sum_f32 = impl.allocate(spv::OpFAdd, f32_type_id);
		sum_f32->add_id(lhs_f32);
		sum_f32->add_id(rhs_f32);
		impl.add(sum_f32);

		spv::Id res_id = convert_linalg_matrix(impl, sum_f32->id, f32_acc, *lhs_mat, false);
		if (!res_id)
			return false;

		impl.rewrite_value(instruction, res_id);
		return true;
	}

	spv::Id lhs_type_id = impl.get_type_id(instruction->getType());
	if (!lhs_type_id)
		return false;

	spv::Id rhs_converted = convert_linalg_matrix(impl, rhs_id, *rhs_mat, *lhs_mat, false);
	if (!rhs_converted)
		return false;

	spv::Op add_op = linalg_component_is_float(lhs_comp) ? spv::OpFAdd : spv::OpIAdd;
	auto *sum = impl.allocate(add_op, instruction, lhs_type_id);
	sum->add_id(lhs_id);
	sum->add_id(rhs_converted);
	impl.add(sum);
	return true;
}

/* Bit-exact ALU FP8 (E4M3FN / E5M2) -> F16 decoder (impl.allocate mode).
 * Emits zero OpTypeFloat 8 or CapabilityFloat8EXT. */
static spv::Id emit_fp8_to_f16(Converter::Impl &impl, spv::Id byte_u8_id, LinAlgComponentType fp8_comp)
{
	auto &builder = impl.builder();
	spv::Id u32_type = builder.makeUintType(32);
	spv::Id u16_type = builder.makeUintType(16);
	spv::Id f16_type = builder.makeFloatType(16);

	auto *v_op = impl.allocate(spv::OpUConvert, u32_type);
	v_op->add_id(byte_u8_id);
	impl.add(v_op);
	spv::Id v = v_op->id;

	if (fp8_comp == LinAlgComponentType::F8_E5M2)
	{
		/* E5M2 shares FP16's 5-bit exponent and bias 15: exact 8-bit left shift for all 256 values. */
		auto *sh = impl.allocate(spv::OpShiftLeftLogical, u32_type);
		sh->add_id(v);
		sh->add_id(builder.makeUintConstant(8));
		impl.add(sh);

		auto *h16 = impl.allocate(spv::OpUConvert, u16_type);
		h16->add_id(sh->id);
		impl.add(h16);

		auto *bc = impl.allocate(spv::OpBitcast, f16_type);
		bc->add_id(h16->id);
		impl.add(bc);
		return bc->id;
	}

	/* E4M3FN: 4-bit exp (bias 7), 3-bit mantissa, no Inf, 0x7F/0xFF = qNaN, max finite 448.0. */
	spv::Id bool_type = builder.makeBoolType();
	if (!impl.glsl_std450_ext)
		impl.glsl_std450_ext = builder.import("GLSL.std.450");

	auto *sign_mask = impl.allocate(spv::OpBitwiseAnd, u32_type);
	sign_mask->add_id(v);
	sign_mask->add_id(builder.makeUintConstant(0x80u));
	impl.add(sign_mask);

	auto *sign_h = impl.allocate(spv::OpShiftLeftLogical, u32_type);
	sign_h->add_id(sign_mask->id);
	sign_h->add_id(builder.makeUintConstant(8));
	impl.add(sign_h);

	auto *abs8 = impl.allocate(spv::OpBitwiseAnd, u32_type);
	abs8->add_id(v);
	abs8->add_id(builder.makeUintConstant(0x7Fu));
	impl.add(abs8);

	auto *exp8 = impl.allocate(spv::OpShiftRightLogical, u32_type);
	exp8->add_id(abs8->id);
	exp8->add_id(builder.makeUintConstant(3));
	impl.add(exp8);

	auto *mant8 = impl.allocate(spv::OpBitwiseAnd, u32_type);
	mant8->add_id(abs8->id);
	mant8->add_id(builder.makeUintConstant(7u));
	impl.add(mant8);

	/* Normal E4M3FN: exp_f16 = exp8 + 8, mant_f16 = mant8 << 7. */
	auto *norm_exp_add = impl.allocate(spv::OpIAdd, u32_type);
	norm_exp_add->add_id(exp8->id);
	norm_exp_add->add_id(builder.makeUintConstant(8));
	impl.add(norm_exp_add);

	auto *norm_exp_sh = impl.allocate(spv::OpShiftLeftLogical, u32_type);
	norm_exp_sh->add_id(norm_exp_add->id);
	norm_exp_sh->add_id(builder.makeUintConstant(10));
	impl.add(norm_exp_sh);

	auto *norm_mant_sh = impl.allocate(spv::OpShiftLeftLogical, u32_type);
	norm_mant_sh->add_id(mant8->id);
	norm_mant_sh->add_id(builder.makeUintConstant(7));
	impl.add(norm_mant_sh);

	auto *norm_body = impl.allocate(spv::OpBitwiseOr, u32_type);
	norm_body->add_id(norm_exp_sh->id);
	norm_body->add_id(norm_mant_sh->id);
	impl.add(norm_body);

	/* Subnormal E4M3FN (mant8 in 1..7 -> exact FP16 normals 1/512..7/512). */
	auto *lead = impl.allocate(spv::OpExtInst, u32_type);
	lead->add_id(impl.glsl_std450_ext);
	lead->add_literal(GLSLstd450FindUMsb);
	lead->add_id(mant8->id);
	impl.add(lead);

	auto *sub_exp_add = impl.allocate(spv::OpIAdd, u32_type);
	sub_exp_add->add_id(lead->id);
	sub_exp_add->add_id(builder.makeUintConstant(6));
	impl.add(sub_exp_add);

	auto *sub_exp_sh = impl.allocate(spv::OpShiftLeftLogical, u32_type);
	sub_exp_sh->add_id(sub_exp_add->id);
	sub_exp_sh->add_id(builder.makeUintConstant(10));
	impl.add(sub_exp_sh);

	auto *sub_shift = impl.allocate(spv::OpISub, u32_type);
	sub_shift->add_id(builder.makeUintConstant(10));
	sub_shift->add_id(lead->id);
	impl.add(sub_shift);

	auto *sub_mant_sh = impl.allocate(spv::OpShiftLeftLogical, u32_type);
	sub_mant_sh->add_id(mant8->id);
	sub_mant_sh->add_id(sub_shift->id);
	impl.add(sub_mant_sh);

	auto *sub_mant = impl.allocate(spv::OpBitwiseAnd, u32_type);
	sub_mant->add_id(sub_mant_sh->id);
	sub_mant->add_id(builder.makeUintConstant(0x3FFu));
	impl.add(sub_mant);

	auto *sub_nz = impl.allocate(spv::OpBitwiseOr, u32_type);
	sub_nz->add_id(sub_exp_sh->id);
	sub_nz->add_id(sub_mant->id);
	impl.add(sub_nz);

	auto *mant_is_zero = impl.allocate(spv::OpIEqual, bool_type);
	mant_is_zero->add_id(mant8->id);
	mant_is_zero->add_id(builder.makeUintConstant(0));
	impl.add(mant_is_zero);

	auto *sub_body = impl.allocate(spv::OpSelect, u32_type);
	sub_body->add_id(mant_is_zero->id);
	sub_body->add_id(builder.makeUintConstant(0));
	sub_body->add_id(sub_nz->id);
	impl.add(sub_body);

	auto *exp_is_zero = impl.allocate(spv::OpIEqual, bool_type);
	exp_is_zero->add_id(exp8->id);
	exp_is_zero->add_id(builder.makeUintConstant(0));
	impl.add(exp_is_zero);

	auto *fin_body = impl.allocate(spv::OpSelect, u32_type);
	fin_body->add_id(exp_is_zero->id);
	fin_body->add_id(sub_body->id);
	fin_body->add_id(norm_body->id);
	impl.add(fin_body);

	auto *is_nan = impl.allocate(spv::OpIEqual, bool_type);
	is_nan->add_id(abs8->id);
	is_nan->add_id(builder.makeUintConstant(0x7Fu));
	impl.add(is_nan);

	auto *body = impl.allocate(spv::OpSelect, u32_type);
	body->add_id(is_nan->id);
	body->add_id(builder.makeUintConstant(0x7E00u));
	body->add_id(fin_body->id);
	impl.add(body);

	auto *h32 = impl.allocate(spv::OpBitwiseOr, u32_type);
	h32->add_id(sign_h->id);
	h32->add_id(body->id);
	impl.add(h32);

	auto *h16 = impl.allocate(spv::OpUConvert, u16_type);
	h16->add_id(h32->id);
	impl.add(h16);

	auto *bc = impl.allocate(spv::OpBitcast, f16_type);
	bc->add_id(h16->id);
	impl.add(bc);
	return bc->id;
}

/* Bit-exact ALU F16 -> FP8 (E4M3FN / E5M2) encoder with RTNE, subnormals, signed zero, and
 * IEEE/OCP special values (impl.allocate mode). Emits zero OpTypeFloat 8. */
static spv::Id emit_f16_to_fp8(Converter::Impl &impl, spv::Id f16_id, LinAlgComponentType fp8_comp)
{
	auto &builder = impl.builder();
	spv::Id u32_type = builder.makeUintType(32);
	spv::Id u16_type = builder.makeUintType(16);
	spv::Id u8_type = builder.makeUintType(8);
	spv::Id bool_type = builder.makeBoolType();

	auto *bits16 = impl.allocate(spv::OpBitcast, u16_type);
	bits16->add_id(f16_id);
	impl.add(bits16);

	auto *bits = impl.allocate(spv::OpUConvert, u32_type);
	bits->add_id(bits16->id);
	impl.add(bits);

	auto *sign_sh = impl.allocate(spv::OpShiftRightLogical, u32_type);
	sign_sh->add_id(bits->id);
	sign_sh->add_id(builder.makeUintConstant(8));
	impl.add(sign_sh);

	auto *sign = impl.allocate(spv::OpBitwiseAnd, u32_type);
	sign->add_id(sign_sh->id);
	sign->add_id(builder.makeUintConstant(0x80u));
	impl.add(sign);

	auto *abs16 = impl.allocate(spv::OpBitwiseAnd, u32_type);
	abs16->add_id(bits->id);
	abs16->add_id(builder.makeUintConstant(0x7FFFu));
	impl.add(abs16);

	spv::Id mag_id = 0;
	if (fp8_comp == LinAlgComponentType::F8_E5M2)
	{
		/* E5M2: round_bias = 0x7F + ((abs16 >> 8) & 1), rounded = (abs16 + round_bias) >> 8. */
		auto *q = impl.allocate(spv::OpShiftRightLogical, u32_type);
		q->add_id(abs16->id);
		q->add_id(builder.makeUintConstant(8));
		impl.add(q);

		auto *lsb = impl.allocate(spv::OpBitwiseAnd, u32_type);
		lsb->add_id(q->id);
		lsb->add_id(builder.makeUintConstant(1));
		impl.add(lsb);

		auto *bias = impl.allocate(spv::OpIAdd, u32_type);
		bias->add_id(builder.makeUintConstant(0x7Fu));
		bias->add_id(lsb->id);
		impl.add(bias);

		auto *sum = impl.allocate(spv::OpIAdd, u32_type);
		sum->add_id(abs16->id);
		sum->add_id(bias->id);
		impl.add(sum);

		auto *rounded = impl.allocate(spv::OpShiftRightLogical, u32_type);
		rounded->add_id(sum->id);
		rounded->add_id(builder.makeUintConstant(8));
		impl.add(rounded);

		auto *is_inf = impl.allocate(spv::OpIEqual, bool_type);
		is_inf->add_id(abs16->id);
		is_inf->add_id(builder.makeUintConstant(0x7C00u));
		impl.add(is_inf);

		auto *is_nan = impl.allocate(spv::OpUGreaterThan, bool_type);
		is_nan->add_id(abs16->id);
		is_nan->add_id(builder.makeUintConstant(0x7C00u));
		impl.add(is_nan);

		auto *fin_or_inf = impl.allocate(spv::OpSelect, u32_type);
		fin_or_inf->add_id(is_inf->id);
		fin_or_inf->add_id(builder.makeUintConstant(0x7Cu));
		fin_or_inf->add_id(rounded->id);
		impl.add(fin_or_inf);

		auto *sel = impl.allocate(spv::OpSelect, u32_type);
		sel->add_id(is_nan->id);
		sel->add_id(builder.makeUintConstant(0x7Eu));
		sel->add_id(fin_or_inf->id);
		impl.add(sel);
		mag_id = sel->id;
	}
	else
	{
		/* E4M3FN: normal range [0x2400..0x5F40], subnormal range (0x1400..0x2400),
		 * underflow <= 0x1400 -> 0, overflow/Inf/NaN > 0x5F40 -> 0x7F (qNaN). */
		auto *exp16 = impl.allocate(spv::OpShiftRightLogical, u32_type);
		exp16->add_id(abs16->id);
		exp16->add_id(builder.makeUintConstant(10));
		impl.add(exp16);

		auto *mant16 = impl.allocate(spv::OpBitwiseAnd, u32_type);
		mant16->add_id(abs16->id);
		mant16->add_id(builder.makeUintConstant(0x3FFu));
		impl.add(mant16);

		/* Normal E4M3FN RTNE. */
		auto *raw = impl.allocate(spv::OpISub, u32_type);
		raw->add_id(abs16->id);
		raw->add_id(builder.makeUintConstant(0x2000u));
		impl.add(raw);

		auto *nq = impl.allocate(spv::OpShiftRightLogical, u32_type);
		nq->add_id(raw->id);
		nq->add_id(builder.makeUintConstant(7));
		impl.add(nq);

		auto *nlsb = impl.allocate(spv::OpBitwiseAnd, u32_type);
		nlsb->add_id(nq->id);
		nlsb->add_id(builder.makeUintConstant(1));
		impl.add(nlsb);

		auto *nbias = impl.allocate(spv::OpIAdd, u32_type);
		nbias->add_id(builder.makeUintConstant(0x3Fu));
		nbias->add_id(nlsb->id);
		impl.add(nbias);

		auto *nsum = impl.allocate(spv::OpIAdd, u32_type);
		nsum->add_id(raw->id);
		nsum->add_id(nbias->id);
		impl.add(nsum);

		auto *norm_res = impl.allocate(spv::OpShiftRightLogical, u32_type);
		norm_res->add_id(nsum->id);
		norm_res->add_id(builder.makeUintConstant(7));
		impl.add(norm_res);

		/* Subnormal E4M3FN RTNE (exp16 in 5..8 -> shift = 16 - exp16 in 8..11). */
		auto *sig = impl.allocate(spv::OpBitwiseOr, u32_type);
		sig->add_id(mant16->id);
		sig->add_id(builder.makeUintConstant(0x400u));
		impl.add(sig);

		auto *exp_lt5 = impl.allocate(spv::OpULessThan, bool_type);
		exp_lt5->add_id(exp16->id);
		exp_lt5->add_id(builder.makeUintConstant(5));
		impl.add(exp_lt5);

		auto *exp_gt8 = impl.allocate(spv::OpUGreaterThan, bool_type);
		exp_gt8->add_id(exp16->id);
		exp_gt8->add_id(builder.makeUintConstant(8));
		impl.add(exp_gt8);

		auto *shift_oob = impl.allocate(spv::OpLogicalOr, bool_type);
		shift_oob->add_id(exp_lt5->id);
		shift_oob->add_id(exp_gt8->id);
		impl.add(shift_oob);

		auto *raw_shift = impl.allocate(spv::OpISub, u32_type);
		raw_shift->add_id(builder.makeUintConstant(16));
		raw_shift->add_id(exp16->id);
		impl.add(raw_shift);

		auto *safe_shift = impl.allocate(spv::OpSelect, u32_type);
		safe_shift->add_id(shift_oob->id);
		safe_shift->add_id(builder.makeUintConstant(11));
		safe_shift->add_id(raw_shift->id);
		impl.add(safe_shift);

		auto *sq = impl.allocate(spv::OpShiftRightLogical, u32_type);
		sq->add_id(sig->id);
		sq->add_id(safe_shift->id);
		impl.add(sq);

		auto *one_sh = impl.allocate(spv::OpShiftLeftLogical, u32_type);
		one_sh->add_id(builder.makeUintConstant(1));
		one_sh->add_id(safe_shift->id);
		impl.add(one_sh);

		auto *rem_mask = impl.allocate(spv::OpISub, u32_type);
		rem_mask->add_id(one_sh->id);
		rem_mask->add_id(builder.makeUintConstant(1));
		impl.add(rem_mask);

		auto *half = impl.allocate(spv::OpShiftRightLogical, u32_type);
		half->add_id(one_sh->id);
		half->add_id(builder.makeUintConstant(1));
		impl.add(half);

		auto *rem = impl.allocate(spv::OpBitwiseAnd, u32_type);
		rem->add_id(sig->id);
		rem->add_id(rem_mask->id);
		impl.add(rem);

		auto *gt_half = impl.allocate(spv::OpUGreaterThan, bool_type);
		gt_half->add_id(rem->id);
		gt_half->add_id(half->id);
		impl.add(gt_half);

		auto *eq_half = impl.allocate(spv::OpIEqual, bool_type);
		eq_half->add_id(rem->id);
		eq_half->add_id(half->id);
		impl.add(eq_half);

		auto *sq_lsb = impl.allocate(spv::OpBitwiseAnd, u32_type);
		sq_lsb->add_id(sq->id);
		sq_lsb->add_id(builder.makeUintConstant(1));
		impl.add(sq_lsb);

		auto *sq_odd = impl.allocate(spv::OpINotEqual, bool_type);
		sq_odd->add_id(sq_lsb->id);
		sq_odd->add_id(builder.makeUintConstant(0));
		impl.add(sq_odd);

		auto *tie_up = impl.allocate(spv::OpLogicalAnd, bool_type);
		tie_up->add_id(eq_half->id);
		tie_up->add_id(sq_odd->id);
		impl.add(tie_up);

		auto *round_up = impl.allocate(spv::OpLogicalOr, bool_type);
		round_up->add_id(gt_half->id);
		round_up->add_id(tie_up->id);
		impl.add(round_up);

		auto *inc = impl.allocate(spv::OpSelect, u32_type);
		inc->add_id(round_up->id);
		inc->add_id(builder.makeUintConstant(1));
		inc->add_id(builder.makeUintConstant(0));
		impl.add(inc);

		auto *sub_nz = impl.allocate(spv::OpIAdd, u32_type);
		sub_nz->add_id(sq->id);
		sub_nz->add_id(inc->id);
		impl.add(sub_nz);

		auto *is_under = impl.allocate(spv::OpULessThanEqual, bool_type);
		is_under->add_id(abs16->id);
		is_under->add_id(builder.makeUintConstant(0x1400u));
		impl.add(is_under);

		auto *sub_res = impl.allocate(spv::OpSelect, u32_type);
		sub_res->add_id(is_under->id);
		sub_res->add_id(builder.makeUintConstant(0));
		sub_res->add_id(sub_nz->id);
		impl.add(sub_res);

		auto *is_sub = impl.allocate(spv::OpULessThan, bool_type);
		is_sub->add_id(abs16->id);
		is_sub->add_id(builder.makeUintConstant(0x2400u));
		impl.add(is_sub);

		auto *fin_mag = impl.allocate(spv::OpSelect, u32_type);
		fin_mag->add_id(is_sub->id);
		fin_mag->add_id(sub_res->id);
		fin_mag->add_id(norm_res->id);
		impl.add(fin_mag);

		auto *is_over_or_nan = impl.allocate(spv::OpUGreaterThan, bool_type);
		is_over_or_nan->add_id(abs16->id);
		is_over_or_nan->add_id(builder.makeUintConstant(0x5F40u));
		impl.add(is_over_or_nan);

		auto *sel = impl.allocate(spv::OpSelect, u32_type);
		sel->add_id(is_over_or_nan->id);
		sel->add_id(builder.makeUintConstant(0x7Fu));
		sel->add_id(fin_mag->id);
		impl.add(sel);
		mag_id = sel->id;
	}

	auto *out32 = impl.allocate(spv::OpBitwiseOr, u32_type);
	out32->add_id(sign->id);
	out32->add_id(mag_id);
	impl.add(out32);

	auto *out8 = impl.allocate(spv::OpUConvert, u8_type);
	out8->add_id(out32->id);
	impl.add(out8);
	return out8->id;
}

static spv::Id ensure_linalg_glsl_std450(Converter::Impl &impl)
{
	if (!impl.glsl_std450_ext)
		impl.glsl_std450_ext = impl.builder().import("GLSL.std.450");
	return impl.glsl_std450_ext;
}

static spv::Id make_linalg_signed_const(spv::Builder &builder, unsigned bits, int64_t val)
{
	switch (bits)
	{
	case 8:
		return builder.makeInt8Constant(static_cast<signed char>(val));
	case 16:
		return builder.makeInt16Constant(static_cast<short>(val));
	case 32:
		return builder.makeIntConstant(static_cast<int>(val));
	case 64:
		return builder.makeInt64Constant(static_cast<long long>(val));
	default:
		return 0;
	}
}

static spv::Id make_linalg_unsigned_const(spv::Builder &builder, unsigned bits, uint64_t val)
{
	switch (bits)
	{
	case 8:
		return builder.makeUint8Constant(static_cast<unsigned char>(val));
	case 16:
		return builder.makeUint16Constant(static_cast<unsigned short>(val));
	case 32:
		return builder.makeUintConstant(static_cast<unsigned>(val));
	case 64:
		return builder.makeUint64Constant(static_cast<unsigned long long>(val));
	default:
		return 0;
	}
}

static spv::Id emit_linalg_glsl_ext2(Converter::Impl &impl, spv::Id type_id,
                                     uint32_t ext_op, spv::Id a, spv::Id b)
{
	auto *op = impl.allocate(spv::OpExtInst, type_id);
	op->add_id(ensure_linalg_glsl_std450(impl));
	op->add_literal(ext_op);
	op->add_id(a);
	op->add_id(b);
	impl.add(op);
	return op->id;
}

static spv::Id emit_linalg_glsl_ext3(Converter::Impl &impl, spv::Id type_id,
                                     uint32_t ext_op, spv::Id a, spv::Id b, spv::Id c)
{
	auto *op = impl.allocate(spv::OpExtInst, type_id);
	op->add_id(ensure_linalg_glsl_std450(impl));
	op->add_literal(ext_op);
	op->add_id(a);
	op->add_id(b);
	op->add_id(c);
	impl.add(op);
	return op->id;
}

/* Converts one scalar SSA value between two LinAlgComponentType SPIR-V scalar types.
 * Integer conversions saturate rather than wrap; float-to-integer conversions round
 * to nearest even, saturate out-of-range and infinite values, and map NaN to zero. */
static spv::Id convert_linalg_scalar_comp(Converter::Impl &impl, spv::Id src_id,
                                          LinAlgComponentType src_comp,
                                          LinAlgComponentType dst_comp)
{
	if (src_comp == dst_comp)
		return src_id;

	if (linalg_use_alu_fp8(impl, src_comp))
	{
		spv::Id f16_id = emit_fp8_to_f16(impl, src_id, src_comp);
		if (!f16_id)
			return 0;
		return convert_linalg_scalar_comp(impl, f16_id, LinAlgComponentType::F16, dst_comp);
	}

	if (linalg_use_alu_fp8(impl, dst_comp))
	{
		spv::Id f16_id = convert_linalg_scalar_comp(impl, src_id, src_comp, LinAlgComponentType::F16);
		if (!f16_id)
			return 0;
		return emit_f16_to_fp8(impl, f16_id, dst_comp);
	}

	spv::Id dst_type_id = get_linalg_scalar_type_id(impl, uint32_t(dst_comp));
	if (!dst_type_id)
		return 0;

	auto &builder = impl.builder();
	bool src_is_float = linalg_component_is_float(src_comp);
	bool dst_is_float = linalg_component_is_float(dst_comp);

	if (src_is_float && dst_is_float)
	{
		auto *conv = impl.allocate(spv::OpFConvert, dst_type_id);
		conv->add_id(src_id);
		impl.add(conv);
		return conv->id;
	}

	if (!src_is_float && dst_is_float)
	{
		spv::Op int_to_f = linalg_component_is_signed_int(src_comp) ? spv::OpConvertSToF : spv::OpConvertUToF;
		spv::Id target_f = linalg_component_is_non_ieee_float(dst_comp) ? builder.makeFloatType(32) : dst_type_id;
		auto *conv = impl.allocate(int_to_f, target_f);
		conv->add_id(src_id);
		impl.add(conv);
		spv::Id cur = conv->id;
		if (target_f != dst_type_id)
		{
			auto *fconv = impl.allocate(spv::OpFConvert, dst_type_id);
			fconv->add_id(cur);
			impl.add(fconv);
			cur = fconv->id;
		}
		return cur;
	}

	unsigned dst_bits = linalg_component_byte_size(dst_comp) * 8;
	bool dst_signed = linalg_component_is_signed_int(dst_comp);

	if (src_is_float && !dst_is_float)
	{
		bool use_f64 = (src_comp == LinAlgComponentType::F64);
		spv::Id f_type = use_f64 ? builder.makeFloatType(64) : builder.makeFloatType(32);
		spv::Id cur = src_id;
		if (src_comp != LinAlgComponentType::F32 && src_comp != LinAlgComponentType::F64)
		{
			auto *fconv = impl.allocate(spv::OpFConvert, f_type);
			fconv->add_id(cur);
			impl.add(fconv);
			cur = fconv->id;
		}

		spv::Id bool_type = builder.makeBoolType();
		auto *is_nan = impl.allocate(spv::OpIsNan, bool_type);
		is_nan->add_id(cur);
		impl.add(is_nan);

		auto *rounded = impl.allocate(spv::OpExtInst, f_type);
		rounded->add_id(ensure_linalg_glsl_std450(impl));
		rounded->add_literal(GLSLstd450RoundEven);
		rounded->add_id(cur);
		impl.add(rounded);

		auto make_fconst = [&](double v) -> spv::Id {
			return use_f64 ? builder.makeDoubleConstant(v) : builder.makeFloatConstant(float(v));
		};
		spv::Id zero_f = make_fconst(0.0);
		spv::Op f_to_int = dst_signed ? spv::OpConvertFToS : spv::OpConvertFToU;

		/* Exact float bounds exist for <=16-bit targets (and 32-bit targets from F64). */
		if (dst_bits <= 16 || (dst_bits == 32 && use_f64))
		{
			double min_d = dst_signed ? -double(uint64_t(1) << (dst_bits - 1)) : 0.0;
			double max_d = dst_signed ? double((uint64_t(1) << (dst_bits - 1)) - 1)
			                          : double((uint64_t(1) << dst_bits) - 1);
			spv::Id min_f = make_fconst(min_d);
			spv::Id max_f = make_fconst(max_d);

			auto *le_min = impl.allocate(spv::OpFOrdLessThanEqual, bool_type);
			le_min->add_id(rounded->id);
			le_min->add_id(min_f);
			impl.add(le_min);

			auto *c1 = impl.allocate(spv::OpSelect, f_type);
			c1->add_id(le_min->id);
			c1->add_id(min_f);
			c1->add_id(rounded->id);
			impl.add(c1);

			auto *ge_max = impl.allocate(spv::OpFOrdGreaterThanEqual, bool_type);
			ge_max->add_id(c1->id);
			ge_max->add_id(max_f);
			impl.add(ge_max);

			auto *c2 = impl.allocate(spv::OpSelect, f_type);
			c2->add_id(ge_max->id);
			c2->add_id(max_f);
			c2->add_id(c1->id);
			impl.add(c2);

			auto *c3 = impl.allocate(spv::OpSelect, f_type);
			c3->add_id(is_nan->id);
			c3->add_id(zero_f);
			c3->add_id(c2->id);
			impl.add(c3);

			/* Convert via 32-bit integer first for <=16-bit targets to avoid sub-32-bit FToI quirks. */
			spv::Id conv_type = (dst_bits < 32)
			                        ? (dst_signed ? builder.makeIntType(32) : builder.makeUintType(32))
			                        : dst_type_id;
			auto *conv = impl.allocate(f_to_int, conv_type);
			conv->add_id(c3->id);
			impl.add(conv);
			if (conv_type == dst_type_id)
				return conv->id;

			auto *narrow = impl.allocate(dst_signed ? spv::OpSConvert : spv::OpUConvert, dst_type_id);
			narrow->add_id(conv->id);
			impl.add(narrow);
			return narrow->id;
		}

		/* 32-bit from F32 or 64-bit integer targets: INT_MAX / UINT_MAX are not exact in float,
		 * so test against the exact power-of-two overflow threshold and select max integer post-convert. */
		double min_d = 0.0;
		double max_safe_d = 0.0;
		double ovf_d = 0.0;
		spv::Id max_int_c = 0;
		if (dst_bits == 32)
		{
			min_d = dst_signed ? -2147483648.0 : 0.0;
			max_safe_d = dst_signed ? 2147483520.0 : 4294967040.0;
			ovf_d = dst_signed ? 2147483648.0 : 4294967296.0;
			max_int_c = dst_signed ? builder.makeIntConstant(INT32_MAX)
			                       : builder.makeUintConstant(UINT32_MAX);
		}
		else
		{
			min_d = dst_signed ? -9223372036854775808.0 : 0.0;
			if (use_f64)
				max_safe_d = dst_signed ? 9223372036854774784.0 : 18446744073709549568.0;
			else
				max_safe_d = dst_signed ? 9223371487098961920.0 : 18446742974197923840.0;
			ovf_d = dst_signed ? 9223372036854775808.0 : 18446744073709551616.0;
			max_int_c = dst_signed ? builder.makeInt64Constant(INT64_MAX)
			                       : builder.makeUint64Constant(UINT64_MAX);
		}

		spv::Id min_f = make_fconst(min_d);
		spv::Id max_safe_f = make_fconst(max_safe_d);
		spv::Id ovf_f = make_fconst(ovf_d);

		auto *le_min = impl.allocate(spv::OpFOrdLessThanEqual, bool_type);
		le_min->add_id(rounded->id);
		le_min->add_id(min_f);
		impl.add(le_min);

		auto *ge_ovf = impl.allocate(spv::OpFOrdGreaterThanEqual, bool_type);
		ge_ovf->add_id(rounded->id);
		ge_ovf->add_id(ovf_f);
		impl.add(ge_ovf);

		auto *c1 = impl.allocate(spv::OpSelect, f_type);
		c1->add_id(le_min->id);
		c1->add_id(min_f);
		c1->add_id(rounded->id);
		impl.add(c1);

		auto *c2 = impl.allocate(spv::OpSelect, f_type);
		c2->add_id(ge_ovf->id);
		c2->add_id(max_safe_f);
		c2->add_id(c1->id);
		impl.add(c2);

		auto *c3 = impl.allocate(spv::OpSelect, f_type);
		c3->add_id(is_nan->id);
		c3->add_id(zero_f);
		c3->add_id(c2->id);
		impl.add(c3);

		auto *conv = impl.allocate(f_to_int, dst_type_id);
		conv->add_id(c3->id);
		impl.add(conv);

		auto *sel_max = impl.allocate(spv::OpSelect, dst_type_id);
		sel_max->add_id(ge_ovf->id);
		sel_max->add_id(max_int_c);
		sel_max->add_id(conv->id);
		impl.add(sel_max);
		return sel_max->id;
	}

	/* Integer -> Integer with saturation in the source width before any narrowing or sign flip. */
	spv::Id src_type_id = get_linalg_scalar_type_id(impl, uint32_t(src_comp));
	if (!src_type_id)
		return 0;

	unsigned src_bits = linalg_component_byte_size(src_comp) * 8;
	bool src_signed = linalg_component_is_signed_int(src_comp);

	if (src_signed && dst_signed)
	{
		if (src_bits < dst_bits)
		{
			auto *conv = impl.allocate(spv::OpSConvert, dst_type_id);
			conv->add_id(src_id);
			impl.add(conv);
			return conv->id;
		}
		int64_t min_v = -(int64_t(1) << (dst_bits - 1));
		int64_t max_v = (int64_t(1) << (dst_bits - 1)) - 1;
		spv::Id clamped = emit_linalg_glsl_ext3(impl, src_type_id, GLSLstd450SClamp, src_id,
		                                        make_linalg_signed_const(builder, src_bits, min_v),
		                                        make_linalg_signed_const(builder, src_bits, max_v));
		auto *conv = impl.allocate(spv::OpSConvert, dst_type_id);
		conv->add_id(clamped);
		impl.add(conv);
		return conv->id;
	}

	if (!src_signed && !dst_signed)
	{
		if (src_bits < dst_bits)
		{
			auto *conv = impl.allocate(spv::OpUConvert, dst_type_id);
			conv->add_id(src_id);
			impl.add(conv);
			return conv->id;
		}
		uint64_t max_v = (uint64_t(1) << dst_bits) - 1;
		spv::Id clamped = emit_linalg_glsl_ext2(impl, src_type_id, GLSLstd450UMin, src_id,
		                                        make_linalg_unsigned_const(builder, src_bits, max_v));
		auto *conv = impl.allocate(spv::OpUConvert, dst_type_id);
		conv->add_id(clamped);
		impl.add(conv);
		return conv->id;
	}

	if (src_signed && !dst_signed)
	{
		spv::Id zero_s = make_linalg_signed_const(builder, src_bits, 0);
		spv::Id clamped = 0;
		if (src_bits <= dst_bits)
		{
			clamped = emit_linalg_glsl_ext2(impl, src_type_id, GLSLstd450SMax, src_id, zero_s);
		}
		else
		{
			int64_t max_v = int64_t((uint64_t(1) << dst_bits) - 1);
			clamped = emit_linalg_glsl_ext3(impl, src_type_id, GLSLstd450SClamp, src_id,
			                                zero_s, make_linalg_signed_const(builder, src_bits, max_v));
		}
		spv::Id u_src_type = builder.makeUintType(int(src_bits));
		auto *cast = impl.allocate(spv::OpBitcast, u_src_type);
		cast->add_id(clamped);
		impl.add(cast);
		if (src_bits == dst_bits)
			return cast->id;
		auto *conv = impl.allocate(spv::OpUConvert, dst_type_id);
		conv->add_id(cast->id);
		impl.add(conv);
		return conv->id;
	}

	/* !src_signed && dst_signed */
	if (src_bits < dst_bits)
	{
		spv::Id u_dst_type = builder.makeUintType(int(dst_bits));
		auto *conv = impl.allocate(spv::OpUConvert, u_dst_type);
		conv->add_id(src_id);
		impl.add(conv);
		auto *cast = impl.allocate(spv::OpBitcast, dst_type_id);
		cast->add_id(conv->id);
		impl.add(cast);
		return cast->id;
	}

	uint64_t max_v = (uint64_t(1) << (dst_bits - 1)) - 1;
	spv::Id clamped = emit_linalg_glsl_ext2(impl, src_type_id, GLSLstd450UMin, src_id,
	                                        make_linalg_unsigned_const(builder, src_bits, max_v));
	spv::Id u_dst_id = clamped;
	if (src_bits > dst_bits)
	{
		spv::Id u_dst_type = builder.makeUintType(int(dst_bits));
		auto *conv = impl.allocate(spv::OpUConvert, u_dst_type);
		conv->add_id(clamped);
		impl.add(conv);
		u_dst_id = conv->id;
	}
	auto *cast = impl.allocate(spv::OpBitcast, dst_type_id);
	cast->add_id(u_dst_id);
	impl.add(cast);
	return cast->id;
}

/* Unpacks a DXIL vector SSA value (native or packed 4x8-bit / 2xBF16 in i32) into logical_n
 * scalar SSA values in interp_comp's exact SPIR-V scalar type. */
static bool unpack_linalg_vector(Converter::Impl &impl, const llvm::Value *vec_val,
                                 LinAlgComponentType interp_comp, uint32_t expected_logical_n,
                                 Vector<spv::Id> &out_scalars)
{
	uint32_t elems_per_lane = 0, logical_n = 0;
	if (!resolve_linalg_vector_packing(vec_val->getType(), interp_comp, expected_logical_n,
	                                   &elems_per_lane, &logical_n))
		return false;

	auto *vt = llvm::cast<llvm::VectorType>(vec_val->getType());
	const llvm::Type *lane_llvm_ty = vt->getVectorElementType();
	spv::Id lane_spv_ty = impl.get_type_id(lane_llvm_ty);
	auto &builder = impl.builder();
	bool alu_fp8 = linalg_use_alu_fp8(impl, interp_comp);
	spv::Id comp_spv_ty = alu_fp8 ? builder.makeUintType(8) : get_linalg_scalar_type_id(impl, uint32_t(interp_comp));
	if (!lane_spv_ty || !comp_spv_ty)
		return false;

	spv::Id vec_id = impl.get_id_for_value(vec_val);
	out_scalars.clear();
	out_scalars.reserve(logical_n);

	if (elems_per_lane == 1)
	{
		bool interp_signed = linalg_component_is_signed_int(interp_comp);
		bool carrier_bitcast =
		    (lane_llvm_ty->isIntegerTy() && linalg_component_is_non_ieee_float(interp_comp));

		for (uint32_t i = 0; i < logical_n; i++)
		{
			auto *ext = impl.allocate(spv::OpCompositeExtract, lane_spv_ty);
			ext->add_id(vec_id);
			ext->add_literal(i);
			impl.add(ext);

			spv::Id elem_id = 0;
			if (carrier_bitcast)
			{
				unsigned comp_bits = linalg_component_byte_size(interp_comp) * 8;
				spv::Id raw_u_ty = builder.makeUintType(int(comp_bits));
				spv::Id cur = ext->id;
				if (builder.getScalarTypeWidth(lane_spv_ty) != comp_bits)
				{
					auto *narrow = impl.allocate(spv::OpUConvert, raw_u_ty);
					narrow->add_id(cur);
					impl.add(narrow);
					cur = narrow->id;
				}
				if (raw_u_ty != comp_spv_ty)
				{
					auto *cast = impl.allocate(spv::OpBitcast, comp_spv_ty);
					cast->add_id(cur);
					impl.add(cast);
					elem_id = cast->id;
				}
				else
				{
					elem_id = cur;
				}
			}
			else if (alu_fp8)
			{
				spv::Id f16_val = convert_dxil_scalar_to_linalg_component(
				    impl, ext->id, lane_llvm_ty, interp_signed, LinAlgComponentType::F16);
				if (!f16_val)
					return false;
				elem_id = emit_f16_to_fp8(impl, f16_val, interp_comp);
			}
			else
			{
				elem_id = convert_dxil_scalar_to_linalg_component(
				    impl, ext->id, lane_llvm_ty, interp_signed, interp_comp);
			}
			if (!elem_id)
				return false;
			out_scalars.push_back(elem_id);
		}
		return true;
	}

	/* Packed i32 carrier: 4x8-bit or 2x16-bit (BFloat16). */
	unsigned elem_bits = 32u / elems_per_lane;
	spv::Id u32_type = builder.makeUintType(32);
	spv::Id raw_u_type = builder.makeUintType(int(elem_bits));
	uint32_t num_lanes = vt->getVectorNumElements();

	for (uint32_t lane = 0; lane < num_lanes && out_scalars.size() < logical_n; lane++)
	{
		auto *ext_lane = impl.allocate(spv::OpCompositeExtract, u32_type);
		ext_lane->add_id(vec_id);
		ext_lane->add_literal(lane);
		impl.add(ext_lane);

		for (uint32_t sub = 0; sub < elems_per_lane && out_scalars.size() < logical_n; sub++)
		{
			auto *bf = impl.allocate(spv::OpBitFieldUExtract, u32_type);
			bf->add_id(ext_lane->id);
			bf->add_id(builder.makeUintConstant(sub * elem_bits));
			bf->add_id(builder.makeUintConstant(elem_bits));
			impl.add(bf);

			auto *narrow = impl.allocate(spv::OpUConvert, raw_u_type);
			narrow->add_id(bf->id);
			impl.add(narrow);

			spv::Id elem_id = narrow->id;
			if (raw_u_type != comp_spv_ty)
			{
				auto *cast = impl.allocate(spv::OpBitcast, comp_spv_ty);
				cast->add_id(elem_id);
				impl.add(cast);
				elem_id = cast->id;
			}
			out_scalars.push_back(elem_id);
		}
	}
	return out_scalars.size() == logical_n;
}

/* Packs logical_n scalar SSA values (in dst_comp's SPIR-V scalar type) into a DXIL vector SSA value. */
static spv::Id pack_linalg_vector(Converter::Impl &impl, const Vector<spv::Id> &scalars,
                                  LinAlgComponentType dst_comp, const llvm::Type *dst_vec_llvm_ty)
{
	uint32_t elems_per_lane = 0, logical_n = 0;
	if (!resolve_linalg_vector_packing(dst_vec_llvm_ty, dst_comp, uint32_t(scalars.size()),
	                                   &elems_per_lane, &logical_n))
		return 0;

	auto *vt = llvm::cast<llvm::VectorType>(dst_vec_llvm_ty);
	const llvm::Type *lane_llvm_ty = vt->getVectorElementType();
	spv::Id dst_vec_spv_ty = impl.get_type_id(dst_vec_llvm_ty);
	spv::Id lane_spv_ty = impl.get_type_id(lane_llvm_ty);
	if (!dst_vec_spv_ty || !lane_spv_ty)
		return 0;

	auto &builder = impl.builder();
	bool alu_fp8 = linalg_use_alu_fp8(impl, dst_comp);
	Vector<spv::Id> lane_ids;
	lane_ids.reserve(vt->getVectorNumElements());

	if (elems_per_lane == 1)
	{
		bool carrier_bitcast =
		    (lane_llvm_ty->isIntegerTy() && linalg_component_is_non_ieee_float(dst_comp));
		for (uint32_t i = 0; i < logical_n; i++)
		{
			spv::Id out_lane = 0;
			if (carrier_bitcast)
			{
				unsigned comp_bits = linalg_component_byte_size(dst_comp) * 8;
				spv::Id raw_u_ty = builder.makeUintType(int(comp_bits));
				if (alu_fp8)
				{
					out_lane = scalars[i];
				}
				else
				{
					auto *cast = impl.allocate(spv::OpBitcast, raw_u_ty);
					cast->add_id(scalars[i]);
					impl.add(cast);
					out_lane = cast->id;
				}
				if (raw_u_ty != lane_spv_ty)
				{
					auto *widen = impl.allocate(spv::OpUConvert, lane_spv_ty);
					widen->add_id(out_lane);
					impl.add(widen);
					out_lane = widen->id;
				}
			}
			else if (alu_fp8)
			{
				spv::Id f16_val = emit_fp8_to_f16(impl, scalars[i], dst_comp);
				if (!f16_val)
					return 0;
				out_lane = convert_linalg_component_to_dxil_scalar(impl, f16_val, LinAlgComponentType::F16, lane_llvm_ty);
			}
			else
			{
				out_lane = convert_linalg_component_to_dxil_scalar(impl, scalars[i], dst_comp, lane_llvm_ty);
			}
			if (!out_lane)
				return 0;
			lane_ids.push_back(out_lane);
		}
	}
	else
	{
		unsigned elem_bits = 32u / elems_per_lane;
		spv::Id u32_type = builder.makeUintType(32);
		spv::Id raw_u_type = builder.makeUintType(int(elem_bits));
		spv::Id comp_spv_ty = alu_fp8 ? raw_u_type : get_linalg_scalar_type_id(impl, uint32_t(dst_comp));
		uint32_t num_lanes = vt->getVectorNumElements();

		for (uint32_t lane = 0; lane < num_lanes; lane++)
		{
			spv::Id word = builder.makeUintConstant(0);
			for (uint32_t sub = 0; sub < elems_per_lane; sub++)
			{
				uint32_t idx = lane * elems_per_lane + sub;
				if (idx >= logical_n)
					break;
				spv::Id raw_val = scalars[idx];
				if (comp_spv_ty != raw_u_type)
				{
					auto *cast = impl.allocate(spv::OpBitcast, raw_u_type);
					cast->add_id(raw_val);
					impl.add(cast);
					raw_val = cast->id;
				}
				auto *widen = impl.allocate(spv::OpUConvert, u32_type);
				widen->add_id(raw_val);
				impl.add(widen);

				auto *ins = impl.allocate(spv::OpBitFieldInsert, u32_type);
				ins->add_id(word);
				ins->add_id(widen->id);
				ins->add_id(builder.makeUintConstant(sub * elem_bits));
				ins->add_id(builder.makeUintConstant(elem_bits));
				impl.add(ins);
				word = ins->id;
			}
			lane_ids.push_back(word);
		}
	}

	auto *ctor = impl.allocate(spv::OpCompositeConstruct, dst_vec_spv_ty);
	for (spv::Id id : lane_ids)
		ctor->add_id(id);
	impl.add(ctor);
	return ctor->id;
}

/* Emits a scalar load of one LinAlgComponentType element from a RawBuffer SRV (SSBO or BDA) at byte_addr_id. */
static spv::Id load_linalg_raw_element(Converter::Impl &impl,
                                       const Converter::Impl::ResourceMeta &meta,
                                       spv::Id handle_id,
                                       spv::Id byte_addr_id,
                                       LinAlgComponentType comp)
{
	auto &builder = impl.builder();
	spv::Id u32_type = builder.makeUintType(32);
	spv::Id target_type = linalg_use_alu_fp8(impl, comp) ? builder.makeUintType(8)
	                                                    : get_linalg_scalar_type_id(impl, uint32_t(comp));
	uint32_t elem_bytes = linalg_component_byte_size(comp);
	if (!target_type || elem_bytes == 0)
		return 0;

	ReferenceVkMemoryModel vkmm = meta.vkmm;
	if (impl.execution_mode_meta.memory_model == spv::MemoryModelVulkan)
		vkmm.non_private = true;

	auto load_u32_word = [&](spv::Id word_idx_id) -> spv::Id {
		if (meta.storage == spv::StorageClassStorageBuffer)
		{
			spv::Id ssbo = get_buffer_alias_handle(impl, meta, handle_id, RawType::Integer, RawWidth::B32, 1);
			if (!ssbo)
				return 0;
			auto *chain = impl.allocate(spv::OpAccessChain,
			                            builder.makePointer(spv::StorageClassStorageBuffer, u32_type));
			chain->add_id(ssbo);
			chain->add_id(builder.makeUintConstant(0));
			chain->add_id(word_idx_id);
			impl.add(chain);

			auto *ld = impl.allocate(spv::OpLoad, u32_type);
			ld->add_id(chain->id);
			add_vkmm_access_qualifiers(impl, ld, vkmm);
			impl.add(ld);
			return ld->id;
		}
		if (meta.storage == spv::StorageClassPhysicalStorageBuffer)
		{
			spv::Id arr_ty = get_or_create_linalg_bda_array_type(impl, u32_type, 4);
			auto *cast = impl.allocate(spv::OpBitcast,
			                           builder.makePointer(spv::StorageClassPhysicalStorageBuffer, arr_ty));
			cast->add_id(handle_id);
			impl.add(cast);

			auto *chain = impl.allocate(spv::OpAccessChain,
			                            builder.makePointer(spv::StorageClassPhysicalStorageBuffer, u32_type));
			chain->add_id(cast->id);
			chain->add_id(word_idx_id);
			impl.add(chain);

			auto *ld = impl.allocate(spv::OpLoad, u32_type);
			ld->add_id(chain->id);
			ld->add_literal(spv::MemoryAccessAlignedMask);
			ld->add_literal(4u);
			add_vkmm_access_qualifiers(impl, ld, vkmm);
			impl.add(ld);
			return ld->id;
		}
		return 0;
	};

	if (elem_bytes == 1)
	{
		spv::Id u8_type = builder.makeUintType(8);
		spv::Id byte_val = 0;
		if (meta.storage == spv::StorageClassStorageBuffer)
		{
			spv::Id ssbo = get_buffer_alias_handle(impl, meta, handle_id, RawType::Integer, RawWidth::B8, 1);
			if (!ssbo)
				return 0;
			auto *chain = impl.allocate(spv::OpAccessChain,
			                            builder.makePointer(spv::StorageClassStorageBuffer, u8_type));
			chain->add_id(ssbo);
			chain->add_id(builder.makeUintConstant(0));
			chain->add_id(byte_addr_id);
			impl.add(chain);

			auto *ld = impl.allocate(spv::OpLoad, u8_type);
			ld->add_id(chain->id);
			add_vkmm_access_qualifiers(impl, ld, vkmm);
			impl.add(ld);
			byte_val = ld->id;
		}
		else if (meta.storage == spv::StorageClassPhysicalStorageBuffer)
		{
			spv::Id arr_ty = get_or_create_linalg_bda_array_type(impl, u8_type, 1);
			auto *cast = impl.allocate(spv::OpBitcast,
			                           builder.makePointer(spv::StorageClassPhysicalStorageBuffer, arr_ty));
			cast->add_id(handle_id);
			impl.add(cast);

			auto *chain = impl.allocate(spv::OpAccessChain,
			                            builder.makePointer(spv::StorageClassPhysicalStorageBuffer, u8_type));
			chain->add_id(cast->id);
			chain->add_id(byte_addr_id);
			impl.add(chain);

			auto *ld = impl.allocate(spv::OpLoad, u8_type);
			ld->add_id(chain->id);
			ld->add_literal(spv::MemoryAccessAlignedMask);
			ld->add_literal(1u);
			add_vkmm_access_qualifiers(impl, ld, vkmm);
			impl.add(ld);
			byte_val = ld->id;
		}
		else
		{
			return 0;
		}
		if (u8_type == target_type)
			return byte_val;
		auto *bc = impl.allocate(spv::OpBitcast, target_type);
		bc->add_id(byte_val);
		impl.add(bc);
		return bc->id;
	}

	auto *word_idx = impl.allocate(spv::OpShiftRightLogical, u32_type);
	word_idx->add_id(byte_addr_id);
	word_idx->add_id(builder.makeUintConstant(2));
	impl.add(word_idx);

	spv::Id w0 = load_u32_word(word_idx->id);
	if (!w0)
		return 0;

	if (elem_bytes == 2)
	{
		auto *byte_sub = impl.allocate(spv::OpBitwiseAnd, u32_type);
		byte_sub->add_id(byte_addr_id);
		byte_sub->add_id(builder.makeUintConstant(2));
		impl.add(byte_sub);

		auto *bit_off = impl.allocate(spv::OpShiftLeftLogical, u32_type);
		bit_off->add_id(byte_sub->id);
		bit_off->add_id(builder.makeUintConstant(3));
		impl.add(bit_off);

		auto *ext16 = impl.allocate(spv::OpBitFieldUExtract, u32_type);
		ext16->add_id(w0);
		ext16->add_id(bit_off->id);
		ext16->add_id(builder.makeUintConstant(16));
		impl.add(ext16);

		spv::Id u16_type = builder.makeUintType(16);
		auto *narrow = impl.allocate(spv::OpUConvert, u16_type);
		narrow->add_id(ext16->id);
		impl.add(narrow);
		if (u16_type == target_type)
			return narrow->id;
		auto *bc = impl.allocate(spv::OpBitcast, target_type);
		bc->add_id(narrow->id);
		impl.add(bc);
		return bc->id;
	}

	if (elem_bytes == 4)
	{
		if (u32_type == target_type)
			return w0;
		auto *bc = impl.allocate(spv::OpBitcast, target_type);
		bc->add_id(w0);
		impl.add(bc);
		return bc->id;
	}

	if (elem_bytes == 8)
	{
		auto *word_idx_hi = impl.allocate(spv::OpIAdd, u32_type);
		word_idx_hi->add_id(word_idx->id);
		word_idx_hi->add_id(builder.makeUintConstant(1));
		impl.add(word_idx_hi);

		spv::Id w1 = load_u32_word(word_idx_hi->id);
		if (!w1)
			return 0;

		spv::Id u64_type = builder.makeUintType(64);
		auto *lo64 = impl.allocate(spv::OpUConvert, u64_type);
		lo64->add_id(w0);
		impl.add(lo64);

		auto *hi64 = impl.allocate(spv::OpUConvert, u64_type);
		hi64->add_id(w1);
		impl.add(hi64);

		auto *hi_sh = impl.allocate(spv::OpShiftLeftLogical, u64_type);
		hi_sh->add_id(hi64->id);
		hi_sh->add_id(builder.makeUintConstant(32));
		impl.add(hi_sh);

		auto *comb = impl.allocate(spv::OpBitwiseOr, u64_type);
		comb->add_id(lo64->id);
		comb->add_id(hi_sh->id);
		impl.add(comb);
		if (u64_type == target_type)
			return comb->id;
		auto *bc = impl.allocate(spv::OpBitcast, target_type);
		bc->add_id(comb->id);
		impl.add(bc);
		return bc->id;
	}

	return 0;
}

/* Emits a 4-byte aligned u32 word load from a RawBuffer SRV (SSBO or BDA) at byte_addr_id. */
static spv::Id load_linalg_u32_word(Converter::Impl &impl,
                                    const Converter::Impl::ResourceMeta &meta,
                                    spv::Id handle_id,
                                    spv::Id byte_addr_id)
{
	auto &builder = impl.builder();
	spv::Id u32_type = builder.makeUintType(32);

	ReferenceVkMemoryModel vkmm = meta.vkmm;
	if (impl.execution_mode_meta.memory_model == spv::MemoryModelVulkan)
		vkmm.non_private = true;

	auto *word_idx = impl.allocate(spv::OpShiftRightLogical, u32_type);
	word_idx->add_id(byte_addr_id);
	word_idx->add_id(builder.makeUintConstant(2));
	impl.add(word_idx);

	if (meta.storage == spv::StorageClassStorageBuffer)
	{
		spv::Id ssbo = get_buffer_alias_handle(impl, meta, handle_id, RawType::Integer, RawWidth::B32, 1);
		if (!ssbo)
			return 0;
		auto *chain = impl.allocate(spv::OpAccessChain,
		                            builder.makePointer(spv::StorageClassStorageBuffer, u32_type));
		chain->add_id(ssbo);
		chain->add_id(builder.makeUintConstant(0));
		chain->add_id(word_idx->id);
		impl.add(chain);

		auto *ld = impl.allocate(spv::OpLoad, u32_type);
		ld->add_id(chain->id);
		add_vkmm_access_qualifiers(impl, ld, vkmm);
		impl.add(ld);
		return ld->id;
	}
	if (meta.storage == spv::StorageClassPhysicalStorageBuffer)
	{
		spv::Id arr_ty = get_or_create_linalg_bda_array_type(impl, u32_type, 4);
		auto *cast = impl.allocate(spv::OpBitcast,
		                           builder.makePointer(spv::StorageClassPhysicalStorageBuffer, arr_ty));
		cast->add_id(handle_id);
		impl.add(cast);

		auto *chain = impl.allocate(spv::OpAccessChain,
		                            builder.makePointer(spv::StorageClassPhysicalStorageBuffer, u32_type));
		chain->add_id(cast->id);
		chain->add_id(word_idx->id);
		impl.add(chain);

		auto *ld = impl.allocate(spv::OpLoad, u32_type);
		ld->add_id(chain->id);
		ld->add_literal(spv::MemoryAccessAlignedMask);
		ld->add_literal(4u);
		add_vkmm_access_qualifiers(impl, ld, vkmm);
		impl.add(ld);
		return ld->id;
	}
	return 0;
}

struct LinAlgAtomicTargetInfo
{
	spv::Op atomic_op = spv::OpNop;
	spv::Id atomic_elem_type = 0;
	RawType raw_type = RawType::Integer;
	RawWidth raw_width = RawWidth::B32;
	uint32_t elem_bytes = 4;
	uint32_t shift_log2 = 2;
};

static bool resolve_linalg_atomic_target(Converter::Impl &impl, LinAlgComponentType comp,
                                         bool is_ssbo, LinAlgAtomicTargetInfo *out)
{
	auto &builder = impl.builder();
	*out = {};

	switch (comp)
	{
	case LinAlgComponentType::F32:
		builder.addExtension("SPV_EXT_shader_atomic_float_add");
		builder.addCapability(spv::CapabilityAtomicFloat32AddEXT);
		out->atomic_op = spv::OpAtomicFAddEXT;
		out->atomic_elem_type = builder.makeFloatType(32);
		out->raw_type = RawType::Float;
		out->raw_width = RawWidth::B32;
		out->elem_bytes = 4;
		out->shift_log2 = 2;
		return true;

	case LinAlgComponentType::F16:
		if (is_ssbo && !impl.execution_mode_meta.native_16bit_operations)
		{
			LOGE("Linear Algebra F16 SSBO atomic accumulate requires native 16-bit operations.\n");
			return false;
		}
		builder.addExtension("SPV_EXT_shader_atomic_float_add");
		builder.addExtension("SPV_EXT_shader_atomic_float16_add");
		builder.addCapability(spv::CapabilityAtomicFloat16AddEXT);
		out->atomic_op = spv::OpAtomicFAddEXT;
		out->atomic_elem_type = builder.makeFloatType(16);
		out->raw_type = RawType::Float;
		out->raw_width = RawWidth::B16;
		out->elem_bytes = 2;
		out->shift_log2 = 1;
		return true;

	case LinAlgComponentType::I32:
	case LinAlgComponentType::U32:
		out->atomic_op = spv::OpAtomicIAdd;
		out->atomic_elem_type = builder.makeUintType(32);
		out->raw_type = RawType::Integer;
		out->raw_width = RawWidth::B32;
		out->elem_bytes = 4;
		out->shift_log2 = 2;
		return true;

	default:
		LOGE("Linear Algebra atomic accumulate does not support component type %u.\n", uint32_t(comp));
		return false;
	}
}

/* Emits a scalar buffer atomic add (OpAtomicFAddEXT or OpAtomicIAdd) into a RawBuffer UAV at byte_addr_id. */
static bool emit_linalg_buffer_atomic_add_scalar(Converter::Impl &impl,
                                                 const Converter::Impl::ResourceMeta &meta,
                                                 spv::Id handle_id,
                                                 const LinAlgAtomicTargetInfo &info,
                                                 spv::Id byte_addr_id,
                                                 spv::Id val_id,
                                                 bool val_is_signed_int)
{
	auto &builder = impl.builder();
	spv::Id u32_type = builder.makeUintType(32);

	auto *elem_idx = impl.allocate(spv::OpShiftRightLogical, u32_type);
	elem_idx->add_id(byte_addr_id);
	elem_idx->add_id(builder.makeUintConstant(info.shift_log2));
	impl.add(elem_idx);

	spv::Id ptr_id = 0;
	if (meta.storage == spv::StorageClassStorageBuffer)
	{
		spv::Id ssbo = get_buffer_alias_handle(impl, meta, handle_id, info.raw_type, info.raw_width, 1);
		if (!ssbo)
			return false;
		auto *chain = impl.allocate(spv::OpAccessChain,
		                            builder.makePointer(spv::StorageClassStorageBuffer, info.atomic_elem_type));
		chain->add_id(ssbo);
		chain->add_id(builder.makeUintConstant(0));
		chain->add_id(elem_idx->id);
		impl.add(chain);
		ptr_id = chain->id;
	}
	else if (meta.storage == spv::StorageClassPhysicalStorageBuffer)
	{
		spv::Id arr_ty = get_or_create_linalg_bda_array_type(impl, info.atomic_elem_type, info.elem_bytes);
		auto *cast = impl.allocate(spv::OpBitcast,
		                           builder.makePointer(spv::StorageClassPhysicalStorageBuffer, arr_ty));
		cast->add_id(handle_id);
		impl.add(cast);

		auto *chain = impl.allocate(spv::OpAccessChain,
		                            builder.makePointer(spv::StorageClassPhysicalStorageBuffer, info.atomic_elem_type));
		chain->add_id(cast->id);
		chain->add_id(elem_idx->id);
		impl.add(chain);
		ptr_id = chain->id;
	}
	else
	{
		LOGE("Linear Algebra atomic accumulate: unsupported storage class %u.\n", unsigned(meta.storage));
		return false;
	}

	spv::Id atomic_val = val_id;
	if (val_is_signed_int)
	{
		auto *bc = impl.allocate(spv::OpBitcast, info.atomic_elem_type);
		bc->add_id(atomic_val);
		impl.add(bc);
		atomic_val = bc->id;
	}

	auto *atomic_op = impl.allocate(info.atomic_op, info.atomic_elem_type);
	atomic_op->add_id(ptr_id);
	atomic_op->add_id(builder.getAtomicDeviceScopeId());
	atomic_op->add_id(builder.makeUintConstant(0));
	atomic_op->add_id(atomic_val);
	impl.add(atomic_op);
	return true;
}

struct LinAlgHelperBufferBinding
{
	bool is_ssbo = false;
	spv::Id global_var_id = 0;  /* Non-zero when SSBO is a module-level OpVariable (no parameter needed). */
	spv::Id param_type_id = 0;  /* Non-zero when a buffer pointer parameter must be passed to the helper. */
	spv::Id param_arg_id = 0;   /* Caller SSA value to pass for param_type_id. */
};

/* Resolves the exact %_ptr_StorageBuffer_%BlockStruct type of a descriptor-indexed SSBO handle
 * without creating synthetic pointer types or mutating SpvBuilder caches. */
static spv::Id resolve_linalg_ssbo_block_ptr_type(Converter::Impl &impl,
                                                  const llvm::Value *handle_val,
                                                  spv::Id ssbo_id,
                                                  RawType raw_type,
                                                  RawWidth raw_width)
{
	auto &builder = impl.builder();

	auto extract_block_ptr = [&](const Converter::Impl::ResourceReference &ref) -> spv::Id {
		spv::Id var_id = ref.var_id;
		for (const auto &alias : ref.var_alias_group)
		{
			if (alias.declaration.type == raw_type &&
			    alias.declaration.width == raw_width &&
			    alias.declaration.vecsize == 1)
			{
				var_id = alias.var_id;
				break;
			}
		}
		if (!var_id)
			return 0;
		spv::Instruction *inst = builder.getInstruction(var_id);
		if (!inst || inst->getOpCode() != spv::OpVariable)
			return 0;
		spv::Id deref = builder.getDerefTypeId(var_id);
		if (builder.isArrayType(deref))
			deref = builder.getContainedTypeId(deref);
		return builder.makePointer(spv::StorageClassStorageBuffer, deref);
	};

	if (handle_val)
	{
		auto uav_itr = impl.llvm_value_to_uav_resource_index_map.find(handle_val);
		if (uav_itr != impl.llvm_value_to_uav_resource_index_map.end() &&
		    uav_itr->second < impl.uav_index_to_reference.size())
		{
			if (spv::Id pt = extract_block_ptr(impl.uav_index_to_reference[uav_itr->second]))
				return pt;
		}
		auto srv_itr = impl.llvm_value_to_srv_resource_index_map.find(handle_val);
		if (srv_itr != impl.llvm_value_to_srv_resource_index_map.end() &&
		    srv_itr->second < impl.srv_index_to_reference.size())
		{
			if (spv::Id pt = extract_block_ptr(impl.srv_index_to_reference[srv_itr->second]))
				return pt;
		}
		auto ann_itr = impl.llvm_annotate_handle_uses.find(handle_val);
		if (ann_itr != impl.llvm_annotate_handle_uses.end())
		{
			if (spv::Id pt = extract_block_ptr(ann_itr->second.reference))
				return pt;
		}
	}

	/* Fallback: locate the defining OpAccessChain in emitted CFG IR to read its exact pointer type. */
	for (const auto &bm : impl.metas)
	{
		if (!bm || !bm->node)
			continue;
		for (const Operation *op : bm->node->ir.operations)
		{
			if (op && op->id == ssbo_id && op->type_id)
				return op->type_id;
		}
	}
	return 0;
}

static bool prepare_linalg_helper_buffer(Converter::Impl &impl,
                                         const llvm::Value *handle_val,
                                         const Converter::Impl::ResourceMeta &meta,
                                         spv::Id handle_id,
                                         RawType raw_type,
                                         RawWidth raw_width,
                                         spv::Id elem_spv_type,
                                         uint32_t elem_bytes,
                                         LinAlgHelperBufferBinding *out)
{
	auto &builder = impl.builder();
	*out = {};

	if (meta.storage == spv::StorageClassStorageBuffer)
	{
		out->is_ssbo = true;
		spv::Id ssbo_id = get_buffer_alias_handle(impl, meta, handle_id, raw_type, raw_width, 1);
		if (!ssbo_id)
			return false;
		spv::Instruction *ssbo_inst = builder.getInstruction(ssbo_id);
		if (ssbo_inst && ssbo_inst->getOpCode() == spv::OpVariable)
		{
			out->global_var_id = ssbo_id;
		}
		else
		{
			/* Descriptor-indexed SSBO: pass %_ptr_StorageBuffer_%BlockStruct with VariablePointersStorageBuffer
			 * so the helper uses ordinary OpAccessChain %p_buf %uint_0 %elem_idx (no OpPtrAccessChain). */
			spv::Id block_ptr_type = resolve_linalg_ssbo_block_ptr_type(impl, handle_val, ssbo_id, raw_type, raw_width);
			if (!block_ptr_type)
			{
				LOGE("Linear Algebra helper: failed to resolve block pointer type for descriptor-indexed SSBO.\n");
				return false;
			}
			builder.addCapability(spv::CapabilityVariablePointersStorageBuffer);
			out->param_type_id = block_ptr_type;
			out->param_arg_id = ssbo_id;
		}
		return true;
	}

	if (meta.storage == spv::StorageClassPhysicalStorageBuffer)
	{
		out->is_ssbo = false;
		spv::Id arr_ty = get_or_create_linalg_bda_array_type(impl, elem_spv_type, elem_bytes);
		out->param_type_id = builder.makePointer(spv::StorageClassPhysicalStorageBuffer, arr_ty);
		auto *cast = impl.allocate(spv::OpBitcast, out->param_type_id);
		cast->add_id(handle_id);
		impl.add(cast);
		out->param_arg_id = cast->id;
		return true;
	}

	return false;
}

/* Helper function loop for Wave/TG 338 LinAlgMatrixAccumulateToDescriptor. */
static bool emit_linalg_wave_accumulate_to_descriptor(Converter::Impl &impl, const llvm::CallInst *instruction,
                                                      const LinAlgMatrixType &mat)
{
	uint32_t layout_raw = 0;
	if (!resolve_linalg_layout_constant(instruction->getOperand(5), &layout_raw))
		return false;

	spv::CooperativeMatrixLayout spv_layout = spv::CooperativeMatrixLayoutRowMajorKHR;
	spv::Id stride_id = 0;
	if (!resolve_descriptor_layout_and_stride(impl, mat, LinAlgMatrixLayout(layout_raw),
	                                          instruction->getOperand(4), &spv_layout, &stride_id))
		return false;

	const llvm::Value *handle_val = instruction->getOperand(2);
	spv::Id handle_id = impl.get_id_for_value(handle_val);
	auto meta_itr = impl.handle_to_resource_meta.find(handle_id);
	if (meta_itr == impl.handle_to_resource_meta.end())
		return false;
	const auto &meta = meta_itr->second;

	bool is_ssbo = (meta.storage == spv::StorageClassStorageBuffer);
	bool is_bda = (meta.storage == spv::StorageClassPhysicalStorageBuffer);
	if (!is_ssbo && !is_bda)
	{
		LOGE("Linear Algebra MatrixAccumulateToDescriptor: unsupported storage class %u.\n", unsigned(meta.storage));
		return false;
	}

	auto comp = LinAlgComponentType(mat.component);
	LinAlgAtomicTargetInfo info = {};
	if (!resolve_linalg_atomic_target(impl, comp, is_ssbo, &info))
		return false;

	LinAlgHelperBufferBinding buf = {};
	if (!prepare_linalg_helper_buffer(impl, handle_val, meta, handle_id,
	                                  info.raw_type, info.raw_width,
	                                  info.atomic_elem_type, info.elem_bytes, &buf))
		return false;

	auto &builder = impl.builder();
	builder.addExtension("SPV_EXT_cooperative_matrix_maintenance1");
	builder.addCapability(spv::CapabilityCooperativeMatrixGetCoordinateEXT);

	spv::Id mat_val_id = impl.get_id_for_value(instruction->getOperand(1));
	spv::Id mat_type_id = impl.get_type_id(instruction->getOperand(1)->getType());
	spv::Id elem_spv_type = get_linalg_scalar_type_id(impl, mat.component);
	if (!mat_type_id || !elem_spv_type)
		return false;

	spv::Id temp_mat_var = impl.create_variable(spv::StorageClassFunction, mat_type_id);
	auto *store_mat = impl.allocate(spv::OpStore);
	store_mat->add_id(temp_mat_var);
	store_mat->add_id(mat_val_id);
	impl.add(store_mat);

	spv::Id u32_type = builder.makeUintType(32);
	spv::Id uvec2_type = builder.makeVectorType(u32_type, 2);
	spv::Id bool_type = builder.makeBoolType();
	spv::Id mat_ptr_type = builder.makePointer(spv::StorageClassFunction, mat_type_id);
	spv::Id offset_id = impl.get_id_for_value(instruction->getOperand(3));
	bool is_col_major = (spv_layout == spv::CooperativeMatrixLayoutColumnMajorKHR);
	bool val_is_signed_int = linalg_component_is_signed_int(comp);

	auto *saved_build_point = builder.getBuildPoint();
	Vector<spv::Id> param_types = { mat_ptr_type, u32_type, u32_type };
	if (buf.param_type_id)
		param_types.push_back(buf.param_type_id);

	spv::Block *entry = nullptr;
	auto *func = builder.makeFunctionEntry(spv::NoPrecision, builder.makeVoidType(),
	                                       "LinAlgAccumToDesc", param_types, {}, &entry);
	spv::Id p_mat_ptr = func->getParamId(0);
	spv::Id p_base_off = func->getParamId(1);
	spv::Id p_stride = func->getParamId(2);
	spv::Id p_buf = buf.param_type_id ? func->getParamId(3) : buf.global_var_id;

	auto *loaded_mat = builder.addInstruction(mat_type_id, spv::OpLoad);
	loaded_mat->addIdOperand(p_mat_ptr);
	auto *len = builder.addInstruction(u32_type, spv::OpCooperativeMatrixLengthKHR);
	len->addIdOperand(mat_type_id);

	auto *header = func->newBlock(builder.getUniqueId());
	auto *body = func->newBlock(builder.getUniqueId());
	auto *cont = func->newBlock(builder.getUniqueId());
	auto *merge = func->newBlock(builder.getUniqueId());

	builder.createBranch(header);
	builder.setBuildPoint(header);
	auto *phi_i = builder.addInstruction(u32_type, spv::OpPhi);
	auto *cond = builder.addInstruction(bool_type, spv::OpULessThan);
	cond->addIdOperand(phi_i->getResultId());
	cond->addIdOperand(len->getResultId());
	builder.createLoopMerge(merge, cont, 0);
	builder.createConditionalBranch(cond->getResultId(), body, merge);

	builder.setBuildPoint(body);
	{
		auto *coord = builder.addInstruction(uvec2_type, spv::OpCooperativeMatrixGetCoordinateEXT);
		coord->addIdOperand(loaded_mat->getResultId());
		coord->addIdOperand(phi_i->getResultId());

		auto *row = builder.addInstruction(u32_type, spv::OpCompositeExtract);
		row->addIdOperand(coord->getResultId());
		row->addImmediateOperand(0);
		auto *col = builder.addInstruction(u32_type, spv::OpCompositeExtract);
		col->addIdOperand(coord->getResultId());
		col->addImmediateOperand(1);

		spv::Id major_idx = is_col_major ? col->getResultId() : row->getResultId();
		spv::Id minor_idx = is_col_major ? row->getResultId() : col->getResultId();

		auto *major_bytes = builder.addInstruction(u32_type, spv::OpIMul);
		major_bytes->addIdOperand(major_idx);
		major_bytes->addIdOperand(p_stride);

		auto *minor_bytes = builder.addInstruction(u32_type, spv::OpIMul);
		minor_bytes->addIdOperand(minor_idx);
		minor_bytes->addIdOperand(builder.makeUintConstant(info.elem_bytes));

		auto *addr0 = builder.addInstruction(u32_type, spv::OpIAdd);
		addr0->addIdOperand(p_base_off);
		addr0->addIdOperand(major_bytes->getResultId());

		auto *byte_addr = builder.addInstruction(u32_type, spv::OpIAdd);
		byte_addr->addIdOperand(addr0->getResultId());
		byte_addr->addIdOperand(minor_bytes->getResultId());

		auto *elem_idx = builder.addInstruction(u32_type, spv::OpShiftRightLogical);
		elem_idx->addIdOperand(byte_addr->getResultId());
		elem_idx->addIdOperand(builder.makeUintConstant(info.shift_log2));

		auto *elem_ptr = builder.addInstruction(
		    builder.makePointer(spv::StorageClassFunction, elem_spv_type), spv::OpInBoundsAccessChain);
		elem_ptr->addIdOperand(p_mat_ptr);
		elem_ptr->addIdOperand(phi_i->getResultId());

		auto *val = builder.addInstruction(elem_spv_type, spv::OpLoad);
		val->addIdOperand(elem_ptr->getResultId());
		spv::Id atomic_val = val->getResultId();
		if (val_is_signed_int)
		{
			auto *bc = builder.addInstruction(info.atomic_elem_type, spv::OpBitcast);
			bc->addIdOperand(atomic_val);
			atomic_val = bc->getResultId();
		}

		spv::Id dst_ptr = 0;
		if (buf.is_ssbo)
		{
			auto *chain = builder.addInstruction(
			    builder.makePointer(spv::StorageClassStorageBuffer, info.atomic_elem_type), spv::OpAccessChain);
			chain->addIdOperand(p_buf);
			chain->addIdOperand(builder.makeUintConstant(0));
			chain->addIdOperand(elem_idx->getResultId());
			dst_ptr = chain->getResultId();
		}
		else
		{
			auto *chain = builder.addInstruction(
			    builder.makePointer(spv::StorageClassPhysicalStorageBuffer, info.atomic_elem_type), spv::OpAccessChain);
			chain->addIdOperand(p_buf);
			chain->addIdOperand(elem_idx->getResultId());
			dst_ptr = chain->getResultId();
		}

		auto *atomic_op = builder.addInstruction(info.atomic_elem_type, info.atomic_op);
		atomic_op->addIdOperand(dst_ptr);
		atomic_op->addIdOperand(builder.getAtomicDeviceScopeId());
		atomic_op->addIdOperand(builder.makeUintConstant(0));
		atomic_op->addIdOperand(atomic_val);
	}
	builder.createBranch(cont);

	builder.setBuildPoint(cont);
	auto *i_next = builder.addInstruction(u32_type, spv::OpIAdd);
	i_next->addIdOperand(phi_i->getResultId());
	i_next->addIdOperand(builder.makeUintConstant(1));
	builder.createBranch(header);

	phi_i->addIdOperand(builder.makeUintConstant(0));
	phi_i->addIdOperand(entry->getId());
	phi_i->addIdOperand(i_next->getResultId());
	phi_i->addIdOperand(cont->getId());

	builder.setBuildPoint(merge);
	builder.makeReturn();
	builder.setBuildPoint(saved_build_point);

	auto *call = impl.allocate(spv::OpFunctionCall, builder.makeVoidType());
	call->add_id(func->getId());
	call->add_id(temp_mat_var);
	call->add_id(offset_id);
	call->add_id(stride_id);
	if (buf.param_arg_id)
		call->add_id(buf.param_arg_id);
	impl.add(call);
	return true;
}

/* Thread-scope 338 LinAlgMatrixAccumulateToDescriptor: outer-product O(M+N) struct -> atomic add. */
static bool emit_linalg_thread_accumulate_to_descriptor(Converter::Impl &impl, const llvm::CallInst *instruction,
                                                        const LinAlgMatrixType &mat)
{
	spv::CooperativeMatrixLayout spv_layout = spv::CooperativeMatrixLayoutRowMajorKHR;
	spv::Id eff_stride_id = 0;
	if (!resolve_descriptor_layout_and_stride(impl, mat, LinAlgMatrixLayout::OuterProductOptimal,
	                                          instruction->getOperand(4), &spv_layout, &eff_stride_id))
		return false;

	spv::Id handle_id = impl.get_id_for_value(instruction->getOperand(2));
	auto meta_itr = impl.handle_to_resource_meta.find(handle_id);
	if (meta_itr == impl.handle_to_resource_meta.end())
		return false;
	const auto &meta = meta_itr->second;

	bool is_ssbo = (meta.storage == spv::StorageClassStorageBuffer);
	bool is_bda = (meta.storage == spv::StorageClassPhysicalStorageBuffer);
	if (!is_ssbo && !is_bda)
		return false;

	auto comp = LinAlgComponentType(mat.component);
	LinAlgAtomicTargetInfo info = {};
	if (!resolve_linalg_atomic_target(impl, comp, is_ssbo, &info))
		return false;

	auto &builder = impl.builder();
	spv::Id u32_type = builder.makeUintType(32);
	spv::Id elem_type = get_linalg_scalar_type_id(impl, mat.component);
	if (!elem_type)
		return false;

	spv::Id vec_a_type = builder.makeVectorType(elem_type, int(mat.rows));
	spv::Id vec_b_type = builder.makeVectorType(elem_type, int(mat.cols));
	spv::Id mat_id = impl.get_id_for_value(instruction->getOperand(1));
	spv::Id base_off_id = impl.get_id_for_value(instruction->getOperand(3));

	auto *vec_a = impl.allocate(spv::OpCompositeExtract, vec_a_type);
	vec_a->add_id(mat_id);
	vec_a->add_literal(0);
	impl.add(vec_a);

	auto *vec_b = impl.allocate(spv::OpCompositeExtract, vec_b_type);
	vec_b->add_id(mat_id);
	vec_b->add_literal(1);
	impl.add(vec_b);

	bool is_float = linalg_component_is_float(comp);
	bool is_signed_int = linalg_component_is_signed_int(comp);
	spv::Op mul_op = is_float ? spv::OpFMul : spv::OpIMul;

	/* Small outer products (M * N <= 64): clean unrolled emission. */
	if (uint64_t(mat.rows) * uint64_t(mat.cols) <= 64)
	{
		Vector<spv::Id> a_elems(mat.rows), b_elems(mat.cols);
		for (uint32_t r = 0; r < mat.rows; r++)
		{
			auto *ea = impl.allocate(spv::OpCompositeExtract, elem_type);
			ea->add_id(vec_a->id);
			ea->add_literal(r);
			impl.add(ea);
			a_elems[r] = ea->id;
		}
		for (uint32_t c = 0; c < mat.cols; c++)
		{
			auto *eb = impl.allocate(spv::OpCompositeExtract, elem_type);
			eb->add_id(vec_b->id);
			eb->add_literal(c);
			impl.add(eb);
			b_elems[c] = eb->id;
		}

		for (uint32_t r = 0; r < mat.rows; r++)
		{
			auto *row_off = impl.allocate(spv::OpIMul, u32_type);
			row_off->add_id(builder.makeUintConstant(r));
			row_off->add_id(eff_stride_id);
			impl.add(row_off);

			auto *row_base = impl.allocate(spv::OpIAdd, u32_type);
			row_base->add_id(base_off_id);
			row_base->add_id(row_off->id);
			impl.add(row_base);

			for (uint32_t c = 0; c < mat.cols; c++)
			{
				auto *prod = impl.allocate(mul_op, elem_type);
				prod->add_id(a_elems[r]);
				prod->add_id(b_elems[c]);
				impl.add(prod);

				spv::Id elem_addr = row_base->id;
				if (c != 0)
				{
					auto *add_c = impl.allocate(spv::OpIAdd, u32_type);
					add_c->add_id(elem_addr);
					add_c->add_id(builder.makeUintConstant(c * info.elem_bytes));
					impl.add(add_c);
					elem_addr = add_c->id;
				}
				if (!emit_linalg_buffer_atomic_add_scalar(impl, meta, handle_id, info, elem_addr,
				                                          prod->id, is_signed_int))
					return false;
			}
		}
		return true;
	}

	/* Large outer products (M * N > 64): compact 2D structured loop helper function. */
	LinAlgHelperBufferBinding buf = {};
	if (!prepare_linalg_helper_buffer(impl, instruction->getOperand(2), meta, handle_id,
	                                  info.raw_type, info.raw_width,
	                                  info.atomic_elem_type, info.elem_bytes, &buf))
		return false;

	auto *saved_build_point = builder.getBuildPoint();
	spv::Id bool_type = builder.makeBoolType();
	Vector<spv::Id> param_types = { vec_a_type, vec_b_type, u32_type, u32_type };
	if (buf.param_type_id)
		param_types.push_back(buf.param_type_id);

	spv::Block *entry = nullptr;
	auto *func = builder.makeFunctionEntry(spv::NoPrecision, builder.makeVoidType(),
	                                       "LinAlgOuterAccum", param_types, {}, &entry);
	spv::Id p_va = func->getParamId(0);
	spv::Id p_vb = func->getParamId(1);
	spv::Id p_base_off = func->getParamId(2);
	spv::Id p_stride = func->getParamId(3);
	spv::Id p_buf = buf.param_type_id ? func->getParamId(4) : buf.global_var_id;

	auto *r_hdr = func->newBlock(builder.getUniqueId());
	auto *r_body = func->newBlock(builder.getUniqueId());
	auto *c_hdr = func->newBlock(builder.getUniqueId());
	auto *c_body = func->newBlock(builder.getUniqueId());
	auto *c_cont = func->newBlock(builder.getUniqueId());
	auto *c_merge = func->newBlock(builder.getUniqueId());
	auto *r_cont = func->newBlock(builder.getUniqueId());
	auto *r_merge = func->newBlock(builder.getUniqueId());

	builder.createBranch(r_hdr);
	builder.setBuildPoint(r_hdr);
	auto *phi_r = builder.addInstruction(u32_type, spv::OpPhi);
	auto *r_cond = builder.addInstruction(bool_type, spv::OpULessThan);
	r_cond->addIdOperand(phi_r->getResultId());
	r_cond->addIdOperand(builder.makeUintConstant(mat.rows));
	builder.createLoopMerge(r_merge, r_cont, 0);
	builder.createConditionalBranch(r_cond->getResultId(), r_body, r_merge);

	builder.setBuildPoint(r_body);
	auto *a_r = builder.addInstruction(elem_type, spv::OpVectorExtractDynamic);
	a_r->addIdOperand(p_va);
	a_r->addIdOperand(phi_r->getResultId());
	auto *r_off = builder.addInstruction(u32_type, spv::OpIMul);
	r_off->addIdOperand(phi_r->getResultId());
	r_off->addIdOperand(p_stride);
	auto *r_base = builder.addInstruction(u32_type, spv::OpIAdd);
	r_base->addIdOperand(p_base_off);
	r_base->addIdOperand(r_off->getResultId());
	builder.createBranch(c_hdr);

	builder.setBuildPoint(c_hdr);
	auto *phi_c = builder.addInstruction(u32_type, spv::OpPhi);
	auto *c_cond = builder.addInstruction(bool_type, spv::OpULessThan);
	c_cond->addIdOperand(phi_c->getResultId());
	c_cond->addIdOperand(builder.makeUintConstant(mat.cols));
	builder.createLoopMerge(c_merge, c_cont, 0);
	builder.createConditionalBranch(c_cond->getResultId(), c_body, c_merge);

	builder.setBuildPoint(c_body);
	{
		auto *b_c = builder.addInstruction(elem_type, spv::OpVectorExtractDynamic);
		b_c->addIdOperand(p_vb);
		b_c->addIdOperand(phi_c->getResultId());
		auto *prod = builder.addInstruction(elem_type, mul_op);
		prod->addIdOperand(a_r->getResultId());
		prod->addIdOperand(b_c->getResultId());
		spv::Id atomic_val = prod->getResultId();
		if (is_signed_int)
		{
			auto *bc = builder.addInstruction(info.atomic_elem_type, spv::OpBitcast);
			bc->addIdOperand(atomic_val);
			atomic_val = bc->getResultId();
		}
		auto *c_off = builder.addInstruction(u32_type, spv::OpIMul);
		c_off->addIdOperand(phi_c->getResultId());
		c_off->addIdOperand(builder.makeUintConstant(info.elem_bytes));
		auto *byte_addr = builder.addInstruction(u32_type, spv::OpIAdd);
		byte_addr->addIdOperand(r_base->getResultId());
		byte_addr->addIdOperand(c_off->getResultId());
		auto *elem_idx = builder.addInstruction(u32_type, spv::OpShiftRightLogical);
		elem_idx->addIdOperand(byte_addr->getResultId());
		elem_idx->addIdOperand(builder.makeUintConstant(info.shift_log2));

		spv::Id dst_ptr = 0;
		if (buf.is_ssbo)
		{
			auto *chain = builder.addInstruction(
			    builder.makePointer(spv::StorageClassStorageBuffer, info.atomic_elem_type), spv::OpAccessChain);
			chain->addIdOperand(p_buf);
			chain->addIdOperand(builder.makeUintConstant(0));
			chain->addIdOperand(elem_idx->getResultId());
			dst_ptr = chain->getResultId();
		}
		else
		{
			auto *chain = builder.addInstruction(
			    builder.makePointer(spv::StorageClassPhysicalStorageBuffer, info.atomic_elem_type), spv::OpAccessChain);
			chain->addIdOperand(p_buf);
			chain->addIdOperand(elem_idx->getResultId());
			dst_ptr = chain->getResultId();
		}

		auto *atomic_op = builder.addInstruction(info.atomic_elem_type, info.atomic_op);
		atomic_op->addIdOperand(dst_ptr);
		atomic_op->addIdOperand(builder.getAtomicDeviceScopeId());
		atomic_op->addIdOperand(builder.makeUintConstant(0));
		atomic_op->addIdOperand(atomic_val);
	}
	builder.createBranch(c_cont);

	builder.setBuildPoint(c_cont);
	auto *c_next = builder.addInstruction(u32_type, spv::OpIAdd);
	c_next->addIdOperand(phi_c->getResultId());
	c_next->addIdOperand(builder.makeUintConstant(1));
	builder.createBranch(c_hdr);
	phi_c->addIdOperand(builder.makeUintConstant(0));
	phi_c->addIdOperand(r_body->getId());
	phi_c->addIdOperand(c_next->getResultId());
	phi_c->addIdOperand(c_cont->getId());

	builder.setBuildPoint(c_merge);
	builder.createBranch(r_cont);

	builder.setBuildPoint(r_cont);
	auto *r_next = builder.addInstruction(u32_type, spv::OpIAdd);
	r_next->addIdOperand(phi_r->getResultId());
	r_next->addIdOperand(builder.makeUintConstant(1));
	builder.createBranch(r_hdr);
	phi_r->addIdOperand(builder.makeUintConstant(0));
	phi_r->addIdOperand(entry->getId());
	phi_r->addIdOperand(r_next->getResultId());
	phi_r->addIdOperand(r_cont->getId());

	builder.setBuildPoint(r_merge);
	builder.makeReturn();
	builder.setBuildPoint(saved_build_point);

	auto *call = impl.allocate(spv::OpFunctionCall, builder.makeVoidType());
	call->add_id(func->getId());
	call->add_id(vec_a->id);
	call->add_id(vec_b->id);
	call->add_id(base_off_id);
	call->add_id(eff_stride_id);
	if (buf.param_arg_id)
		call->add_id(buf.param_arg_id);
	impl.add(call);
	return true;
}

static bool emit_linalg_accumulate_to_descriptor(Converter::Impl &impl, const llvm::CallInst *instruction,
                                                 const LinAlgModuleTypes &types)
{
	const LinAlgMatrixType *mat = types.find(instruction->getOperand(1)->getType());
	if (!mat)
		return false;

	if (mat->scope == uint32_t(LinAlgMatrixScope::Thread))
		return emit_linalg_thread_accumulate_to_descriptor(impl, instruction, *mat);
	return emit_linalg_wave_accumulate_to_descriptor(impl, instruction, *mat);
}

/* Helper function loop for Wave/TG 339 LinAlgMatrixAccumulateToMemory. */
static bool emit_linalg_accumulate_to_memory(Converter::Impl &impl, const llvm::CallInst *instruction,
                                             const LinAlgModuleTypes &types)
{
	const llvm::Value *mat_val = instruction->getOperand(1);
	const LinAlgMatrixType *mat = types.find(mat_val->getType());
	if (!mat)
		return false;

	uint32_t layout_raw = 0;
	if (!resolve_linalg_layout_constant(instruction->getOperand(5), &layout_raw))
		return false;
	bool is_col_major = (LinAlgMatrixLayout(layout_raw) == LinAlgMatrixLayout::ColMajor);

	const llvm::Value *memory_val = instruction->getOperand(2);
	const llvm::Value *offset_val = instruction->getOperand(3);
	auto *ptr_type = llvm::dyn_cast<llvm::PointerType>(memory_val->getType());
	if (!ptr_type)
		return false;

	auto &builder = impl.builder();
	spv::Id u32_type = builder.makeUintType(32);

	/* Decompose TGSM pointer into root OpVariable + optional prefix indices + base element index. */
	const llvm::Value *root_val = nullptr;
	Vector<std::pair<bool, spv::Id>> prefix_steps; /* {is_struct_const_literal, id_or_const_id} */
	Vector<spv::Id> dynamic_prefix_args;
	spv::Id base_elem_idx_id = 0;
	const llvm::Type *elem_llvm_type = nullptr;

	const llvm::Type *pointee_type = ptr_type->getPointerElementType();
	if (auto *arr_type = llvm::dyn_cast<llvm::ArrayType>(pointee_type))
	{
		root_val = memory_val;
		elem_llvm_type = arr_type->getArrayElementType();
		base_elem_idx_id = get_u32_index_id(impl, offset_val);
		if (!base_elem_idx_id)
			return false;
	}
	else
	{
		const llvm::Value *gep_base = nullptr;
		Vector<const llvm::Value *> indices;
		if (!extract_gep_operands(memory_val, &gep_base, indices) || indices.size() < 2)
		{
			LOGE("Linear Algebra MatrixAccumulateToMemory: groupshared operand must be an array pointer or GEP.\n");
			return false;
		}
		auto *first_idx = llvm::dyn_cast<llvm::ConstantInt>(indices[0]);
		if (!first_idx || first_idx->getUniqueInteger().getZExtValue() != 0)
		{
			LOGE("Linear Algebra MatrixAccumulateToMemory: first GEP index must be constant 0.\n");
			return false;
		}
		auto *base_ptr_ty = llvm::dyn_cast<llvm::PointerType>(gep_base->getType());
		if (!base_ptr_ty)
			return false;
		const llvm::Type *cur_ty = base_ptr_ty->getPointerElementType();
		for (size_t i = 1; i + 1 < indices.size(); i++)
		{
			if (auto *at = llvm::dyn_cast<llvm::ArrayType>(cur_ty))
			{
				cur_ty = at->getArrayElementType();
				spv::Id idx_id = get_u32_index_id(impl, indices[i]);
				if (!idx_id)
					return false;
				prefix_steps.push_back({ false, spv::Id(dynamic_prefix_args.size()) });
				dynamic_prefix_args.push_back(idx_id);
			}
			else if (auto *st = llvm::dyn_cast<llvm::StructType>(cur_ty))
			{
				auto *field_ci = llvm::dyn_cast<llvm::ConstantInt>(indices[i]);
				if (!field_ci)
					return false;
				uint64_t field_idx = field_ci->getUniqueInteger().getZExtValue();
				if (field_idx >= st->getStructNumElements())
					return false;
				cur_ty = st->getStructElementType(unsigned(field_idx));
				prefix_steps.push_back({ true, builder.makeUintConstant(uint32_t(field_idx)) });
			}
			else
			{
				return false;
			}
		}
		if (!llvm::isa<llvm::ArrayType>(cur_ty))
		{
			LOGE("Linear Algebra MatrixAccumulateToMemory: final groupshared GEP container must be an array.\n");
			return false;
		}
		root_val = gep_base;
		elem_llvm_type = pointee_type;
		spv::Id last_u32 = get_u32_index_id(impl, indices.back());
		spv::Id off_u32 = get_u32_index_id(impl, offset_val);
		if (!last_u32 || !off_u32)
			return false;
		auto *sum_idx = impl.allocate(spv::OpIAdd, u32_type);
		sum_idx->add_id(last_u32);
		sum_idx->add_id(off_u32);
		impl.add(sum_idx);
		base_elem_idx_id = sum_idx->id;
	}

	spv::Id tgsm_root_var = impl.get_id_for_value(root_val);
	spv::Instruction *root_inst = builder.getInstruction(tgsm_root_var);
	if (!root_inst || root_inst->getOpCode() != spv::OpVariable)
	{
		LOGE("Linear Algebra MatrixAccumulateToMemory: groupshared base must resolve to a Workgroup variable.\n");
		return false;
	}

	const llvm::GlobalVariable *gv = find_tgsm_root_global(root_val);
	bool is_raw_u32_tgsm = (gv && impl.group_shared_raw_u32.count(gv) != 0);
	spv::Id tgsm_elem_spv_type = get_tgsm_element_spv_type(impl, root_val, elem_llvm_type);

	auto comp = LinAlgComponentType(mat->component);
	bool use_f32_cas_loop = false;
	LinAlgAtomicTargetInfo info = {};

	if (is_raw_u32_tgsm)
	{
		if (tgsm_elem_spv_type != u32_type)
		{
			LOGE("Linear Algebra MatrixAccumulateToMemory: raw-u32 groupshared element type must be scalar u32.\n");
			return false;
		}
		if (comp == LinAlgComponentType::F32)
		{
			use_f32_cas_loop = true;
		}
		else if (comp == LinAlgComponentType::I32 || comp == LinAlgComponentType::U32)
		{
			if (!resolve_linalg_atomic_target(impl, comp, false, &info))
				return false;
		}
		else
		{
			LOGE("Linear Algebra MatrixAccumulateToMemory: component %u cannot atomically accumulate into raw-u32 TGSM.\n",
			     mat->component);
			return false;
		}
	}
	else
	{
		if (!resolve_linalg_atomic_target(impl, comp, false, &info))
			return false;
		if (tgsm_elem_spv_type != info.atomic_elem_type)
		{
			LOGE("Linear Algebra MatrixAccumulateToMemory: groupshared element type does not match matrix component %u.\n",
			     mat->component);
			return false;
		}
	}

	builder.addExtension("SPV_EXT_cooperative_matrix_maintenance1");
	builder.addCapability(spv::CapabilityCooperativeMatrixGetCoordinateEXT);

	spv::Id mat_id = impl.get_id_for_value(mat_val);
	spv::Id mat_type_id = impl.get_type_id(mat_val->getType());
	spv::Id mat_elem_spv_type = get_linalg_scalar_type_id(impl, mat->component);
	spv::Id stride_id = get_u32_index_id(impl, instruction->getOperand(4));
	if (!mat_type_id || !mat_elem_spv_type || !stride_id)
		return false;

	spv::Id temp_mat_var = impl.create_variable(spv::StorageClassFunction, mat_type_id);
	auto *store_mat = impl.allocate(spv::OpStore);
	store_mat->add_id(temp_mat_var);
	store_mat->add_id(mat_id);
	impl.add(store_mat);

	auto *saved_build_point = builder.getBuildPoint();
	spv::Id uvec2_type = builder.makeVectorType(u32_type, 2);
	spv::Id bool_type = builder.makeBoolType();
	spv::Id mat_ptr_type = builder.makePointer(spv::StorageClassFunction, mat_type_id);

	Vector<spv::Id> param_types = { mat_ptr_type, u32_type, u32_type };
	for (size_t i = 0; i < dynamic_prefix_args.size(); i++)
		param_types.push_back(u32_type);

	spv::Block *entry = nullptr;
	auto *func = builder.makeFunctionEntry(spv::NoPrecision, builder.makeVoidType(),
	                                       "LinAlgAccumToMem", param_types, {}, &entry);
	spv::Id p_mat_ptr = func->getParamId(0);
	spv::Id p_base_idx = func->getParamId(1);
	spv::Id p_stride = func->getParamId(2);

	auto *loaded_mat = builder.addInstruction(mat_type_id, spv::OpLoad);
	loaded_mat->addIdOperand(p_mat_ptr);
	auto *len = builder.addInstruction(u32_type, spv::OpCooperativeMatrixLengthKHR);
	len->addIdOperand(mat_type_id);

	auto *header = func->newBlock(builder.getUniqueId());
	auto *body = func->newBlock(builder.getUniqueId());
	spv::Block *cas_hdr = use_f32_cas_loop ? func->newBlock(builder.getUniqueId()) : nullptr;
	spv::Block *cas_done = use_f32_cas_loop ? func->newBlock(builder.getUniqueId()) : nullptr;
	auto *cont = func->newBlock(builder.getUniqueId());
	auto *merge = func->newBlock(builder.getUniqueId());

	builder.createBranch(header);
	builder.setBuildPoint(header);
	auto *phi_i = builder.addInstruction(u32_type, spv::OpPhi);
	auto *cond = builder.addInstruction(bool_type, spv::OpULessThan);
	cond->addIdOperand(phi_i->getResultId());
	cond->addIdOperand(len->getResultId());
	builder.createLoopMerge(merge, cont, 0);
	builder.createConditionalBranch(cond->getResultId(), body, merge);

	builder.setBuildPoint(body);
	{
		auto *coord = builder.addInstruction(uvec2_type, spv::OpCooperativeMatrixGetCoordinateEXT);
		coord->addIdOperand(loaded_mat->getResultId());
		coord->addIdOperand(phi_i->getResultId());

		auto *row = builder.addInstruction(u32_type, spv::OpCompositeExtract);
		row->addIdOperand(coord->getResultId());
		row->addImmediateOperand(0);
		auto *col = builder.addInstruction(u32_type, spv::OpCompositeExtract);
		col->addIdOperand(coord->getResultId());
		col->addImmediateOperand(1);

		spv::Id major_idx = is_col_major ? col->getResultId() : row->getResultId();
		spv::Id minor_idx = is_col_major ? row->getResultId() : col->getResultId();

		auto *major_off = builder.addInstruction(u32_type, spv::OpIMul);
		major_off->addIdOperand(major_idx);
		major_off->addIdOperand(p_stride);

		auto *idx0 = builder.addInstruction(u32_type, spv::OpIAdd);
		idx0->addIdOperand(p_base_idx);
		idx0->addIdOperand(major_off->getResultId());

		auto *elem_idx = builder.addInstruction(u32_type, spv::OpIAdd);
		elem_idx->addIdOperand(idx0->getResultId());
		elem_idx->addIdOperand(minor_idx);

		auto *elem_ptr = builder.addInstruction(
		    builder.makePointer(spv::StorageClassFunction, mat_elem_spv_type), spv::OpInBoundsAccessChain);
		elem_ptr->addIdOperand(p_mat_ptr);
		elem_ptr->addIdOperand(phi_i->getResultId());

		auto *val = builder.addInstruction(mat_elem_spv_type, spv::OpLoad);
		val->addIdOperand(elem_ptr->getResultId());

		auto *dst_chain = builder.addInstruction(
		    builder.makePointer(spv::StorageClassWorkgroup, tgsm_elem_spv_type), spv::OpInBoundsAccessChain);
		dst_chain->addIdOperand(tgsm_root_var);
		for (const auto &step : prefix_steps)
		{
			if (step.first)
				dst_chain->addIdOperand(step.second);
			else
				dst_chain->addIdOperand(func->getParamId(3 + int(step.second)));
		}
		dst_chain->addIdOperand(elem_idx->getResultId());

		spv::Id wg_scope = builder.makeUintConstant(uint32_t(spv::ScopeWorkgroup));
		spv::Id relaxed_sem = builder.makeUintConstant(0);

		if (use_f32_cas_loop)
		{
			/* Software CAS float-add for group_shared_raw_u32 Workgroup arrays. */
			spv::Id f32_type = builder.makeFloatType(32);
			auto *init_bits = builder.addInstruction(u32_type, spv::OpAtomicLoad);
			init_bits->addIdOperand(dst_chain->getResultId());
			init_bits->addIdOperand(wg_scope);
			init_bits->addIdOperand(relaxed_sem);

			builder.createBranch(cas_hdr);

			builder.setBuildPoint(cas_hdr);
			auto *phi_exp = builder.addInstruction(u32_type, spv::OpPhi);
			auto *cur_f = builder.addInstruction(f32_type, spv::OpBitcast);
			cur_f->addIdOperand(phi_exp->getResultId());
			auto *sum_f = builder.addInstruction(f32_type, spv::OpFAdd);
			sum_f->addIdOperand(cur_f->getResultId());
			sum_f->addIdOperand(val->getResultId());
			auto *sum_u = builder.addInstruction(u32_type, spv::OpBitcast);
			sum_u->addIdOperand(sum_f->getResultId());

			auto *prev_u = builder.addInstruction(u32_type, spv::OpAtomicCompareExchange);
			prev_u->addIdOperand(dst_chain->getResultId());
			prev_u->addIdOperand(wg_scope);
			prev_u->addIdOperand(relaxed_sem);
			prev_u->addIdOperand(relaxed_sem);
			prev_u->addIdOperand(sum_u->getResultId());
			prev_u->addIdOperand(phi_exp->getResultId());

			auto *cas_ok = builder.addInstruction(bool_type, spv::OpIEqual);
			cas_ok->addIdOperand(prev_u->getResultId());
			cas_ok->addIdOperand(phi_exp->getResultId());

			phi_exp->addIdOperand(init_bits->getResultId());
			phi_exp->addIdOperand(body->getId());
			phi_exp->addIdOperand(prev_u->getResultId());
			phi_exp->addIdOperand(cas_hdr->getId());

			builder.createLoopMerge(cas_done, cas_hdr, 0);
			builder.createConditionalBranch(cas_ok->getResultId(), cas_done, cas_hdr);
			builder.setBuildPoint(cas_done);
		}
		else
		{
			spv::Id atomic_val = val->getResultId();
			if (linalg_component_is_signed_int(comp))
			{
				auto *bc = builder.addInstruction(info.atomic_elem_type, spv::OpBitcast);
				bc->addIdOperand(atomic_val);
				atomic_val = bc->getResultId();
			}
			auto *atomic_op = builder.addInstruction(info.atomic_elem_type, info.atomic_op);
			atomic_op->addIdOperand(dst_chain->getResultId());
			atomic_op->addIdOperand(wg_scope);
			atomic_op->addIdOperand(relaxed_sem);
			atomic_op->addIdOperand(atomic_val);
		}
	}
	builder.createBranch(cont);

	builder.setBuildPoint(cont);
	auto *i_next = builder.addInstruction(u32_type, spv::OpIAdd);
	i_next->addIdOperand(phi_i->getResultId());
	i_next->addIdOperand(builder.makeUintConstant(1));
	builder.createBranch(header);

	phi_i->addIdOperand(builder.makeUintConstant(0));
	phi_i->addIdOperand(entry->getId());
	phi_i->addIdOperand(i_next->getResultId());
	phi_i->addIdOperand(cont->getId());

	builder.setBuildPoint(merge);
	builder.makeReturn();
	builder.setBuildPoint(saved_build_point);

	auto *call = impl.allocate(spv::OpFunctionCall, builder.makeVoidType());
	call->add_id(func->getId());
	call->add_id(temp_mat_var);
	call->add_id(base_elem_idx_id);
	call->add_id(stride_id);
	for (spv::Id arg : dynamic_prefix_args)
		call->add_id(arg);
	impl.add(call);
	return true;
}

/* Bit-exact ALU FP8 (E4M3FN / E5M2) -> F16 decoder (SpvBuilder mode for loop helpers).
 * Emits zero OpTypeFloat 8 or CapabilityFloat8EXT. */
static spv::Id builder_emit_fp8_to_f16(Converter::Impl &impl, spv::Id byte_u8_id, LinAlgComponentType fp8_comp)
{
	auto &builder = impl.builder();
	spv::Id u32_type = builder.makeUintType(32);
	spv::Id u16_type = builder.makeUintType(16);
	spv::Id f16_type = builder.makeFloatType(16);

	auto *v_op = builder.addInstruction(u32_type, spv::OpUConvert);
	v_op->addIdOperand(byte_u8_id);
	spv::Id v = v_op->getResultId();

	if (fp8_comp == LinAlgComponentType::F8_E5M2)
	{
		auto *sh = builder.addInstruction(u32_type, spv::OpShiftLeftLogical);
		sh->addIdOperand(v);
		sh->addIdOperand(builder.makeUintConstant(8));

		auto *h16 = builder.addInstruction(u16_type, spv::OpUConvert);
		h16->addIdOperand(sh->getResultId());

		auto *bc = builder.addInstruction(f16_type, spv::OpBitcast);
		bc->addIdOperand(h16->getResultId());
		return bc->getResultId();
	}

	spv::Id bool_type = builder.makeBoolType();
	if (!impl.glsl_std450_ext)
		impl.glsl_std450_ext = builder.import("GLSL.std.450");

	auto *sign_mask = builder.addInstruction(u32_type, spv::OpBitwiseAnd);
	sign_mask->addIdOperand(v);
	sign_mask->addIdOperand(builder.makeUintConstant(0x80u));

	auto *sign_h = builder.addInstruction(u32_type, spv::OpShiftLeftLogical);
	sign_h->addIdOperand(sign_mask->getResultId());
	sign_h->addIdOperand(builder.makeUintConstant(8));

	auto *abs8 = builder.addInstruction(u32_type, spv::OpBitwiseAnd);
	abs8->addIdOperand(v);
	abs8->addIdOperand(builder.makeUintConstant(0x7Fu));

	auto *exp8 = builder.addInstruction(u32_type, spv::OpShiftRightLogical);
	exp8->addIdOperand(abs8->getResultId());
	exp8->addIdOperand(builder.makeUintConstant(3));

	auto *mant8 = builder.addInstruction(u32_type, spv::OpBitwiseAnd);
	mant8->addIdOperand(abs8->getResultId());
	mant8->addIdOperand(builder.makeUintConstant(7u));

	auto *norm_exp_add = builder.addInstruction(u32_type, spv::OpIAdd);
	norm_exp_add->addIdOperand(exp8->getResultId());
	norm_exp_add->addIdOperand(builder.makeUintConstant(8));

	auto *norm_exp_sh = builder.addInstruction(u32_type, spv::OpShiftLeftLogical);
	norm_exp_sh->addIdOperand(norm_exp_add->getResultId());
	norm_exp_sh->addIdOperand(builder.makeUintConstant(10));

	auto *norm_mant_sh = builder.addInstruction(u32_type, spv::OpShiftLeftLogical);
	norm_mant_sh->addIdOperand(mant8->getResultId());
	norm_mant_sh->addIdOperand(builder.makeUintConstant(7));

	auto *norm_body = builder.addInstruction(u32_type, spv::OpBitwiseOr);
	norm_body->addIdOperand(norm_exp_sh->getResultId());
	norm_body->addIdOperand(norm_mant_sh->getResultId());

	auto *lead = builder.addInstruction(u32_type, spv::OpExtInst);
	lead->addIdOperand(impl.glsl_std450_ext);
	lead->addImmediateOperand(GLSLstd450FindUMsb);
	lead->addIdOperand(mant8->getResultId());

	auto *sub_exp_add = builder.addInstruction(u32_type, spv::OpIAdd);
	sub_exp_add->addIdOperand(lead->getResultId());
	sub_exp_add->addIdOperand(builder.makeUintConstant(6));

	auto *sub_exp_sh = builder.addInstruction(u32_type, spv::OpShiftLeftLogical);
	sub_exp_sh->addIdOperand(sub_exp_add->getResultId());
	sub_exp_sh->addIdOperand(builder.makeUintConstant(10));

	auto *sub_shift = builder.addInstruction(u32_type, spv::OpISub);
	sub_shift->addIdOperand(builder.makeUintConstant(10));
	sub_shift->addIdOperand(lead->getResultId());

	auto *sub_mant_sh = builder.addInstruction(u32_type, spv::OpShiftLeftLogical);
	sub_mant_sh->addIdOperand(mant8->getResultId());
	sub_mant_sh->addIdOperand(sub_shift->getResultId());

	auto *sub_mant = builder.addInstruction(u32_type, spv::OpBitwiseAnd);
	sub_mant->addIdOperand(sub_mant_sh->getResultId());
	sub_mant->addIdOperand(builder.makeUintConstant(0x3FFu));

	auto *sub_nz = builder.addInstruction(u32_type, spv::OpBitwiseOr);
	sub_nz->addIdOperand(sub_exp_sh->getResultId());
	sub_nz->addIdOperand(sub_mant->getResultId());

	auto *mant_is_zero = builder.addInstruction(bool_type, spv::OpIEqual);
	mant_is_zero->addIdOperand(mant8->getResultId());
	mant_is_zero->addIdOperand(builder.makeUintConstant(0));

	auto *sub_body = builder.addInstruction(u32_type, spv::OpSelect);
	sub_body->addIdOperand(mant_is_zero->getResultId());
	sub_body->addIdOperand(builder.makeUintConstant(0));
	sub_body->addIdOperand(sub_nz->getResultId());

	auto *exp_is_zero = builder.addInstruction(bool_type, spv::OpIEqual);
	exp_is_zero->addIdOperand(exp8->getResultId());
	exp_is_zero->addIdOperand(builder.makeUintConstant(0));

	auto *fin_body = builder.addInstruction(u32_type, spv::OpSelect);
	fin_body->addIdOperand(exp_is_zero->getResultId());
	fin_body->addIdOperand(sub_body->getResultId());
	fin_body->addIdOperand(norm_body->getResultId());

	auto *is_nan = builder.addInstruction(bool_type, spv::OpIEqual);
	is_nan->addIdOperand(abs8->getResultId());
	is_nan->addIdOperand(builder.makeUintConstant(0x7Fu));

	auto *body = builder.addInstruction(u32_type, spv::OpSelect);
	body->addIdOperand(is_nan->getResultId());
	body->addIdOperand(builder.makeUintConstant(0x7E00u));
	body->addIdOperand(fin_body->getResultId());

	auto *h32 = builder.addInstruction(u32_type, spv::OpBitwiseOr);
	h32->addIdOperand(sign_h->getResultId());
	h32->addIdOperand(body->getResultId());

	auto *h16 = builder.addInstruction(u16_type, spv::OpUConvert);
	h16->addIdOperand(h32->getResultId());

	auto *bc = builder.addInstruction(f16_type, spv::OpBitcast);
	bc->addIdOperand(h16->getResultId());
	return bc->getResultId();
}

/* SpvBuilder-mode scalar conversion helper for structured loop functions. */
static spv::Id builder_convert_linalg_scalar_comp(Converter::Impl &impl, spv::Id src_id,
                                                  LinAlgComponentType src_comp,
                                                  LinAlgComponentType dst_comp)
{
	if (src_comp == dst_comp)
		return src_id;

	if (linalg_use_alu_fp8(impl, src_comp))
	{
		spv::Id f16_id = builder_emit_fp8_to_f16(impl, src_id, src_comp);
		if (!f16_id)
			return 0;
		return builder_convert_linalg_scalar_comp(impl, f16_id, LinAlgComponentType::F16, dst_comp);
	}

	spv::Id dst_type_id = get_linalg_scalar_type_id(impl, uint32_t(dst_comp));
	if (!dst_type_id)
		return 0;

	auto &builder = impl.builder();
	bool src_is_float = linalg_component_is_float(src_comp);
	bool dst_is_float = linalg_component_is_float(dst_comp);

	if (src_is_float && dst_is_float)
	{
		auto *conv = builder.addInstruction(dst_type_id, spv::OpFConvert);
		conv->addIdOperand(src_id);
		return conv->getResultId();
	}

	if (!src_is_float && dst_is_float)
	{
		spv::Op int_to_f = linalg_component_is_signed_int(src_comp) ? spv::OpConvertSToF : spv::OpConvertUToF;
		spv::Id target_f = linalg_component_is_non_ieee_float(dst_comp) ? builder.makeFloatType(32) : dst_type_id;
		auto *conv = builder.addInstruction(target_f, int_to_f);
		conv->addIdOperand(src_id);
		spv::Id cur = conv->getResultId();
		if (target_f != dst_type_id)
		{
			auto *fconv = builder.addInstruction(dst_type_id, spv::OpFConvert);
			fconv->addIdOperand(cur);
			cur = fconv->getResultId();
		}
		return cur;
	}

	if (src_is_float && !dst_is_float)
	{
		spv::Id cur = src_id;
		if (linalg_component_is_non_ieee_float(src_comp))
		{
			auto *fconv = builder.addInstruction(builder.makeFloatType(32), spv::OpFConvert);
			fconv->addIdOperand(cur);
			cur = fconv->getResultId();
		}
		spv::Op f_to_int = linalg_component_is_signed_int(dst_comp) ? spv::OpConvertFToS : spv::OpConvertFToU;
		auto *conv = builder.addInstruction(dst_type_id, f_to_int);
		conv->addIdOperand(cur);
		return conv->getResultId();
	}

	unsigned src_bits = linalg_component_byte_size(src_comp) * 8;
	unsigned dst_bits = linalg_component_byte_size(dst_comp) * 8;
	bool src_signed = linalg_component_is_signed_int(src_comp);
	bool dst_signed = linalg_component_is_signed_int(dst_comp);

	if (src_bits == dst_bits)
	{
		auto *bc = builder.addInstruction(dst_type_id, spv::OpBitcast);
		bc->addIdOperand(src_id);
		return bc->getResultId();
	}

	if (src_bits < dst_bits)
	{
		if (src_signed)
		{
			auto *conv = builder.addInstruction(dst_type_id, spv::OpSConvert);
			conv->addIdOperand(src_id);
			return conv->getResultId();
		}
		if (!dst_signed)
		{
			auto *conv = builder.addInstruction(dst_type_id, spv::OpUConvert);
			conv->addIdOperand(src_id);
			return conv->getResultId();
		}
		auto *conv = builder.addInstruction(builder.makeUintType(int(dst_bits)), spv::OpUConvert);
		conv->addIdOperand(src_id);
		auto *bc = builder.addInstruction(dst_type_id, spv::OpBitcast);
		bc->addIdOperand(conv->getResultId());
		return bc->getResultId();
	}

	auto *conv = builder.addInstruction(dst_type_id, dst_signed ? spv::OpSConvert : spv::OpUConvert);
	conv->addIdOperand(src_id);
	return conv->getResultId();
}

/* SpvBuilder-mode raw buffer element loader for large MatVecMul/MatVecMulAdd loop helpers. */
static spv::Id builder_load_linalg_raw_element(Converter::Impl &impl,
                                               bool is_ssbo,
                                               spv::Id buf_id,
                                               spv::Id byte_addr_id,
                                               LinAlgComponentType comp)
{
	auto &builder = impl.builder();
	spv::Id u32_type = builder.makeUintType(32);
	spv::Id target_type = linalg_use_alu_fp8(impl, comp) ? builder.makeUintType(8)
	                                                    : get_linalg_scalar_type_id(impl, uint32_t(comp));
	uint32_t elem_bytes = linalg_component_byte_size(comp);
	if (!target_type || elem_bytes == 0)
		return 0;

	bool vkmm_non_private = (impl.execution_mode_meta.memory_model == spv::MemoryModelVulkan);
	auto add_load_quals = [&](spv::Instruction *ld, uint32_t align) {
		uint32_t mask = 0;
		if (!is_ssbo)
			mask |= spv::MemoryAccessAlignedMask;
		if (vkmm_non_private)
			mask |= spv::MemoryAccessNonPrivatePointerMask;
		if (mask)
		{
			ld->addImmediateOperand(mask);
			if (!is_ssbo)
				ld->addImmediateOperand(align);
		}
	};

	auto load_scalar = [&](spv::Id raw_type, spv::Id idx_id, uint32_t align) -> spv::Id {
		auto *chain = builder.addInstruction(
		    builder.makePointer(is_ssbo ? spv::StorageClassStorageBuffer : spv::StorageClassPhysicalStorageBuffer,
		                        raw_type),
		    spv::OpAccessChain);
		chain->addIdOperand(buf_id);
		if (is_ssbo)
			chain->addIdOperand(builder.makeUintConstant(0));
		chain->addIdOperand(idx_id);
		auto *ld = builder.addInstruction(raw_type, spv::OpLoad);
		ld->addIdOperand(chain->getResultId());
		add_load_quals(ld, align);
		return ld->getResultId();
	};

	if (elem_bytes == 1)
	{
		spv::Id u8_type = builder.makeUintType(8);
		spv::Id b = load_scalar(u8_type, byte_addr_id, 1u);
		if (u8_type == target_type)
			return b;
		auto *bc = builder.addInstruction(target_type, spv::OpBitcast);
		bc->addIdOperand(b);
		return bc->getResultId();
	}

	auto *word_idx = builder.addInstruction(u32_type, spv::OpShiftRightLogical);
	word_idx->addIdOperand(byte_addr_id);
	word_idx->addIdOperand(builder.makeUintConstant(2));
	spv::Id w0 = load_scalar(u32_type, word_idx->getResultId(), 4u);

	if (elem_bytes == 2)
	{
		auto *byte_sub = builder.addInstruction(u32_type, spv::OpBitwiseAnd);
		byte_sub->addIdOperand(byte_addr_id);
		byte_sub->addIdOperand(builder.makeUintConstant(2));
		auto *bit_off = builder.addInstruction(u32_type, spv::OpShiftLeftLogical);
		bit_off->addIdOperand(byte_sub->getResultId());
		bit_off->addIdOperand(builder.makeUintConstant(3));
		auto *ext16 = builder.addInstruction(u32_type, spv::OpBitFieldUExtract);
		ext16->addIdOperand(w0);
		ext16->addIdOperand(bit_off->getResultId());
		ext16->addIdOperand(builder.makeUintConstant(16));
		spv::Id u16_type = builder.makeUintType(16);
		auto *narrow = builder.addInstruction(u16_type, spv::OpUConvert);
		narrow->addIdOperand(ext16->getResultId());
		if (u16_type == target_type)
			return narrow->getResultId();
		auto *bc = builder.addInstruction(target_type, spv::OpBitcast);
		bc->addIdOperand(narrow->getResultId());
		return bc->getResultId();
	}

	if (elem_bytes == 4)
	{
		if (u32_type == target_type)
			return w0;
		auto *bc = builder.addInstruction(target_type, spv::OpBitcast);
		bc->addIdOperand(w0);
		return bc->getResultId();
	}

	if (elem_bytes == 8)
	{
		auto *word_idx_hi = builder.addInstruction(u32_type, spv::OpIAdd);
		word_idx_hi->addIdOperand(word_idx->getResultId());
		word_idx_hi->addIdOperand(builder.makeUintConstant(1));
		spv::Id w1 = load_scalar(u32_type, word_idx_hi->getResultId(), 4u);

		spv::Id u64_type = builder.makeUintType(64);
		auto *lo64 = builder.addInstruction(u64_type, spv::OpUConvert);
		lo64->addIdOperand(w0);
		auto *hi64 = builder.addInstruction(u64_type, spv::OpUConvert);
		hi64->addIdOperand(w1);
		auto *hi_sh = builder.addInstruction(u64_type, spv::OpShiftLeftLogical);
		hi_sh->addIdOperand(hi64->getResultId());
		hi_sh->addIdOperand(builder.makeUintConstant(32));
		auto *comb = builder.addInstruction(u64_type, spv::OpBitwiseOr);
		comb->addIdOperand(lo64->getResultId());
		comb->addIdOperand(hi_sh->getResultId());
		if (u64_type == target_type)
			return comb->getResultId();
		auto *bc = builder.addInstruction(target_type, spv::OpBitcast);
		bc->addIdOperand(comb->getResultId());
		return bc->getResultId();
	}

	return 0;
}

/* SpvBuilder-mode 4-byte aligned u32 word loader for MatVec hardware dot loops. */
static spv::Id builder_load_linalg_u32_word(Converter::Impl &impl,
                                            bool is_ssbo,
                                            spv::Id buf_id,
                                            spv::Id byte_addr_id)
{
	auto &builder = impl.builder();
	spv::Id u32_type = builder.makeUintType(32);
	bool vkmm_non_private = (impl.execution_mode_meta.memory_model == spv::MemoryModelVulkan);

	auto *word_idx = builder.addInstruction(u32_type, spv::OpShiftRightLogical);
	word_idx->addIdOperand(byte_addr_id);
	word_idx->addIdOperand(builder.makeUintConstant(2));

	auto *chain = builder.addInstruction(
	    builder.makePointer(is_ssbo ? spv::StorageClassStorageBuffer : spv::StorageClassPhysicalStorageBuffer,
	                        u32_type),
	    spv::OpAccessChain);
	chain->addIdOperand(buf_id);
	if (is_ssbo)
		chain->addIdOperand(builder.makeUintConstant(0));
	chain->addIdOperand(word_idx->getResultId());

	auto *ld = builder.addInstruction(u32_type, spv::OpLoad);
	ld->addIdOperand(chain->getResultId());
	uint32_t mask = 0;
	if (!is_ssbo)
		mask |= spv::MemoryAccessAlignedMask;
	if (vkmm_non_private)
		mask |= spv::MemoryAccessNonPrivatePointerMask;
	if (mask)
	{
		ld->addImmediateOperand(mask);
		if (!is_ssbo)
			ld->addImmediateOperand(4u);
	}
	return ld->getResultId();
}

enum class LinAlgMatVecDotMode
{
	Scalar,
	Int8Dot4,
	Float16Dot2F16,
	Float16Dot2F32,
};

static constexpr size_t kMaxLinAlgViewResolutionSteps = 4096;

static bool linalg_consume_view_step(size_t &steps)
{
	if (++steps > kMaxLinAlgViewResolutionSteps)
	{
		LOGE("Linear Algebra thread matrix view resolution exceeded step budget (%zu).\n",
		     kMaxLinAlgViewResolutionSteps);
		return false;
	}
	return true;
}

static const llvm::Value *strip_linalg_ptr_casts_and_geps(const llvm::Value *ptr, size_t &steps)
{
	while (ptr)
	{
		if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(ptr))
		{
			if (!linalg_consume_view_step(steps))
				return nullptr;
			ptr = gep->getOperand(0);
			continue;
		}
		if (auto *cast = llvm::dyn_cast<llvm::CastInst>(ptr))
		{
			if (cast->getOpcode() == llvm::Instruction::BitCast)
			{
				if (!linalg_consume_view_step(steps))
					return nullptr;
				ptr = cast->getOperand(0);
				continue;
			}
		}
		break;
	}
	return ptr;
}

static bool linalg_is_benign_pointer_intrinsic(const llvm::CallInst *call)
{
	const llvm::Function *callee = call ? call->getCalledFunction() : nullptr;
	if (!callee)
		return false;
	const auto &name = callee->getName();
	auto matches_prefix = [&](const char *prefix, size_t len) -> bool {
		if (name.size() < len || memcmp(name.data(), prefix, len) != 0)
			return false;
		return name.size() == len || name[len] == '.';
	};
	return matches_prefix("llvm.lifetime.start", 19) ||
	       matches_prefix("llvm.lifetime.end", 17) ||
	       matches_prefix("llvm.dbg.declare", 16) ||
	       matches_prefix("llvm.dbg.value", 14);
}

static bool linalg_spv_id_dominates_current_block(Converter::Impl &impl, spv::Id id)
{
	if (!id || !impl.current_bb)
		return false;

	auto &builder = impl.builder();
	if (spv::Instruction *global_inst = builder.getInstruction(id))
	{
		if (global_inst->getOpCode() == spv::OpVariable &&
		    builder.getStorageClass(id) != spv::StorageClassFunction)
			return true;
	}

	auto use_bb_itr = impl.bb_map.find(impl.current_bb);
	if (use_bb_itr == impl.bb_map.end() || !use_bb_itr->second || !use_bb_itr->second->node)
		return false;
	const CFGNode *use_node = use_bb_itr->second->node;
	auto &cache = impl.linalg.function_view_cache;

	auto index_node_defs = [&](const CFGNode *node) {
		auto &scanned = cache.spv_node_scanned[node];
		const size_t phi_count = node->ir.phi.size();
		for (size_t i = scanned.first; i < phi_count; i++)
		{
			if (node->ir.phi[i].id)
				cache.spv_id_def_node[node->ir.phi[i].id] = node;
		}
		scanned.first = phi_count;

		const size_t op_count = node->ir.operations.size();
		for (size_t i = scanned.second; i < op_count; i++)
		{
			const Operation *op = node->ir.operations[i];
			if (op && op->id)
				cache.spv_id_def_node[op->id] = node;
		}
		scanned.second = op_count;
	};

	const CFGNode *def_node = nullptr;
	auto def_itr = cache.spv_id_def_node.find(id);
	if (def_itr == cache.spv_id_def_node.end())
	{
		/* Incrementally index any operations emitted into use_node since the last check.
		 * Anything already emitted into use_node strictly precedes the current emission point. */
		index_node_defs(use_node);
		def_itr = cache.spv_id_def_node.find(id);
	}

	if (def_itr != cache.spv_id_def_node.end())
	{
		def_node = def_itr->second;
	}
	else
	{
		/* Step 1: incrementally index predecessor blocks until id is located.
		 * Each emitted SPIR-V operation is scanned at most once per function. */
		Vector<const CFGNode *> queue;
		UnorderedSet<const CFGNode *> seen;
		queue.push_back(use_node);
		seen.insert(use_node);
		for (size_t qi = 0; qi < queue.size(); qi++)
		{
			const CFGNode *n = queue[qi];
			if (n != use_node)
			{
				index_node_defs(n);
				def_itr = cache.spv_id_def_node.find(id);
				if (def_itr != cache.spv_id_def_node.end())
				{
					def_node = def_itr->second;
					break;
				}
			}
			for (const CFGNode *pred : n->get_pred())
			{
				if (pred && seen.insert(pred).second)
					queue.push_back(pred);
			}
		}
	}

	if (!def_node)
		return false;
	if (def_node == use_node)
		return true;

	auto &dom_for_def = cache.dom_cache[def_node];
	auto dom_itr = dom_for_def.find(use_node);
	if (dom_itr != dom_for_def.end())
		return dom_itr->second;

	/* Step 2: backward BFS from use_node blocking def_node (bounded by reachable blocks
	 * in the current function and cached per (def_node, use_node) pair).
	 * If any function entry block (no predecessors, or tagged "0") is reachable
	 * without passing through def_node, then def_node does NOT dominate use_node. */
	Vector<const CFGNode *> queue;
	UnorderedSet<const CFGNode *> seen;
	bool hit_def = false;
	bool dominates = true;
	queue.push_back(use_node);
	seen.insert(use_node);
	for (size_t qi = 0; qi < queue.size(); qi++)
	{
		const CFGNode *n = queue[qi];
		if (n->get_pred().empty() || n->name == "0")
		{
			dominates = false;
			break;
		}
		for (const CFGNode *pred : n->get_pred())
		{
			if (!pred)
				continue;
			if (pred == def_node)
			{
				hit_def = true;
				continue;
			}
			if (seen.insert(pred).second)
				queue.push_back(pred);
		}
	}

	bool result = dominates && hit_def;
	dom_for_def[use_node] = result;
	return result;
}

static bool linalg_handle_dominates_current_block(Converter::Impl &impl, const llvm::Value *handle_val)
{
	if (!handle_val)
		return false;
	auto val_itr = impl.value_map.find(handle_val);
	if (val_itr == impl.value_map.end() || !val_itr->second)
		return false;

	spv::Id handle_id = val_itr->second;
	auto meta_itr = impl.handle_to_resource_meta.find(handle_id);
	if (meta_itr == impl.handle_to_resource_meta.end())
		return false;

	const auto &meta = meta_itr->second;
	if (meta.storage != spv::StorageClassStorageBuffer &&
	    meta.storage != spv::StorageClassPhysicalStorageBuffer)
		return false;

	if (!linalg_spv_id_dominates_current_block(impl, handle_id))
		return false;

	if (meta.storage == spv::StorageClassStorageBuffer)
	{
		for (const auto &alias : meta.var_alias_group)
		{
			if (alias.var_id && !linalg_spv_id_dominates_current_block(impl, alias.var_id))
				return false;
		}
	}

	return true;
}

static bool linalg_handle_index_matches(const llvm::Value *a, const llvm::Value *b)
{
	if (a == b)
		return true;
	auto *ca = a ? llvm::dyn_cast<llvm::ConstantInt>(a) : nullptr;
	auto *cb = b ? llvm::dyn_cast<llvm::ConstantInt>(b) : nullptr;
	if (ca && cb)
		return ca->getUniqueInteger().getZExtValue() == cb->getUniqueInteger().getZExtValue();
	return false;
}

static const llvm::Value *unwrap_linalg_annotate_handle(const llvm::Value *h)
{
	auto *call = h ? llvm::dyn_cast<llvm::CallInst>(h) : nullptr;
	if (call && call->getNumOperands() >= 2)
	{
		uint32_t op = 0;
		if (get_constant_operand(call, 0, &op) && op == uint32_t(DXIL::Op::AnnotateHandle))
			return call->getOperand(1);
	}
	return h;
}

static bool are_linalg_thread_handles_compatible(Converter::Impl &impl,
                                                 const llvm::Value *h_a,
                                                 const llvm::Value *h_b)
{
	if (!h_a || !h_b)
		return false;

	auto val_a = impl.value_map.find(h_a);
	auto val_b = impl.value_map.find(h_b);
	if (val_a == impl.value_map.end() || val_b == impl.value_map.end() ||
	    !val_a->second || !val_b->second)
		return false;

	spv::Id id_a = val_a->second;
	spv::Id id_b = val_b->second;
	auto meta_a_itr = impl.handle_to_resource_meta.find(id_a);
	auto meta_b_itr = impl.handle_to_resource_meta.find(id_b);
	if (meta_a_itr == impl.handle_to_resource_meta.end() ||
	    meta_b_itr == impl.handle_to_resource_meta.end())
		return false;

	if (h_a == h_b)
		return true;

	const auto &ma = meta_a_itr->second;
	const auto &mb = meta_b_itr->second;
	if (ma.storage != mb.storage ||
	    ma.kind != mb.kind ||
	    ma.stride != mb.stride ||
	    ma.non_uniform != mb.non_uniform ||
	    ma.aliased != mb.aliased ||
	    ma.force_scalar_alignment != mb.force_scalar_alignment ||
	    ma.index_offset_id != mb.index_offset_id ||
	    ma.exact_size_id != mb.exact_size_id)
		return false;

	auto srv_a = impl.llvm_value_to_srv_resource_index_map.find(h_a);
	auto srv_b = impl.llvm_value_to_srv_resource_index_map.find(h_b);
	bool has_srv_a = (srv_a != impl.llvm_value_to_srv_resource_index_map.end());
	bool has_srv_b = (srv_b != impl.llvm_value_to_srv_resource_index_map.end());
	if (has_srv_a != has_srv_b || (has_srv_a && srv_a->second != srv_b->second))
		return false;

	if (ma.storage == spv::StorageClassStorageBuffer)
	{
		/* Require exact SPIR-V SSBO pointer ID equality: checking only var_id would
		 * falsely merge distinct descriptor-array elements (bufs[0] vs bufs[1]) or
		 * ResourceDescriptorHeap handles that share the same array OpVariable. */
		return id_a == id_b;
	}

	if (ma.storage == spv::StorageClassPhysicalStorageBuffer)
	{
		if (id_a == id_b)
			return true;

		/* Separate AnnotateHandle calls on the same non-arrayed, non-bindless BDA root
		 * descriptor emit separate OpLoad IDs of the same immutable root descriptor VA.
		 * Require exact root-descriptor identity; dominance of the chosen ID is verified
		 * separately before emitting MatVec instructions. */
		if (!has_srv_a || srv_a->second >= impl.srv_index_to_reference.size())
			return false;
		const auto &ref = impl.srv_index_to_reference[srv_a->second];
		if (ref.base_resource_is_array || ref.bindless ||
		    (!ref.root_descriptor && ref.local_root_signature_entry < 0))
			return false;

		const llvm::Value *raw_a = unwrap_linalg_annotate_handle(h_a);
		const llvm::Value *raw_b = unwrap_linalg_annotate_handle(h_b);
		auto *ca = raw_a ? llvm::dyn_cast<llvm::CallInst>(raw_a) : nullptr;
		auto *cb = raw_b ? llvm::dyn_cast<llvm::CallInst>(raw_b) : nullptr;
		if (!ca || !cb || ca->getNumOperands() < 3 || cb->getNumOperands() < 3)
			return false;
		uint32_t op_a = 0, op_b = 0;
		if (!get_constant_operand(ca, 0, &op_a) || !get_constant_operand(cb, 0, &op_b) ||
		    op_a != op_b)
			return false;
		if (op_a == uint32_t(DXIL::Op::CreateHandle))
		{
			return ca->getNumOperands() >= 4 && cb->getNumOperands() >= 4 &&
			       linalg_handle_index_matches(ca->getOperand(3), cb->getOperand(3));
		}
		if (op_a == uint32_t(DXIL::Op::CreateHandleFromBinding))
			return linalg_handle_index_matches(ca->getOperand(2), cb->getOperand(2));
		return false;
	}

	return false;
}

static const LinAlgPtrUseMap &get_or_build_linalg_pointer_use_map(Converter::Impl &impl)
{
	auto &cache = impl.linalg.function_view_cache;
	if (cache.ptr_use_map_built)
		return cache.ptr_use_map;

	auto &out_users = cache.ptr_use_map;
	auto record_if_ptr = [&](const llvm::Value *op, const llvm::Instruction *user) {
		if (!op || !op->getType() || op->getType()->getTypeID() != llvm::Type::TypeID::PointerTyID)
			return;
		auto &list = out_users[op];
		if (list.empty() || list.back() != user)
			list.push_back(user);
	};

	if (cache.function_bbs)
	{
		for (const llvm::BasicBlock *bb : *cache.function_bbs)
		{
			if (!bb)
				continue;
			for (const auto &inst : *bb)
			{
				unsigned num_ops = inst.getNumOperands();
				for (unsigned i = 0; i < num_ops; i++)
					record_if_ptr(inst.getOperand(i), &inst);

				if (auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst))
				{
					unsigned n = phi->getNumIncomingValues();
					for (unsigned i = 0; i < n; i++)
						record_if_ptr(phi->getIncomingValue(i), &inst);
				}
				else if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&inst))
				{
					record_if_ptr(ret->getReturnValue(), &inst);
				}
				else if (auto *br = llvm::dyn_cast<llvm::BranchInst>(&inst))
				{
					record_if_ptr(br->getCondition(), &inst);
				}
				else if (auto *sw = llvm::dyn_cast<llvm::SwitchInst>(&inst))
				{
					record_if_ptr(sw->getCondition(), &inst);
				}
				else if (auto *al = llvm::dyn_cast<llvm::AllocaInst>(&inst))
				{
					record_if_ptr(al->getArraySize(), &inst);
				}
			}
		}
	}

	cache.ptr_use_map_built = true;
	return out_users;
}

static bool collect_linalg_alloca_stores(Converter::Impl &impl,
                                         const llvm::AllocaInst *alloca_inst,
                                         size_t &steps,
                                         Vector<const llvm::Value *> &out_stored_values)
{
	auto &cache = impl.linalg.function_view_cache;
	auto cached = cache.alloca_stores.find(alloca_inst);
	if (cached != cache.alloca_stores.end())
	{
		if (!cached->second.valid)
			return false;
		for (const llvm::Value *sv : cached->second.stored_values)
		{
			if (!linalg_consume_view_step(steps))
				return false;
			out_stored_values.push_back(sv);
		}
		return true;
	}

	const LinAlgPtrUseMap &ptr_users = get_or_build_linalg_pointer_use_map(impl);

	Vector<const llvm::Value *> ptr_worklist;
	UnorderedSet<const llvm::Value *> ptr_visited;
	ptr_worklist.push_back(alloca_inst);
	ptr_visited.insert(alloca_inst);

	Vector<const llvm::Value *> collected_stores;
	bool escaped_or_invalid = false;

	while (!ptr_worklist.empty())
	{
		const llvm::Value *cur = ptr_worklist.back();
		ptr_worklist.pop_back();
		if (!linalg_consume_view_step(steps))
			return false;

		auto users_itr = ptr_users.find(cur);
		if (users_itr == ptr_users.end())
			continue;

		for (const llvm::Instruction *user : users_itr->second)
		{
			if (!linalg_consume_view_step(steps))
				return false;

			if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user))
			{
				/* Allow storing into the alloca pointer only; fail closed if the pointer
				 * itself escapes as the stored value operand. */
				if (store->getNumOperands() < 2 ||
				    store->getOperand(1) != cur ||
				    store->getOperand(0) == cur)
				{
					escaped_or_invalid = true;
					break;
				}
				collected_stores.push_back(store->getOperand(0));
			}
			else if (auto *load = llvm::dyn_cast<llvm::LoadInst>(user))
			{
				if (load->getNumOperands() < 1 || load->getPointerOperand() != cur)
				{
					escaped_or_invalid = true;
					break;
				}
			}
			else if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user))
			{
				if (gep->getNumOperands() < 1 || gep->getOperand(0) != cur)
				{
					escaped_or_invalid = true;
					break;
				}
				for (unsigned i = 1; i < gep->getNumOperands(); i++)
				{
					if (gep->getOperand(i) == cur)
					{
						escaped_or_invalid = true;
						break;
					}
				}
				if (escaped_or_invalid)
					break;
				if (ptr_visited.insert(gep).second)
					ptr_worklist.push_back(gep);
			}
			else if (auto *cast = llvm::dyn_cast<llvm::CastInst>(user))
			{
				if (cast->getOpcode() != llvm::Instruction::BitCast ||
				    cast->getNumOperands() < 1 ||
				    cast->getOperand(0) != cur ||
				    !cast->getType() ||
				    cast->getType()->getTypeID() != llvm::Type::TypeID::PointerTyID)
				{
					escaped_or_invalid = true;
					break;
				}
				if (ptr_visited.insert(cast).second)
					ptr_worklist.push_back(cast);
			}
			else if (auto *call = llvm::dyn_cast<llvm::CallInst>(user))
			{
				if (!linalg_is_benign_pointer_intrinsic(call))
				{
					escaped_or_invalid = true;
					break;
				}
			}
			else
			{
				/* Fail closed on SelectInst, PHINode, ICmpInst, PtrToIntInst, AddrSpaceCast,
				 * AtomicRMWInst, AtomicCmpXchgInst, ReturnInst, or any other pointer escape/alias. */
				escaped_or_invalid = true;
				break;
			}
		}

		if (escaped_or_invalid)
			break;
	}

	LinAlgAllocaStoreCacheEntry entry;
	entry.valid = !escaped_or_invalid && !collected_stores.empty();
	if (entry.valid)
		entry.stored_values = std::move(collected_stores);

	auto inserted = cache.alloca_stores.emplace(alloca_inst, std::move(entry));
	if (!inserted.first->second.valid)
		return false;

	for (const llvm::Value *sv : inserted.first->second.stored_values)
		out_stored_values.push_back(sv);
	return true;
}

static bool collect_linalg_thread_matrix_leaves(Converter::Impl &impl,
                                                const llvm::Value *root_val,
                                                Vector<const LinAlgThreadMatrixView *> &leaves)
{
	if (!root_val)
		return false;

	Vector<const llvm::Value *> worklist;
	UnorderedSet<const llvm::Value *> visited;
	UnorderedSet<const llvm::AllocaInst *> checked_allocas;
	size_t steps = 0;

	worklist.push_back(root_val);
	visited.insert(root_val);

	auto enqueue = [&](const llvm::Value *v) -> bool {
		if (!v)
			return false;
		if (visited.insert(v).second)
			worklist.push_back(v);
		return true;
	};

	while (!worklist.empty())
	{
		const llvm::Value *val = worklist.back();
		worklist.pop_back();
		if (!linalg_consume_view_step(steps))
			return false;

		auto direct = impl.linalg.thread_matrix_views.find(val);
		if (direct != impl.linalg.thread_matrix_views.end())
		{
			leaves.push_back(&direct->second);
			continue;
		}

		if (auto *sel = llvm::dyn_cast<llvm::SelectInst>(val))
		{
			if (!enqueue(sel->getOperand(1)) || !enqueue(sel->getOperand(2)))
				return false;
			continue;
		}

		if (auto *phi = llvm::dyn_cast<llvm::PHINode>(val))
		{
			unsigned count = phi->getNumIncomingValues();
			if (count == 0)
				return false;
			for (unsigned i = 0; i < count; i++)
			{
				if (!enqueue(phi->getIncomingValue(i)))
					return false;
			}
			continue;
		}

		if (auto *load = llvm::dyn_cast<llvm::LoadInst>(val))
		{
			const llvm::Value *root_ptr = strip_linalg_ptr_casts_and_geps(load->getPointerOperand(), steps);
			auto *alloca_inst = root_ptr ? llvm::dyn_cast<llvm::AllocaInst>(root_ptr) : nullptr;
			if (!alloca_inst)
				return false;

			if (!checked_allocas.insert(alloca_inst).second)
				continue;

			/* Reading an Alloca on a path before any store is already undefined (undef) in
			 * source DXIL; once the resolved handle dominates the use and references a valid
			 * matrix resource, emitting valid SPIR-V against that resource is permitted. */
			Vector<const llvm::Value *> stored_values;
			if (!collect_linalg_alloca_stores(impl, alloca_inst, steps, stored_values))
				return false;

			for (const llvm::Value *sv : stored_values)
			{
				if (!enqueue(sv))
					return false;
			}
			continue;
		}

		if (auto *ext = llvm::dyn_cast<llvm::ExtractValueInst>(val))
		{
			if (!enqueue(ext->getAggregateOperand()))
				return false;
			continue;
		}

		if (auto *ins = llvm::dyn_cast<llvm::InsertValueInst>(val))
		{
			if (!enqueue(ins->getInsertedValueOperand()))
				return false;
			const llvm::Value *agg = ins->getAggregateOperand();
			if (agg && !llvm::isa<llvm::UndefValue>(agg))
			{
				if (!enqueue(agg))
					return false;
			}
			continue;
		}

		return false;
	}

	return !leaves.empty();
}

static bool resolve_linalg_thread_matrix_view(Converter::Impl &impl,
                                              const llvm::Value *mat_val,
                                              LinAlgThreadMatrixView *out_view)
{
	auto direct = impl.linalg.thread_matrix_views.find(mat_val);
	if (direct != impl.linalg.thread_matrix_views.end())
	{
		if (!linalg_handle_dominates_current_block(impl, direct->second.handle_val))
			return false;
		*out_view = direct->second;
		return true;
	}

	Vector<const LinAlgThreadMatrixView *> leaves;
	if (!collect_linalg_thread_matrix_leaves(impl, mat_val, leaves))
		return false;

	LinAlgThreadMatrixView merged = *leaves[0];
	for (size_t i = 1; i < leaves.size(); i++)
	{
		const LinAlgThreadMatrixView &leaf = *leaves[i];
		if (leaf.layout != merged.layout ||
		    leaf.mat.component != merged.mat.component ||
		    leaf.mat.rows != merged.mat.rows ||
		    leaf.mat.cols != merged.mat.cols ||
		    leaf.mat.use != merged.mat.use ||
		    leaf.mat.scope != merged.mat.scope ||
		    !are_linalg_thread_handles_compatible(impl, merged.handle_val, leaf.handle_val))
		{
			return false;
		}
		merged.stride_aligned4 = merged.stride_aligned4 && leaf.stride_aligned4;
		if (leaf.alignment < merged.alignment)
			merged.alignment = leaf.alignment;
	}

	const llvm::Value *dominating_handle = nullptr;
	for (const LinAlgThreadMatrixView *leaf : leaves)
	{
		if (linalg_handle_dominates_current_block(impl, leaf->handle_val))
		{
			dominating_handle = leaf->handle_val;
			break;
		}
	}
	if (!dominating_handle)
		return false;
	merged.handle_val = dominating_handle;

	auto mat_id_itr = impl.value_map.find(mat_val);
	if (mat_id_itr == impl.value_map.end() || !mat_id_itr->second)
		return false;
	spv::Id mat_id = mat_id_itr->second;

	spv::Id u32_type = impl.builder().makeUintType(32);
	auto *off_ext = impl.allocate(spv::OpCompositeExtract, u32_type);
	off_ext->add_id(mat_id);
	off_ext->add_literal(0);
	impl.add(off_ext);

	auto *stride_ext = impl.allocate(spv::OpCompositeExtract, u32_type);
	stride_ext->add_id(mat_id);
	stride_ext->add_literal(1);
	impl.add(stride_ext);

	merged.byte_offset_id = off_ext->id;
	merged.byte_stride_id = stride_ext->id;
	*out_view = merged;
	return true;
}

static bool emit_linalg_mat_vec_mul(Converter::Impl &impl, const llvm::CallInst *instruction, bool has_bias)
{
	const llvm::Value *mat_val = instruction->getOperand(1);
	LinAlgThreadMatrixView view = {};
	if (!resolve_linalg_thread_matrix_view(impl, mat_val, &view))
	{
		LOGE("Linear Algebra %s: matrix operand must originate from compatible LinAlgMatrixLoadFromDescriptor calls.\n",
		     has_bias ? "LinAlgMatVecMulAdd" : "LinAlgMatVecMul");
		return false;
	}

	uint32_t out_signed_raw = 0, in_interp_raw = 0;
	if (!get_constant_operand(instruction, 2, &out_signed_raw) ||
	    !get_constant_operand(instruction, 4, &in_interp_raw))
		return false;
	bool out_signed = (out_signed_raw != 0);
	auto in_comp = LinAlgComponentType(in_interp_raw);
	auto mat_comp = LinAlgComponentType(view.mat.component);

	auto *ret_vt = llvm::cast<llvm::VectorType>(instruction->getType());
	const llvm::Type *out_elem_llvm = ret_vt->getVectorElementType();

	bool mat_is_i8_u8 = (mat_comp == LinAlgComponentType::I8 || mat_comp == LinAlgComponentType::U8);
	bool in_is_i8_u8 = (in_comp == LinAlgComponentType::I8 || in_comp == LinAlgComponentType::U8);
	bool mat_is_f16 = (mat_comp == LinAlgComponentType::F16 || linalg_use_alu_fp8(impl, mat_comp));
	bool in_is_f16 = (in_comp == LinAlgComponentType::F16 || linalg_use_alu_fp8(impl, in_comp));

	LinAlgMatVecDotMode dot_mode = LinAlgMatVecDotMode::Scalar;
	LinAlgComponentType acc_comp;
	if (impl.options.shader_i8_dot_enabled && mat_is_i8_u8 && in_is_i8_u8 &&
	    !out_elem_llvm->isFloatingPointTy() && out_elem_llvm->getIntegerBitWidth() <= 32)
	{
		dot_mode = LinAlgMatVecDotMode::Int8Dot4;
		acc_comp = out_signed ? LinAlgComponentType::I32 : LinAlgComponentType::U32;
	}
	else if (mat_is_f16 && in_is_f16 &&
	         out_elem_llvm->getTypeID() == llvm::Type::TypeID::HalfTyID &&
	         impl.options.mixed_dot_product_fp16_fp16_fp16)
	{
		dot_mode = LinAlgMatVecDotMode::Float16Dot2F16;
		acc_comp = LinAlgComponentType::F16;
	}
	else if (mat_is_f16 && in_is_f16 &&
	         (out_elem_llvm->getTypeID() == llvm::Type::TypeID::FloatTyID ||
	          out_elem_llvm->getTypeID() == llvm::Type::TypeID::HalfTyID) &&
	         impl.options.mixed_dot_product_fp16_fp16_fp32)
	{
		dot_mode = LinAlgMatVecDotMode::Float16Dot2F32;
		acc_comp = LinAlgComponentType::F32;
	}
	else if (out_elem_llvm->getTypeID() == llvm::Type::TypeID::DoubleTyID)
	{
		acc_comp = LinAlgComponentType::F64;
	}
	else if (out_elem_llvm->isFloatingPointTy())
	{
		acc_comp = LinAlgComponentType::F32;
	}
	else if (out_elem_llvm->getIntegerBitWidth() == 64)
	{
		acc_comp = out_signed ? LinAlgComponentType::I64 : LinAlgComponentType::U64;
	}
	else
	{
		acc_comp = out_signed ? LinAlgComponentType::I32 : LinAlgComponentType::U32;
	}

	spv::Id acc_spv_type = get_linalg_scalar_type_id(impl, uint32_t(acc_comp));
	if (!acc_spv_type)
		return false;

	auto &builder = impl.builder();
	spv::Id u32_type = builder.makeUintType(32);
	spv::Id f16_type = (dot_mode == LinAlgMatVecDotMode::Float16Dot2F16 ||
	                    dot_mode == LinAlgMatVecDotMode::Float16Dot2F32)
	                       ? builder.makeFloatType(16)
	                       : 0;
	spv::Id f16x2_type = f16_type ? builder.makeVectorType(f16_type, 2) : 0;

	if (dot_mode == LinAlgMatVecDotMode::Int8Dot4)
	{
		builder.addExtension("SPV_KHR_integer_dot_product");
		builder.addCapability(spv::CapabilityDotProductKHR);
		builder.addCapability(spv::CapabilityDotProductInput4x8BitPackedKHR);
	}
	else if (dot_mode == LinAlgMatVecDotMode::Float16Dot2F16)
	{
		builder.addExtension("SPV_VALVE_mixed_float_dot_product");
		builder.addCapability(spv::CapabilityDotProductFloat16AccFloat16VALVE);
	}
	else if (dot_mode == LinAlgMatVecDotMode::Float16Dot2F32)
	{
		builder.addExtension("SPV_VALVE_mixed_float_dot_product");
		builder.addCapability(spv::CapabilityDotProductFloat16AccFloat32VALVE);
	}

	const llvm::Value *in_vec_val = instruction->getOperand(3);
	Vector<spv::Id> in_acc;
	Vector<spv::Id> in_packed_u32;
	Vector<spv::Id> in_pairs_f16x2;

	if (dot_mode == LinAlgMatVecDotMode::Int8Dot4)
	{
		uint32_t elems_per_lane = 0, logical_n = 0;
		if (!resolve_linalg_vector_packing(in_vec_val->getType(), in_comp, view.mat.cols,
		                                   &elems_per_lane, &logical_n))
			return false;
		uint32_t k4 = (view.mat.cols + 3u) / 4u;
		in_packed_u32.resize(k4);

		if (elems_per_lane == 4)
		{
			spv::Id vec_id = impl.get_id_for_value(in_vec_val);
			for (uint32_t g = 0; g < k4; g++)
			{
				auto *ext = impl.allocate(spv::OpCompositeExtract, u32_type);
				ext->add_id(vec_id);
				ext->add_literal(g);
				impl.add(ext);
				spv::Id word = ext->id;
				uint32_t rem = view.mat.cols - g * 4u;
				if (rem < 4u)
				{
					uint32_t mask = (1u << (rem * 8u)) - 1u;
					auto *masked = impl.allocate(spv::OpBitwiseAnd, u32_type);
					masked->add_id(word);
					masked->add_id(builder.makeUintConstant(mask));
					impl.add(masked);
					word = masked->id;
				}
				in_packed_u32[g] = word;
			}
		}
		else
		{
			Vector<spv::Id> in_raw;
			if (!unpack_linalg_vector(impl, in_vec_val, in_comp, view.mat.cols, in_raw))
				return false;
			for (uint32_t g = 0; g < k4; g++)
			{
				spv::Id word = builder.makeUintConstant(0);
				for (uint32_t j = 0; j < 4u && (g * 4u + j) < view.mat.cols; j++)
				{
					spv::Id b = in_raw[g * 4u + j];
					if (in_comp == LinAlgComponentType::I8)
					{
						auto *bc = impl.allocate(spv::OpBitcast, builder.makeUintType(8));
						bc->add_id(b);
						impl.add(bc);
						b = bc->id;
					}
					auto *widen = impl.allocate(spv::OpUConvert, u32_type);
					widen->add_id(b);
					impl.add(widen);

					auto *ins = impl.allocate(spv::OpBitFieldInsert, u32_type);
					ins->add_id(word);
					ins->add_id(widen->id);
					ins->add_id(builder.makeUintConstant(j * 8u));
					ins->add_id(builder.makeUintConstant(8u));
					impl.add(ins);
					word = ins->id;
				}
				in_packed_u32[g] = word;
			}
		}
	}
	else if (dot_mode == LinAlgMatVecDotMode::Float16Dot2F16 ||
	         dot_mode == LinAlgMatVecDotMode::Float16Dot2F32)
	{
		Vector<spv::Id> in_raw;
		if (!unpack_linalg_vector(impl, in_vec_val, in_comp, view.mat.cols, in_raw))
			return false;
		Vector<spv::Id> in_f16(view.mat.cols);
		for (uint32_t k = 0; k < view.mat.cols; k++)
		{
			in_f16[k] = convert_linalg_scalar_comp(impl, in_raw[k], in_comp, LinAlgComponentType::F16);
			if (!in_f16[k])
				return false;
		}
		uint32_t k2 = (view.mat.cols + 1u) / 2u;
		in_pairs_f16x2.resize(k2);
		in_packed_u32.resize(k2);
		spv::Id zero_f16 = builder.makeNullConstant(f16_type);
		for (uint32_t g = 0; g < k2; g++)
		{
			spv::Id lo = in_f16[g * 2u];
			spv::Id hi = (g * 2u + 1u < view.mat.cols) ? in_f16[g * 2u + 1u] : zero_f16;
			auto *pair = impl.allocate(spv::OpCompositeConstruct, f16x2_type);
			pair->add_id(lo);
			pair->add_id(hi);
			impl.add(pair);
			in_pairs_f16x2[g] = pair->id;

			auto *bc = impl.allocate(spv::OpBitcast, u32_type);
			bc->add_id(pair->id);
			impl.add(bc);
			in_packed_u32[g] = bc->id;
		}
	}
	else
	{
		Vector<spv::Id> in_raw;
		if (!unpack_linalg_vector(impl, in_vec_val, in_comp, view.mat.cols, in_raw))
			return false;
		in_acc.resize(view.mat.cols);
		for (uint32_t k = 0; k < view.mat.cols; k++)
		{
			in_acc[k] = convert_linalg_scalar_comp(impl, in_raw[k], in_comp, acc_comp);
			if (!in_acc[k])
				return false;
		}
	}

	Vector<spv::Id> bias_acc;
	if (has_bias)
	{
		const llvm::Value *bias_val = instruction->getOperand(5);
		auto *bias_vt = llvm::cast<llvm::VectorType>(bias_val->getType());
		const llvm::Type *bias_elem_llvm = bias_vt->getVectorElementType();
		spv::Id bias_elem_spv = impl.get_type_id(bias_elem_llvm);
		spv::Id bias_id = impl.get_id_for_value(bias_val);
		bias_acc.resize(view.mat.rows);
		for (uint32_t r = 0; r < view.mat.rows; r++)
		{
			auto *eb = impl.allocate(spv::OpCompositeExtract, bias_elem_spv);
			eb->add_id(bias_id);
			eb->add_literal(r);
			impl.add(eb);
			bias_acc[r] = convert_dxil_scalar_to_linalg_component(impl, eb->id, bias_elem_llvm, out_signed, acc_comp);
			if (!bias_acc[r])
				return false;
		}
	}

	spv::Id handle_id = impl.get_id_for_value(view.handle_val);
	auto meta_itr = impl.handle_to_resource_meta.find(handle_id);
	if (meta_itr == impl.handle_to_resource_meta.end())
		return false;
	const auto &meta = meta_itr->second;

	uint32_t mat_elem_bytes = linalg_component_byte_size(mat_comp);
	bool is_col_major = (view.layout == LinAlgMatrixLayout::ColMajor ||
	                     view.layout == LinAlgMatrixLayout::MulOptimalTranspose);
	bool acc_is_float = linalg_component_is_float(acc_comp);
	spv::Op mul_op = acc_is_float ? spv::OpFMul : spv::OpIMul;
	spv::Op add_op = acc_is_float ? spv::OpFAdd : spv::OpIAdd;
	bool mat_is_signed8 = (mat_comp == LinAlgComponentType::I8);
	bool in_is_signed8 = (in_comp == LinAlgComponentType::I8);
	spv::Op idot_op = (mat_is_signed8 && in_is_signed8)
	                      ? spv::OpSDotKHR
	                      : ((!mat_is_signed8 && !in_is_signed8) ? spv::OpUDotKHR : spv::OpSUDotKHR);
	bool idot_swap_operands = (!mat_is_signed8 && in_is_signed8);
	spv::Op fdot_op = (dot_mode == LinAlgMatVecDotMode::Float16Dot2F16)
	                      ? spv::OpFDot2MixAcc16VALVE
	                      : spv::OpFDot2MixAcc32VALVE;

	spv::Id ret_vec_spv_ty = impl.get_type_id(instruction->getType());
	if (!ret_vec_spv_ty)
		return false;

	auto emit_unrolled_addr = [&](uint32_t r, uint32_t k) -> spv::Id {
		uint32_t major = is_col_major ? k : r;
		uint32_t minor = is_col_major ? r : k;
		spv::Id byte_addr = view.byte_offset_id;
		if (major != 0)
		{
			auto *m_off = impl.allocate(spv::OpIMul, u32_type);
			m_off->add_id(builder.makeUintConstant(major));
			m_off->add_id(view.byte_stride_id);
			impl.add(m_off);

			auto *a0 = impl.allocate(spv::OpIAdd, u32_type);
			a0->add_id(byte_addr);
			a0->add_id(m_off->id);
			impl.add(a0);
			byte_addr = a0->id;
		}
		if (minor != 0)
		{
			auto *a1 = impl.allocate(spv::OpIAdd, u32_type);
			a1->add_id(byte_addr);
			a1->add_id(builder.makeUintConstant(minor * mat_elem_bytes));
			impl.add(a1);
			byte_addr = a1->id;
		}
		return byte_addr;
	};

	/* Small matrices (M * K <= 64): clean unrolled dot products. */
	if (uint64_t(view.mat.rows) * uint64_t(view.mat.cols) <= 64)
	{
		Vector<spv::Id> out_scalars(view.mat.rows);

		if (dot_mode == LinAlgMatVecDotMode::Int8Dot4)
		{
			uint32_t k4 = (view.mat.cols + 3u) / 4u;
			for (uint32_t r = 0; r < view.mat.rows; r++)
			{
				spv::Id sum_u32 = builder.makeUintConstant(0);
				if (has_bias)
				{
					sum_u32 = bias_acc[r];
					if (acc_spv_type != u32_type)
					{
						auto *bc = impl.allocate(spv::OpBitcast, u32_type);
						bc->add_id(sum_u32);
						impl.add(bc);
						sum_u32 = bc->id;
					}
				}

				for (uint32_t g = 0; g < k4; g++)
				{
					uint32_t k0 = g * 4u;
					uint32_t count = (view.mat.cols - k0 < 4u) ? (view.mat.cols - k0) : 4u;
					spv::Id mat_word = 0;
					if (count == 4u && !is_col_major && view.stride_aligned4)
					{
						mat_word = load_linalg_u32_word(impl, meta, handle_id, emit_unrolled_addr(r, k0));
						if (!mat_word)
							return false;
					}
					else
					{
						mat_word = builder.makeUintConstant(0);
						for (uint32_t j = 0; j < count; j++)
						{
							spv::Id b = load_linalg_raw_element(
							    impl, meta, handle_id, emit_unrolled_addr(r, k0 + j), LinAlgComponentType::U8);
							if (!b)
								return false;
							auto *widen = impl.allocate(spv::OpUConvert, u32_type);
							widen->add_id(b);
							impl.add(widen);

							auto *ins = impl.allocate(spv::OpBitFieldInsert, u32_type);
							ins->add_id(mat_word);
							ins->add_id(widen->id);
							ins->add_id(builder.makeUintConstant(j * 8u));
							ins->add_id(builder.makeUintConstant(8u));
							impl.add(ins);
							mat_word = ins->id;
						}
					}

					auto *dot = impl.allocate(idot_op, u32_type);
					dot->add_id(idot_swap_operands ? in_packed_u32[g] : mat_word);
					dot->add_id(idot_swap_operands ? mat_word : in_packed_u32[g]);
					dot->add_literal(spv::PackedVectorFormatPackedVectorFormat4x8BitKHR);
					impl.add(dot);

					if (g == 0 && !has_bias)
					{
						sum_u32 = dot->id;
					}
					else
					{
						auto *acc = impl.allocate(spv::OpIAdd, u32_type);
						acc->add_id(sum_u32);
						acc->add_id(dot->id);
						impl.add(acc);
						sum_u32 = acc->id;
					}
				}

				if (acc_spv_type != u32_type)
				{
					auto *bc = impl.allocate(spv::OpBitcast, acc_spv_type);
					bc->add_id(sum_u32);
					impl.add(bc);
					out_scalars[r] = bc->id;
				}
				else
				{
					out_scalars[r] = sum_u32;
				}
			}
		}
		else if (dot_mode == LinAlgMatVecDotMode::Float16Dot2F16 ||
		         dot_mode == LinAlgMatVecDotMode::Float16Dot2F32)
		{
			uint32_t k2 = (view.mat.cols + 1u) / 2u;
			spv::Id zero_f16 = builder.makeNullConstant(f16_type);
			for (uint32_t r = 0; r < view.mat.rows; r++)
			{
				spv::Id sum = has_bias ? bias_acc[r] : builder.makeNullConstant(acc_spv_type);
				for (uint32_t g = 0; g < k2; g++)
				{
					uint32_t k0 = g * 2u;
					bool has_hi = (k0 + 1u < view.mat.cols);
					spv::Id mat_pair = 0;
					if (has_hi && mat_comp == LinAlgComponentType::F16 && !is_col_major && view.stride_aligned4)
					{
						spv::Id w = load_linalg_u32_word(impl, meta, handle_id, emit_unrolled_addr(r, k0));
						if (!w)
							return false;
						auto *bc = impl.allocate(spv::OpBitcast, f16x2_type);
						bc->add_id(w);
						impl.add(bc);
						mat_pair = bc->id;
					}
					else
					{
						spv::Id m0_raw = load_linalg_raw_element(impl, meta, handle_id, emit_unrolled_addr(r, k0), mat_comp);
						if (!m0_raw)
							return false;
						spv::Id m0 = convert_linalg_scalar_comp(impl, m0_raw, mat_comp, LinAlgComponentType::F16);
						if (!m0)
							return false;
						spv::Id m1 = zero_f16;
						if (has_hi)
						{
							spv::Id m1_raw =
							    load_linalg_raw_element(impl, meta, handle_id, emit_unrolled_addr(r, k0 + 1u), mat_comp);
							if (!m1_raw)
								return false;
							m1 = convert_linalg_scalar_comp(impl, m1_raw, mat_comp, LinAlgComponentType::F16);
							if (!m1)
								return false;
						}
						auto *pair = impl.allocate(spv::OpCompositeConstruct, f16x2_type);
						pair->add_id(m0);
						pair->add_id(m1);
						impl.add(pair);
						mat_pair = pair->id;
					}

					auto *dot = impl.allocate(fdot_op, acc_spv_type);
					dot->add_id(mat_pair);
					dot->add_id(in_pairs_f16x2[g]);
					dot->add_id(sum);
					impl.add(dot);
					sum = dot->id;
				}
				out_scalars[r] = sum;
			}
		}
		else
		{
			for (uint32_t r = 0; r < view.mat.rows; r++)
			{
				spv::Id sum = has_bias ? bias_acc[r] : builder.makeNullConstant(acc_spv_type);
				for (uint32_t k = 0; k < view.mat.cols; k++)
				{
					spv::Id byte_addr = emit_unrolled_addr(r, k);
					spv::Id m_raw = load_linalg_raw_element(impl, meta, handle_id, byte_addr, mat_comp);
					if (!m_raw)
						return false;
					spv::Id m_val = convert_linalg_scalar_comp(impl, m_raw, mat_comp, acc_comp);
					if (!m_val)
						return false;

					auto *prod = impl.allocate(mul_op, acc_spv_type);
					prod->add_id(m_val);
					prod->add_id(in_acc[k]);
					impl.add(prod);

					if (k == 0 && !has_bias)
					{
						sum = prod->id;
					}
					else
					{
						auto *acc = impl.allocate(add_op, acc_spv_type);
						acc->add_id(sum);
						acc->add_id(prod->id);
						impl.add(acc);
						sum = acc->id;
					}
				}
				out_scalars[r] = sum;
			}
		}

		auto *ctor = impl.allocate(spv::OpCompositeConstruct, instruction, ret_vec_spv_ty);
		for (uint32_t r = 0; r < view.mat.rows; r++)
		{
			spv::Id out_lane = convert_linalg_component_to_dxil_scalar(impl, out_scalars[r], acc_comp, out_elem_llvm);
			if (!out_lane)
				return false;
			ctor->add_id(out_lane);
		}
		impl.add(ctor);
		return true;
	}

	/* Large matrices (M * K > 64): compact 2D structured loop helper function to avoid code blowup. */
	bool use_u32_dot4_row_load = (dot_mode == LinAlgMatVecDotMode::Int8Dot4 &&
	                              !is_col_major && view.stride_aligned4 && (view.mat.cols % 4u) == 0u);
	RawWidth load_raw_width = (mat_elem_bytes == 1 && !use_u32_dot4_row_load) ? RawWidth::B8 : RawWidth::B32;
	spv::Id load_raw_spv_ty = (load_raw_width == RawWidth::B8) ? builder.makeUintType(8) : u32_type;
	uint32_t load_raw_bytes = (load_raw_width == RawWidth::B8) ? 1u : 4u;

	LinAlgHelperBufferBinding buf = {};
	if (!prepare_linalg_helper_buffer(impl, view.handle_val, meta, handle_id,
	                                  RawType::Integer, load_raw_width,
	                                  load_raw_spv_ty, load_raw_bytes, &buf))
		return false;

	bool is_packed_dot = (dot_mode != LinAlgMatVecDotMode::Scalar);
	uint32_t in_param_count = is_packed_dot ? uint32_t(in_packed_u32.size()) : view.mat.cols;
	spv::Id in_param_elem_type = is_packed_dot ? u32_type : acc_spv_type;
	spv::Id in_param_type = (in_param_count == 1u)
	                            ? in_param_elem_type
	                            : builder.makeVectorType(in_param_elem_type, int(in_param_count));
	spv::Id out_acc_vec_type = (view.mat.rows == 1u)
	                               ? acc_spv_type
	                               : builder.makeVectorType(acc_spv_type, int(view.mat.rows));

	spv::Id in_param_arg_id = 0;
	if (in_param_count == 1u)
	{
		in_param_arg_id = is_packed_dot ? in_packed_u32[0] : in_acc[0];
	}
	else
	{
		auto *in_vec_ctor = impl.allocate(spv::OpCompositeConstruct, in_param_type);
		for (uint32_t i = 0; i < in_param_count; i++)
			in_vec_ctor->add_id(is_packed_dot ? in_packed_u32[i] : in_acc[i]);
		impl.add(in_vec_ctor);
		in_param_arg_id = in_vec_ctor->id;
	}

	spv::Id bias_vec_id = 0;
	if (has_bias)
	{
		if (view.mat.rows == 1u)
		{
			bias_vec_id = bias_acc[0];
		}
		else
		{
			auto *bias_ctor = impl.allocate(spv::OpCompositeConstruct, out_acc_vec_type);
			for (uint32_t r = 0; r < view.mat.rows; r++)
				bias_ctor->add_id(bias_acc[r]);
			impl.add(bias_ctor);
			bias_vec_id = bias_ctor->id;
		}
	}

	auto *saved_build_point = builder.getBuildPoint();
	spv::Id bool_type = builder.makeBoolType();
	Vector<spv::Id> param_types = { in_param_type, u32_type, u32_type };
	if (has_bias)
		param_types.push_back(out_acc_vec_type);
	if (buf.param_type_id)
		param_types.push_back(buf.param_type_id);

	spv::Block *entry = nullptr;
	auto *func = builder.makeFunctionEntry(spv::NoPrecision, out_acc_vec_type,
	                                       has_bias ? "LinAlgMatVecMulAddLoop" : "LinAlgMatVecMulLoop",
	                                       param_types, {}, &entry);
	int next_param = 0;
	spv::Id p_in_vec = func->getParamId(next_param++);
	spv::Id p_base_off = func->getParamId(next_param++);
	spv::Id p_stride = func->getParamId(next_param++);
	spv::Id p_bias_vec = has_bias ? func->getParamId(next_param++) : 0;
	spv::Id p_buf = buf.param_type_id ? func->getParamId(next_param++) : buf.global_var_id;

	spv::Id out_var = impl.spirv_module.create_variable(spv::StorageClassFunction, out_acc_vec_type, "mv_out");
	spv::Id loop_acc_type = (dot_mode == LinAlgMatVecDotMode::Int8Dot4) ? u32_type : acc_spv_type;

	uint32_t chunk_elems = (dot_mode == LinAlgMatVecDotMode::Int8Dot4)
	                           ? 4u
	                           : ((dot_mode == LinAlgMatVecDotMode::Scalar) ? 1u : 2u);
	uint32_t full_chunks = view.mat.cols / chunk_elems;
	uint32_t tail_elems = view.mat.cols % chunk_elems;

	auto emit_builder_addr = [&](spv::Id r_id, spv::Id k_id) -> spv::Id {
		spv::Id major_idx = is_col_major ? k_id : r_id;
		spv::Id minor_idx = is_col_major ? r_id : k_id;

		auto *major_bytes = builder.addInstruction(u32_type, spv::OpIMul);
		major_bytes->addIdOperand(major_idx);
		major_bytes->addIdOperand(p_stride);

		auto *minor_bytes = builder.addInstruction(u32_type, spv::OpIMul);
		minor_bytes->addIdOperand(minor_idx);
		minor_bytes->addIdOperand(builder.makeUintConstant(mat_elem_bytes));

		auto *addr0 = builder.addInstruction(u32_type, spv::OpIAdd);
		addr0->addIdOperand(p_base_off);
		addr0->addIdOperand(major_bytes->getResultId());

		auto *byte_addr = builder.addInstruction(u32_type, spv::OpIAdd);
		byte_addr->addIdOperand(addr0->getResultId());
		byte_addr->addIdOperand(minor_bytes->getResultId());
		return byte_addr->getResultId();
	};

	auto *r_hdr = func->newBlock(builder.getUniqueId());
	auto *r_body = func->newBlock(builder.getUniqueId());
	spv::Block *k_hdr = nullptr;
	spv::Block *k_body = nullptr;
	spv::Block *k_cont = nullptr;
	spv::Block *k_merge = nullptr;
	if (full_chunks > 0)
	{
		k_hdr = func->newBlock(builder.getUniqueId());
		k_body = func->newBlock(builder.getUniqueId());
		k_cont = func->newBlock(builder.getUniqueId());
		k_merge = func->newBlock(builder.getUniqueId());
	}
	auto *r_cont = func->newBlock(builder.getUniqueId());
	auto *r_merge = func->newBlock(builder.getUniqueId());

	builder.createBranch(r_hdr);
	builder.setBuildPoint(r_hdr);
	auto *phi_r = builder.addInstruction(u32_type, spv::OpPhi);
	auto *r_cond = builder.addInstruction(bool_type, spv::OpULessThan);
	r_cond->addIdOperand(phi_r->getResultId());
	r_cond->addIdOperand(builder.makeUintConstant(view.mat.rows));
	builder.createLoopMerge(r_merge, r_cont, 0);
	builder.createConditionalBranch(r_cond->getResultId(), r_body, r_merge);

	builder.setBuildPoint(r_body);
	spv::Id init_acc = builder.makeNullConstant(loop_acc_type);
	if (has_bias)
	{
		spv::Id b_val = p_bias_vec;
		if (view.mat.rows > 1u)
		{
			auto *b_r = builder.addInstruction(acc_spv_type, spv::OpVectorExtractDynamic);
			b_r->addIdOperand(p_bias_vec);
			b_r->addIdOperand(phi_r->getResultId());
			b_val = b_r->getResultId();
		}
		if (loop_acc_type != acc_spv_type)
		{
			auto *bc = builder.addInstruction(loop_acc_type, spv::OpBitcast);
			bc->addIdOperand(b_val);
			b_val = bc->getResultId();
		}
		init_acc = b_val;
	}

	spv::Id row_acc_id = init_acc;
	if (full_chunks > 0)
	{
		builder.createBranch(k_hdr);
		builder.setBuildPoint(k_hdr);
		auto *phi_g = builder.addInstruction(u32_type, spv::OpPhi);
		auto *phi_acc = builder.addInstruction(loop_acc_type, spv::OpPhi);
		auto *k_cond = builder.addInstruction(bool_type, spv::OpULessThan);
		k_cond->addIdOperand(phi_g->getResultId());
		k_cond->addIdOperand(builder.makeUintConstant(full_chunks));
		builder.createLoopMerge(k_merge, k_cont, 0);
		builder.createConditionalBranch(k_cond->getResultId(), k_body, k_merge);

		builder.setBuildPoint(k_body);
		spv::Id next_acc_id = 0;

		if (dot_mode == LinAlgMatVecDotMode::Int8Dot4)
		{
			auto *k0 = builder.addInstruction(u32_type, spv::OpShiftLeftLogical);
			k0->addIdOperand(phi_g->getResultId());
			k0->addIdOperand(builder.makeUintConstant(2));

			spv::Id mat_word = 0;
			if (use_u32_dot4_row_load)
			{
				spv::Id byte_addr = emit_builder_addr(phi_r->getResultId(), k0->getResultId());
				mat_word = builder_load_linalg_u32_word(impl, buf.is_ssbo, p_buf, byte_addr);
			}
			else
			{
				mat_word = builder.makeUintConstant(0);
				for (uint32_t j = 0; j < 4u; j++)
				{
					spv::Id kj = k0->getResultId();
					if (j != 0)
					{
						auto *add_j = builder.addInstruction(u32_type, spv::OpIAdd);
						add_j->addIdOperand(k0->getResultId());
						add_j->addIdOperand(builder.makeUintConstant(j));
						kj = add_j->getResultId();
					}
					spv::Id b = builder_load_linalg_raw_element(
					    impl, buf.is_ssbo, p_buf, emit_builder_addr(phi_r->getResultId(), kj),
					    LinAlgComponentType::U8);
					if (!b)
					{
						builder.setBuildPoint(saved_build_point);
						return false;
					}
					auto *widen = builder.addInstruction(u32_type, spv::OpUConvert);
					widen->addIdOperand(b);
					auto *ins = builder.addInstruction(u32_type, spv::OpBitFieldInsert);
					ins->addIdOperand(mat_word);
					ins->addIdOperand(widen->getResultId());
					ins->addIdOperand(builder.makeUintConstant(j * 8u));
					ins->addIdOperand(builder.makeUintConstant(8u));
					mat_word = ins->getResultId();
				}
			}

			spv::Id in_word = p_in_vec;
			if (in_param_count > 1u)
			{
				auto *ext = builder.addInstruction(u32_type, spv::OpVectorExtractDynamic);
				ext->addIdOperand(p_in_vec);
				ext->addIdOperand(phi_g->getResultId());
				in_word = ext->getResultId();
			}

			auto *dot = builder.addInstruction(u32_type, idot_op);
			dot->addIdOperand(idot_swap_operands ? in_word : mat_word);
			dot->addIdOperand(idot_swap_operands ? mat_word : in_word);
			dot->addImmediateOperand(spv::PackedVectorFormatPackedVectorFormat4x8BitKHR);

			auto *sum = builder.addInstruction(u32_type, spv::OpIAdd);
			sum->addIdOperand(phi_acc->getResultId());
			sum->addIdOperand(dot->getResultId());
			next_acc_id = sum->getResultId();
		}
		else if (dot_mode == LinAlgMatVecDotMode::Float16Dot2F16 ||
		         dot_mode == LinAlgMatVecDotMode::Float16Dot2F32)
		{
			auto *k0 = builder.addInstruction(u32_type, spv::OpShiftLeftLogical);
			k0->addIdOperand(phi_g->getResultId());
			k0->addIdOperand(builder.makeUintConstant(1));

			spv::Id mat_pair = 0;
			if (mat_comp == LinAlgComponentType::F16 && !is_col_major && view.stride_aligned4)
			{
				spv::Id w = builder_load_linalg_u32_word(
				    impl, buf.is_ssbo, p_buf, emit_builder_addr(phi_r->getResultId(), k0->getResultId()));
				auto *bc = builder.addInstruction(f16x2_type, spv::OpBitcast);
				bc->addIdOperand(w);
				mat_pair = bc->getResultId();
			}
			else
			{
				spv::Id m0_raw = builder_load_linalg_raw_element(
				    impl, buf.is_ssbo, p_buf, emit_builder_addr(phi_r->getResultId(), k0->getResultId()), mat_comp);
				auto *k1 = builder.addInstruction(u32_type, spv::OpIAdd);
				k1->addIdOperand(k0->getResultId());
				k1->addIdOperand(builder.makeUintConstant(1));
				spv::Id m1_raw = builder_load_linalg_raw_element(
				    impl, buf.is_ssbo, p_buf, emit_builder_addr(phi_r->getResultId(), k1->getResultId()), mat_comp);
				if (!m0_raw || !m1_raw)
				{
					builder.setBuildPoint(saved_build_point);
					return false;
				}
				spv::Id m0 = builder_convert_linalg_scalar_comp(impl, m0_raw, mat_comp, LinAlgComponentType::F16);
				spv::Id m1 = builder_convert_linalg_scalar_comp(impl, m1_raw, mat_comp, LinAlgComponentType::F16);
				if (!m0 || !m1)
				{
					builder.setBuildPoint(saved_build_point);
					return false;
				}
				auto *pair = builder.addInstruction(f16x2_type, spv::OpCompositeConstruct);
				pair->addIdOperand(m0);
				pair->addIdOperand(m1);
				mat_pair = pair->getResultId();
			}

			spv::Id in_u32 = p_in_vec;
			if (in_param_count > 1u)
			{
				auto *ext = builder.addInstruction(u32_type, spv::OpVectorExtractDynamic);
				ext->addIdOperand(p_in_vec);
				ext->addIdOperand(phi_g->getResultId());
				in_u32 = ext->getResultId();
			}
			auto *in_pair = builder.addInstruction(f16x2_type, spv::OpBitcast);
			in_pair->addIdOperand(in_u32);

			auto *dot = builder.addInstruction(acc_spv_type, fdot_op);
			dot->addIdOperand(mat_pair);
			dot->addIdOperand(in_pair->getResultId());
			dot->addIdOperand(phi_acc->getResultId());
			next_acc_id = dot->getResultId();
		}
		else
		{
			spv::Id byte_addr = emit_builder_addr(phi_r->getResultId(), phi_g->getResultId());
			spv::Id m_raw = builder_load_linalg_raw_element(impl, buf.is_ssbo, p_buf, byte_addr, mat_comp);
			if (!m_raw)
			{
				builder.setBuildPoint(saved_build_point);
				return false;
			}
			spv::Id m_val = builder_convert_linalg_scalar_comp(impl, m_raw, mat_comp, acc_comp);
			if (!m_val)
			{
				builder.setBuildPoint(saved_build_point);
				return false;
			}

			spv::Id in_k = p_in_vec;
			if (in_param_count > 1u)
			{
				auto *ext = builder.addInstruction(acc_spv_type, spv::OpVectorExtractDynamic);
				ext->addIdOperand(p_in_vec);
				ext->addIdOperand(phi_g->getResultId());
				in_k = ext->getResultId();
			}

			auto *prod = builder.addInstruction(acc_spv_type, mul_op);
			prod->addIdOperand(m_val);
			prod->addIdOperand(in_k);

			auto *sum = builder.addInstruction(acc_spv_type, add_op);
			sum->addIdOperand(phi_acc->getResultId());
			sum->addIdOperand(prod->getResultId());
			next_acc_id = sum->getResultId();
		}
		builder.createBranch(k_cont);

		builder.setBuildPoint(k_cont);
		auto *g_next = builder.addInstruction(u32_type, spv::OpIAdd);
		g_next->addIdOperand(phi_g->getResultId());
		g_next->addIdOperand(builder.makeUintConstant(1));
		builder.createBranch(k_hdr);

		phi_g->addIdOperand(builder.makeUintConstant(0));
		phi_g->addIdOperand(r_body->getId());
		phi_g->addIdOperand(g_next->getResultId());
		phi_g->addIdOperand(k_cont->getId());

		phi_acc->addIdOperand(init_acc);
		phi_acc->addIdOperand(r_body->getId());
		phi_acc->addIdOperand(next_acc_id);
		phi_acc->addIdOperand(k_cont->getId());

		builder.setBuildPoint(k_merge);
		row_acc_id = phi_acc->getResultId();
	}

	if (tail_elems > 0)
	{
		uint32_t k_tail_base = full_chunks * chunk_elems;
		spv::Id in_tail_u32 = p_in_vec;
		if (in_param_count > 1u)
		{
			auto *ext = builder.addInstruction(u32_type, spv::OpCompositeExtract);
			ext->addIdOperand(p_in_vec);
			ext->addImmediateOperand(full_chunks);
			in_tail_u32 = ext->getResultId();
		}

		if (dot_mode == LinAlgMatVecDotMode::Int8Dot4)
		{
			spv::Id mat_word = builder.makeUintConstant(0);
			for (uint32_t j = 0; j < tail_elems; j++)
			{
				spv::Id b = builder_load_linalg_raw_element(
				    impl, buf.is_ssbo, p_buf,
				    emit_builder_addr(phi_r->getResultId(), builder.makeUintConstant(k_tail_base + j)),
				    LinAlgComponentType::U8);
				if (!b)
				{
					builder.setBuildPoint(saved_build_point);
					return false;
				}
				auto *widen = builder.addInstruction(u32_type, spv::OpUConvert);
				widen->addIdOperand(b);
				auto *ins = builder.addInstruction(u32_type, spv::OpBitFieldInsert);
				ins->addIdOperand(mat_word);
				ins->addIdOperand(widen->getResultId());
				ins->addIdOperand(builder.makeUintConstant(j * 8u));
				ins->addIdOperand(builder.makeUintConstant(8u));
				mat_word = ins->getResultId();
			}

			auto *dot = builder.addInstruction(u32_type, idot_op);
			dot->addIdOperand(idot_swap_operands ? in_tail_u32 : mat_word);
			dot->addIdOperand(idot_swap_operands ? mat_word : in_tail_u32);
			dot->addImmediateOperand(spv::PackedVectorFormatPackedVectorFormat4x8BitKHR);

			auto *sum = builder.addInstruction(u32_type, spv::OpIAdd);
			sum->addIdOperand(row_acc_id);
			sum->addIdOperand(dot->getResultId());
			row_acc_id = sum->getResultId();
		}
		else if (dot_mode == LinAlgMatVecDotMode::Float16Dot2F16 ||
		         dot_mode == LinAlgMatVecDotMode::Float16Dot2F32)
		{
			spv::Id m0_raw = builder_load_linalg_raw_element(
			    impl, buf.is_ssbo, p_buf,
			    emit_builder_addr(phi_r->getResultId(), builder.makeUintConstant(k_tail_base)), mat_comp);
			if (!m0_raw)
			{
				builder.setBuildPoint(saved_build_point);
				return false;
			}
			spv::Id m0 = builder_convert_linalg_scalar_comp(impl, m0_raw, mat_comp, LinAlgComponentType::F16);
			if (!m0)
			{
				builder.setBuildPoint(saved_build_point);
				return false;
			}
			auto *mat_pair = builder.addInstruction(f16x2_type, spv::OpCompositeConstruct);
			mat_pair->addIdOperand(m0);
			mat_pair->addIdOperand(builder.makeNullConstant(f16_type));

			auto *in_pair = builder.addInstruction(f16x2_type, spv::OpBitcast);
			in_pair->addIdOperand(in_tail_u32);

			auto *dot = builder.addInstruction(acc_spv_type, fdot_op);
			dot->addIdOperand(mat_pair->getResultId());
			dot->addIdOperand(in_pair->getResultId());
			dot->addIdOperand(row_acc_id);
			row_acc_id = dot->getResultId();
		}
	}

	{
		spv::Id store_val = row_acc_id;
		if (loop_acc_type != acc_spv_type)
		{
			auto *bc = builder.addInstruction(acc_spv_type, spv::OpBitcast);
			bc->addIdOperand(store_val);
			store_val = bc->getResultId();
		}
		if (view.mat.rows == 1u)
		{
			auto *st = builder.addInstruction(spv::OpStore);
			st->addIdOperand(out_var);
			st->addIdOperand(store_val);
		}
		else
		{
			auto *out_ptr = builder.addInstruction(
			    builder.makePointer(spv::StorageClassFunction, acc_spv_type), spv::OpInBoundsAccessChain);
			out_ptr->addIdOperand(out_var);
			out_ptr->addIdOperand(phi_r->getResultId());
			auto *st = builder.addInstruction(spv::OpStore);
			st->addIdOperand(out_ptr->getResultId());
			st->addIdOperand(store_val);
		}
	}
	builder.createBranch(r_cont);

	builder.setBuildPoint(r_cont);
	auto *r_next = builder.addInstruction(u32_type, spv::OpIAdd);
	r_next->addIdOperand(phi_r->getResultId());
	r_next->addIdOperand(builder.makeUintConstant(1));
	builder.createBranch(r_hdr);

	phi_r->addIdOperand(builder.makeUintConstant(0));
	phi_r->addIdOperand(entry->getId());
	phi_r->addIdOperand(r_next->getResultId());
	phi_r->addIdOperand(r_cont->getId());

	builder.setBuildPoint(r_merge);
	auto *final_vec = builder.addInstruction(out_acc_vec_type, spv::OpLoad);
	final_vec->addIdOperand(out_var);
	builder.makeReturnValue(final_vec->getResultId());
	builder.setBuildPoint(saved_build_point);

	auto *call = impl.allocate(spv::OpFunctionCall, out_acc_vec_type);
	call->add_id(func->getId());
	call->add_id(in_param_arg_id);
	call->add_id(view.byte_offset_id);
	call->add_id(view.byte_stride_id);
	if (has_bias)
		call->add_id(bias_vec_id);
	if (buf.param_arg_id)
		call->add_id(buf.param_arg_id);
	impl.add(call);

	if (out_acc_vec_type == ret_vec_spv_ty)
	{
		impl.rewrite_value(instruction, call->id);
		return true;
	}

	auto *ctor = impl.allocate(spv::OpCompositeConstruct, instruction, ret_vec_spv_ty);
	for (uint32_t r = 0; r < view.mat.rows; r++)
	{
		spv::Id elem_val = call->id;
		if (view.mat.rows > 1u)
		{
			auto *ext = impl.allocate(spv::OpCompositeExtract, acc_spv_type);
			ext->add_id(call->id);
			ext->add_literal(r);
			impl.add(ext);
			elem_val = ext->id;
		}
		spv::Id out_lane = convert_linalg_component_to_dxil_scalar(impl, elem_val, acc_comp, out_elem_llvm);
		if (!out_lane)
			return false;
		ctor->add_id(out_lane);
	}
	impl.add(ctor);
	return true;
}

static bool emit_linalg_matrix_outer_product(Converter::Impl &impl, const llvm::CallInst *instruction,
                                             const LinAlgModuleTypes &types)
{
	const LinAlgMatrixType *mat = types.find(instruction->getType());
	if (!mat)
		return false;

	uint32_t in_signed_raw = 0;
	if (!get_constant_operand(instruction, 1, &in_signed_raw))
		return false;
	bool in_signed = (in_signed_raw != 0);

	spv::Id mat_struct_type = impl.get_type_id(instruction->getType());
	spv::Id comp_spv_type = get_linalg_scalar_type_id(impl, mat->component);
	if (!mat_struct_type || !comp_spv_type)
		return false;

	auto &builder = impl.builder();
	auto convert_vec = [&](const llvm::Value *v, uint32_t expected_len) -> spv::Id {
		auto *vt = llvm::cast<llvm::VectorType>(v->getType());
		const llvm::Type *elem_llvm = vt->getVectorElementType();
		spv::Id elem_spv = impl.get_type_id(elem_llvm);
		spv::Id v_id = impl.get_id_for_value(v);
		spv::Id dst_vec_type = builder.makeVectorType(comp_spv_type, int(expected_len));

		Vector<spv::Id> elems;
		elems.reserve(expected_len);
		for (uint32_t i = 0; i < expected_len; i++)
		{
			auto *ext = impl.allocate(spv::OpCompositeExtract, elem_spv);
			ext->add_id(v_id);
			ext->add_literal(i);
			impl.add(ext);
			spv::Id c = convert_dxil_scalar_to_linalg_component(
			    impl, ext->id, elem_llvm, in_signed, LinAlgComponentType(mat->component));
			if (!c)
				return 0;
			elems.push_back(c);
		}
		auto *ctor = impl.allocate(spv::OpCompositeConstruct, dst_vec_type);
		for (spv::Id id : elems)
			ctor->add_id(id);
		impl.add(ctor);
		return ctor->id;
	};

	spv::Id conv_a = convert_vec(instruction->getOperand(2), mat->rows);
	spv::Id conv_b = convert_vec(instruction->getOperand(3), mat->cols);
	if (!conv_a || !conv_b)
		return false;

	auto *outer = impl.allocate(spv::OpCompositeConstruct, instruction, mat_struct_type);
	outer->add_id(conv_a);
	outer->add_id(conv_b);
	impl.add(outer);
	return true;
}

static bool emit_linalg_convert(Converter::Impl &impl, const llvm::CallInst *instruction)
{
	uint32_t src_interp_raw = 0, dst_interp_raw = 0;
	if (!get_constant_operand(instruction, 2, &src_interp_raw) ||
	    !get_constant_operand(instruction, 3, &dst_interp_raw))
		return false;

	auto src_comp = LinAlgComponentType(src_interp_raw);
	auto dst_comp = LinAlgComponentType(dst_interp_raw);

	uint32_t src_logical = 0, dst_logical = 0;
	if (!resolve_linalg_convert_packing(instruction->getOperand(1)->getType(), src_comp,
	                                    instruction->getType(), dst_comp,
	                                    &src_logical, &dst_logical))
		return false;

	Vector<spv::Id> unpacked;
	if (!unpack_linalg_vector(impl, instruction->getOperand(1), src_comp, src_logical, unpacked))
		return false;

	Vector<spv::Id> converted;
	converted.reserve(unpacked.size());
	for (spv::Id s : unpacked)
	{
		spv::Id c = convert_linalg_scalar_comp(impl, s, src_comp, dst_comp);
		if (!c)
			return false;
		converted.push_back(c);
	}

	spv::Id packed = pack_linalg_vector(impl, converted, dst_comp, instruction->getType());
	if (!packed)
		return false;

	impl.rewrite_value(instruction, packed);
	return true;
}

static bool emit_linalg_vector_accumulate_to_descriptor(Converter::Impl &impl, const llvm::CallInst *instruction)
{
	spv::Id handle_id = impl.get_id_for_value(instruction->getOperand(1));
	auto meta_itr = impl.handle_to_resource_meta.find(handle_id);
	if (meta_itr == impl.handle_to_resource_meta.end())
		return false;
	const auto &meta = meta_itr->second;

	bool is_ssbo = (meta.storage == spv::StorageClassStorageBuffer);
	bool is_bda = (meta.storage == spv::StorageClassPhysicalStorageBuffer);
	if (!is_ssbo && !is_bda)
		return false;

	const llvm::Value *vec_val = instruction->getOperand(4);
	auto *vt = llvm::cast<llvm::VectorType>(vec_val->getType());
	const llvm::Type *elem_llvm = vt->getVectorElementType();
	uint32_t vec_len = vt->getVectorNumElements();

	LinAlgComponentType comp;
	if (elem_llvm->getTypeID() == llvm::Type::TypeID::FloatTyID)
		comp = LinAlgComponentType::F32;
	else if (elem_llvm->getTypeID() == llvm::Type::TypeID::HalfTyID)
		comp = LinAlgComponentType::F16;
	else
		comp = LinAlgComponentType::U32;

	LinAlgAtomicTargetInfo info = {};
	if (!resolve_linalg_atomic_target(impl, comp, is_ssbo, &info))
		return false;

	auto &builder = impl.builder();
	spv::Id u32_type = builder.makeUintType(32);
	spv::Id base_off_id = impl.get_id_for_value(instruction->getOperand(2));
	spv::Id vec_id = impl.get_id_for_value(vec_val);
	spv::Id elem_spv_type = impl.get_type_id(elem_llvm);

	for (uint32_t i = 0; i < vec_len; i++)
	{
		auto *ext = impl.allocate(spv::OpCompositeExtract, elem_spv_type);
		ext->add_id(vec_id);
		ext->add_literal(i);
		impl.add(ext);

		spv::Id val = ext->id;
		if (comp == LinAlgComponentType::F16 && elem_spv_type != info.atomic_elem_type)
		{
			auto *fconv = impl.allocate(spv::OpFConvert, info.atomic_elem_type);
			fconv->add_id(val);
			impl.add(fconv);
			val = fconv->id;
		}

		spv::Id byte_addr = base_off_id;
		if (i != 0)
		{
			auto *add_i = impl.allocate(spv::OpIAdd, u32_type);
			add_i->add_id(byte_addr);
			add_i->add_id(builder.makeUintConstant(i * info.elem_bytes));
			impl.add(add_i);
			byte_addr = add_i->id;
		}

		if (!emit_linalg_buffer_atomic_add_scalar(impl, meta, handle_id, info, byte_addr, val, false))
			return false;
	}
	return true;
}

bool emit_linalg_instruction(Converter::Impl &impl, const llvm::CallInst *instruction)
{
	uint32_t opcode = 0;
	if (!get_constant_operand(instruction, 0, &opcode))
		return false;

	if (!impl.options.linear_algebra)
	{
		LOGE("DXIL 1.10 Linear Algebra opcode %u is not implemented yet.\n", opcode);
		return false;
	}

	if (!validate_linalg_instruction(impl, instruction, opcode))
		return false;

	const LinAlgModuleTypes *types = impl.get_linalg_module_types();
	if (!types)
		return false;

	switch (DXIL::Op(opcode))
	{
	case DXIL::Op::LinAlgMatrixMultiplyAccumulate:
		return emit_linalg_matrix_mul_add(impl, instruction, *types, true);
	case DXIL::Op::LinAlgFillMatrix:
		return emit_linalg_fill_matrix(impl, instruction, *types);
	case DXIL::Op::LinAlgCopyConvertMatrix:
		return emit_linalg_copy_convert_matrix(impl, instruction, *types);
	case DXIL::Op::LinAlgMatrixLoadFromDescriptor:
		return emit_linalg_load_from_descriptor(impl, instruction, *types);
	case DXIL::Op::LinAlgMatrixLoadFromMemory:
		return emit_linalg_load_from_memory(impl, instruction, *types);
	case DXIL::Op::LinAlgMatrixLength:
		return emit_linalg_matrix_length(impl, instruction);
	case DXIL::Op::LinAlgMatrixGetCoordinate:
		return emit_linalg_matrix_get_coordinate(impl, instruction);
	case DXIL::Op::LinAlgMatrixGetElement:
		return emit_linalg_matrix_get_element(impl, instruction, *types);
	case DXIL::Op::LinAlgMatrixSetElement:
		return emit_linalg_matrix_set_element(impl, instruction, *types);
	case DXIL::Op::LinAlgMatrixStoreToDescriptor:
		return emit_linalg_store_to_descriptor(impl, instruction, *types);
	case DXIL::Op::LinAlgMatrixStoreToMemory:
		return emit_linalg_store_to_memory(impl, instruction, *types);
	case DXIL::Op::LinAlgMatrixQueryAccumulatorLayout:
		return emit_linalg_query_accumulator_layout(impl, instruction);
	case DXIL::Op::LinAlgMatrixMultiply:
		return emit_linalg_matrix_mul_add(impl, instruction, *types, false);
	case DXIL::Op::LinAlgMatrixAccumulate:
		return emit_linalg_matrix_accumulate(impl, instruction, *types);
	case DXIL::Op::LinAlgMatVecMul:
		return emit_linalg_mat_vec_mul(impl, instruction, false);
	case DXIL::Op::LinAlgMatVecMulAdd:
		return emit_linalg_mat_vec_mul(impl, instruction, true);
	case DXIL::Op::LinAlgMatrixAccumulateToDescriptor:
		return emit_linalg_accumulate_to_descriptor(impl, instruction, *types);
	case DXIL::Op::LinAlgMatrixAccumulateToMemory:
		return emit_linalg_accumulate_to_memory(impl, instruction, *types);
	case DXIL::Op::LinAlgMatrixOuterProduct:
		return emit_linalg_matrix_outer_product(impl, instruction, *types);
	case DXIL::Op::LinAlgConvert:
		return emit_linalg_convert(impl, instruction);
	case DXIL::Op::LinAlgVectorAccumulateToDescriptor:
		return emit_linalg_vector_accumulate_to_descriptor(impl, instruction);

	default:
		LOGE("DXIL 1.10 Linear Algebra opcode %u is not implemented yet.\n", opcode);
		return false;
	}
}
} // namespace dxil_spv
