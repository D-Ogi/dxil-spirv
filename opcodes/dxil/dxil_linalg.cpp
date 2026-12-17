/* Copyright (c) 2026 the amdgpu-wddm fork of dxil-spirv
 * SPDX-License-Identifier: MIT
 *
 * Shader model 6.10 Linear Algebra matrix types, validation, and translation.
 */

#include "dxil_linalg.hpp"
#include "dxil_common.hpp"
#include "opcodes/converter_impl.hpp"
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
	            4, LINALG_LAYOUT_ANY, LINALG_LAYOUT_ANY, 5, 1, LinAlgResourceRule::RawBufferSrvOrUav, true, true, false },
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
	            5, LINALG_LAYOUT_ROW_COL, LINALG_LAYOUT_OUTER, 6, 2, LinAlgResourceRule::RawBufferUavOnly, true, false, false },
	/* 339 */ { DXIL::Op::LinAlgMatrixAccumulateToMemory, "LinAlgMatrixAccumulateToMemory", 6,
	            false, LINALG_SCOPE_NONE, LINALG_USE_NONE,
	            { 1, -1, -1 }, { LINALG_SCOPE_WAVE_OR_TG, 0, 0 }, { LINALG_USE_ACC, 0, 0 }, false,
	            5, LINALG_LAYOUT_ROW_COL, LINALG_LAYOUT_NONE, -1, 2, LinAlgResourceRule::TgsmPointer, true, false, false },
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

	return make_linalg_coopmat_type_id(impl, *mat, struct_type->getName().c_str());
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
		    ret_mat->scope == uint32_t(LinAlgMatrixScope::Thread) &&
		    ret_mat->use != uint32_t(LinAlgMatrixUse::A))
		{
			LOGE("Linear Algebra %s (opcode %u): thread-scope matrix requires use A (0), got use %u.\n",
			     rule->name, opcode, ret_mat->use);
			return false;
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
				tracking->add_accessed_vecsize(RawType::Integer, RawWidth::B8, 1);
			}
		}
		break;

	case DXIL::Op::LinAlgMatrixStoreToDescriptor:
	case DXIL::Op::LinAlgMatrixAccumulateToDescriptor:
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

	case DXIL::Op::LinAlgVectorAccumulateToDescriptor:
		impl.shader_analysis.has_side_effects = true;
		if (instruction->getNumOperands() > 1)
		{
			if (auto *tracking = find_linalg_access_tracking(impl, instruction->getOperand(1), true))
			{
				tracking->has_written = true;
				tracking->add_accessed_vecsize(RawType::Integer, RawWidth::B8, 1);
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

static spv::Id build_linalg_tgsm_access_chain(Converter::Impl &impl,
                                              const llvm::Value *memory_val,
                                              const llvm::Value *offset_val)
{
	auto &builder = impl.builder();
	auto *ptr_type = llvm::dyn_cast<llvm::PointerType>(memory_val->getType());
	if (!ptr_type)
		return 0;

	const llvm::Type *pointee_type = ptr_type->getPointerElementType();
	auto *const_off = llvm::dyn_cast<llvm::ConstantInt>(offset_val);
	bool zero_offset = const_off && const_off->getUniqueInteger().getZExtValue() == 0;

	/* Direct array pointer [N x T] addrspace(3)* */
	if (auto *arr_type = llvm::dyn_cast<llvm::ArrayType>(pointee_type))
	{
		spv::Id off_id = get_u32_index_id(impl, offset_val);
		if (!off_id)
			return 0;
		spv::Id elem_spv_type = get_tgsm_element_spv_type(impl, memory_val, arr_type->getArrayElementType());
		auto *chain = impl.allocate(spv::OpInBoundsAccessChain,
		                            builder.makePointer(spv::StorageClassWorkgroup, elem_spv_type));
		chain->add_id(impl.get_id_for_value(memory_val));
		chain->add_id(off_id);
		impl.add(chain);
		return chain->id;
	}

	/* Scalar/vector element pointer with zero offset and already-emitted instruction GEP: reuse directly. */
	if (zero_offset && !llvm::isa<llvm::ConstantExpr>(memory_val))
		return impl.get_id_for_value(memory_val);

	/* Unwrap GEP / ConstantExpr GEP back to the enclosing array so we can fold/add element offset. */
	const llvm::Value *gep_base = nullptr;
	Vector<const llvm::Value *> indices;
	if (!extract_gep_operands(memory_val, &gep_base, indices) || indices.size() < 2)
	{
		if (zero_offset)
			return impl.get_id_for_value(memory_val);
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
			return impl.get_id_for_value(memory_val);
		LOGE("Linear Algebra memory operation: non-zero offset requires indexing into a groupshared array.\n");
		return 0;
	}

	const llvm::Value *last_idx = indices.back();
	auto *last_ci = llvm::dyn_cast<llvm::ConstantInt>(last_idx);
	spv::Id final_idx_id = 0;

	if (last_ci && const_off)
	{
		uint64_t base_u64 = last_ci->getUniqueInteger().getZExtValue();
		uint64_t off_u64 = const_off->getUniqueInteger().getZExtValue();
		if (base_u64 > UINT32_MAX || off_u64 > UINT32_MAX || base_u64 > UINT32_MAX - off_u64)
		{
			LOGE("Linear Algebra memory operation: groupshared element offset overflows uint32.\n");
			return 0;
		}
		final_idx_id = builder.makeUintConstant(uint32_t(base_u64 + off_u64));
	}
	else if (last_ci && last_ci->getUniqueInteger().getZExtValue() == 0)
	{
		final_idx_id = get_u32_index_id(impl, offset_val);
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
		spv::Id off_u32 = get_u32_index_id(impl, offset_val);
		if (!last_u32 || !off_u32)
			return 0;
		auto *add_op = impl.allocate(spv::OpIAdd, builder.makeUintType(32));
		add_op->add_id(last_u32);
		add_op->add_id(off_u32);
		impl.add(add_op);
		final_idx_id = add_op->id;
	}

	spv::Id elem_spv_type = get_tgsm_element_spv_type(impl, gep_base, pointee_type);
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

static bool emit_linalg_load_from_descriptor(Converter::Impl &impl, const llvm::CallInst *instruction,
                                             const LinAlgModuleTypes &types)
{
	const LinAlgMatrixType *mat = types.find(instruction->getType());
	if (!mat)
		return false;

	if (mat->scope == uint32_t(LinAlgMatrixScope::Thread))
	{
		LOGE("DXIL 1.10 Linear Algebra opcode %u (thread scope) is not implemented yet.\n",
		     uint32_t(DXIL::Op::LinAlgMatrixLoadFromDescriptor));
		return false;
	}

	uint32_t layout_raw = 0;
	uint32_t align_bytes = 0;
	if (!resolve_linalg_layout_constant(instruction->getOperand(4), &layout_raw) ||
	    !get_constant_operand(instruction, 5, &align_bytes))
		return false;

	spv::Id mat_type_id = impl.get_type_id(instruction->getType());
	if (!mat_type_id)
		return false;

	LinAlgDescriptorChain chain = {};
	if (!build_linalg_descriptor_access_chain(impl, instruction->getOperand(1),
	                                          instruction->getOperand(2), align_bytes, &chain))
		return false;

	spv::CooperativeMatrixLayout spv_layout = spv::CooperativeMatrixLayoutRowMajorKHR;
	spv::Id stride_id = 0;
	if (!resolve_descriptor_layout_and_stride(impl, *mat, LinAlgMatrixLayout(layout_raw),
	                                          instruction->getOperand(3), &spv_layout, &stride_id))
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
	if (!types.find(instruction->getType()))
		return false;

	uint32_t layout_raw = 0;
	if (!resolve_linalg_layout_constant(instruction->getOperand(4), &layout_raw))
		return false;

	spv::Id mat_type_id = impl.get_type_id(instruction->getType());
	if (!mat_type_id)
		return false;

	spv::Id ptr_id = build_linalg_tgsm_access_chain(impl, instruction->getOperand(1), instruction->getOperand(2));
	if (!ptr_id)
		return false;

	auto &builder = impl.builder();
	auto spv_layout = (LinAlgMatrixLayout(layout_raw) == LinAlgMatrixLayout::ColMajor)
	                      ? spv::CooperativeMatrixLayoutColumnMajorKHR
	                      : spv::CooperativeMatrixLayoutRowMajorKHR;

	auto *load = impl.allocate(spv::OpCooperativeMatrixLoadKHR, instruction, mat_type_id);
	load->add_id(ptr_id);
	load->add_id(builder.makeUintConstant(uint32_t(spv_layout)));
	load->add_id(impl.get_id_for_value(instruction->getOperand(3)));
	bool non_private = impl.execution_mode_meta.memory_model == spv::MemoryModelVulkan;
	add_vkmm_access_qualifiers(impl, load, { non_private, false, spv::ScopeWorkgroup });
	impl.add(load);
	return true;
}

static bool emit_linalg_store_to_memory(Converter::Impl &impl, const llvm::CallInst *instruction,
                                        const LinAlgModuleTypes &types)
{
	const llvm::Value *mat_val = instruction->getOperand(1);
	if (!types.find(mat_val->getType()))
		return false;

	uint32_t layout_raw = 0;
	if (!resolve_linalg_layout_constant(instruction->getOperand(5), &layout_raw))
		return false;

	spv::Id ptr_id = build_linalg_tgsm_access_chain(impl, instruction->getOperand(2), instruction->getOperand(3));
	if (!ptr_id)
		return false;

	auto &builder = impl.builder();
	auto spv_layout = (LinAlgMatrixLayout(layout_raw) == LinAlgMatrixLayout::ColMajor)
	                      ? spv::CooperativeMatrixLayoutColumnMajorKHR
	                      : spv::CooperativeMatrixLayoutRowMajorKHR;

	auto *store = impl.allocate(spv::OpCooperativeMatrixStoreKHR);
	store->add_id(ptr_id);
	store->add_id(impl.get_id_for_value(mat_val));
	store->add_id(builder.makeUintConstant(uint32_t(spv_layout)));
	store->add_id(impl.get_id_for_value(instruction->getOperand(4)));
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
	if (!mat_type_id || !elem_type_id)
		return false;

	spv::Id extracted_id = 0;
	if (auto *const_idx = llvm::dyn_cast<llvm::ConstantInt>(idx_val))
	{
		auto *extract = impl.allocate(spv::OpCompositeExtract, elem_type_id);
		extract->add_id(mat_id);
		extract->add_literal(uint32_t(const_idx->getUniqueInteger().getZExtValue()));
		impl.add(extract);
		extracted_id = extract->id;
	}
	else
	{
		auto &builder = impl.builder();
		spv::Id temp_var = impl.create_variable(spv::StorageClassFunction, mat_type_id);

		auto *store = impl.allocate(spv::OpStore);
		store->add_id(temp_var);
		store->add_id(mat_id);
		impl.add(store);

		auto *chain = impl.allocate(spv::OpInBoundsAccessChain,
		                            builder.makePointer(spv::StorageClassFunction, elem_type_id));
		chain->add_id(temp_var);
		chain->add_id(impl.get_id_for_value(idx_val));
		impl.add(chain);

		auto *load = impl.allocate(spv::OpLoad, elem_type_id);
		load->add_id(chain->id);
		impl.add(load);
		extracted_id = load->id;
	}

	spv::Id result_id = convert_linalg_component_to_dxil_scalar(
	    impl, extracted_id, LinAlgComponentType(mat->component), instruction->getType());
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
	if (!mat_type_id || !elem_type_id)
		return false;

	bool elem_is_signed = linalg_component_is_signed_int(LinAlgComponentType(mat->component));
	spv::Id converted_elem = convert_dxil_scalar_to_linalg_component(
	    impl, impl.get_id_for_value(elem_val), elem_val->getType(),
	    elem_is_signed, LinAlgComponentType(mat->component));
	if (!converted_elem)
		return false;

	if (auto *const_idx = llvm::dyn_cast<llvm::ConstantInt>(idx_val))
	{
		auto *insert = impl.allocate(spv::OpCompositeInsert, instruction, mat_type_id);
		insert->add_id(converted_elem);
		insert->add_id(mat_id);
		insert->add_literal(uint32_t(const_idx->getUniqueInteger().getZExtValue()));
		impl.add(insert);
		return true;
	}

	auto &builder = impl.builder();
	spv::Id temp_var = impl.create_variable(spv::StorageClassFunction, mat_type_id);

	auto *store_mat = impl.allocate(spv::OpStore);
	store_mat->add_id(temp_var);
	store_mat->add_id(mat_id);
	impl.add(store_mat);

	auto *chain = impl.allocate(spv::OpInBoundsAccessChain,
	                            builder.makePointer(spv::StorageClassFunction, elem_type_id));
	chain->add_id(temp_var);
	chain->add_id(impl.get_id_for_value(idx_val));
	impl.add(chain);

	auto *store_elem = impl.allocate(spv::OpStore);
	store_elem->add_id(chain->id);
	store_elem->add_id(converted_elem);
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

	default:
		LOGE("DXIL 1.10 Linear Algebra opcode %u is not implemented yet.\n", opcode);
		return false;
	}
}
} // namespace dxil_spv
