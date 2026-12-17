/* Copyright (c) 2026 the amdgpu-wddm fork of dxil-spirv
 * SPDX-License-Identifier: MIT
 *
 * The matrix type of shader model 6.10 Linear Algebra, read from the module.
 */

#include "dxil_linalg.hpp"
#include "opcodes/converter_impl.hpp"
#include "logging.hpp"
#include <stdio.h>
#include <string.h>

namespace dxil_spv
{
static const char *matrix_type_name_prefix = "dx.types.LinAlgMatrix";

static const llvm::StructType *matrix_struct_type(const llvm::Type *type)
{
	auto *struct_type = llvm::dyn_cast<llvm::StructType>(type);
	if (!struct_type || !struct_type->hasName())
		return nullptr;
	if (struct_type->getName().compare(0, strlen(matrix_type_name_prefix), matrix_type_name_prefix) != 0)
		return nullptr;
	return struct_type;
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

/* Checks one matrix type: that the module records it, that its name agrees with that record, and that its five
 * fields are values the shader model has. */
static bool validate_matrix_type(Converter::Impl &impl, const LinAlgModuleTypes &types, const llvm::Type *type,
                                 uint32_t opcode)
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

	/* BFLOAT16 is the one component that this item gates. The two 8-bit float components have their own path:
	 * the AGS work emulates them where the device has no native support, and which of the two routes a matrix
	 * takes is decided where the operation is translated, so they are gated with the operations and not here. */
	if (LinAlgComponentType(recorded->component) == LinAlgComponentType::BFloat16 && !impl.options.bfloat16)
	{
		LOGE("Linear Algebra matrix %s: component %u is BFLOAT16, and bfloat16 support is off.\n",
		     name, recorded->component);
		return false;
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

	/* The types are read where they are needed, because the first Linear Algebra operation ends the translation
	 * today. When the operations are translated, this moves to a member of Converter::Impl. */
	LinAlgModuleTypes types;
	if (!types.parse(*impl.current_module))
		return false;

	if (!validate_matrix_type(impl, types, instruction->getType(), opcode))
		return false;

	unsigned count = instruction->getNumOperands();
	for (unsigned i = 1; i < count; i++)
	{
		auto *operand = instruction->getOperand(i);
		if (!operand)
			continue;
		if (!validate_matrix_type(impl, types, operand->getType(), opcode))
			return false;
	}

	return true;
}
} // namespace dxil_spv
