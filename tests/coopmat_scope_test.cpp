/* Copyright (c) 2026 the amdgpu-wddm fork of dxil-spirv
// Copyright (c) 2026 D-Ogi
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * The scope of a cooperative matrix type is part of the type. This test holds the two answers that
 * Builder::makeCooperativeMatrixType() must give: one id for two requests of one scope, and two ids for two
 * scopes of one shape. The Linear Algebra opcodes of shader model 6.10 need the second answer, because a
 * thread group matrix and a wave matrix of the same shape live in one module.
 */

#include "SpvBuilder.h"
#include "thread_local_allocator.hpp"
#include <stdio.h>

static int failures;

static void check(bool condition, const char *what)
{
	if (condition)
	{
		printf("ok    %s\n", what);
	}
	else
	{
		printf("FAIL  %s\n", what);
		failures++;
	}
}

static int run_tests()
{
	spv::Builder builder(0);

	const spv::Id f16 = builder.makeFloatType(16);
	const spv::Id u32 = builder.makeUintType(32);
	const spv::Id rows = builder.makeUintConstant(16);
	const spv::Id cols = builder.makeUintConstant(16);
	const spv::Id use_a = builder.makeUintConstant(0);
	const spv::Id use_acc = builder.makeUintConstant(2);

	const spv::Id subgroup_1 = builder.makeCooperativeMatrixType(f16, rows, cols, use_acc);
	const spv::Id subgroup_2 = builder.makeCooperativeMatrixType(f16, rows, cols, use_acc);
	check(subgroup_1 == subgroup_2, "two requests of the default scope give one id");

	/* The search must not make the constant of the scope. The first type of a module gets its id before that
	 * constant, as it did before the scope was a parameter, so every committed reference output keeps its ids.
	 * The scope of this module is the subgroup scope, which is the value 3, and no caller above made it. */
	const spv::Id scope_constant = builder.makeUintConstant(spv::ScopeSubgroup);
	check(subgroup_1 < scope_constant, "the type is built before the constant of its scope");

	const spv::Id subgroup_3 = builder.makeCooperativeMatrixType(f16, rows, cols, use_acc, spv::ScopeSubgroup);
	check(subgroup_1 == subgroup_3, "the default scope is the subgroup scope");

	const spv::Id workgroup = builder.makeCooperativeMatrixType(f16, rows, cols, use_acc, spv::ScopeWorkgroup);
	check(workgroup != subgroup_1, "a workgroup matrix of one shape is not the subgroup matrix of that shape");

	const spv::Id workgroup_again = builder.makeCooperativeMatrixType(f16, rows, cols, use_acc, spv::ScopeWorkgroup);
	check(workgroup == workgroup_again, "two requests of the workgroup scope give one id");

	/* The other operands still separate types, with the scope in the key. */
	check(builder.makeCooperativeMatrixType(f16, rows, cols, use_a, spv::ScopeWorkgroup) != workgroup,
	      "a different use is a different type at one scope");
	check(builder.makeCooperativeMatrixType(u32, rows, cols, use_acc, spv::ScopeWorkgroup) != workgroup,
	      "a different element type is a different type at one scope");

	return failures == 0 ? 0 : 1;
}

int main()
{
	dxil_spv::begin_thread_allocator_context();
	const int result = run_tests();
	dxil_spv::end_thread_allocator_context();
	if (result == 0)
		printf("PASSED: the scope is part of the cooperative matrix type\n");
	return result;
}
