/* Copyright (c) 2026 the amdgpu-wddm fork of dxil-spirv
 * Copyright (c) 2026 D-Ogi
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * Strict C compilation and runtime check for SM 6.10 C API additions in dxil_spirv_c.h.
 */
#include "dxil_spirv_c.h"
#include <stdio.h>

int main(void)
{
	dxil_spv_option_debug_break_behavior opt;
	unsigned limit_bytes = 123u;

	opt.base.type = DXIL_SPV_OPTION_DEBUG_BREAK_BEHAVIOR;
	opt.behavior = DXIL_SPV_DEBUG_BREAK_BEHAVIOR_DEFAULT;

	if (dxil_spv_converter_supports_option(opt.base.type) != DXIL_SPV_TRUE)
	{
		fprintf(stderr, "FAIL: DXIL_SPV_OPTION_DEBUG_BREAK_BEHAVIOR not supported\n");
		return 1;
	}

	opt.behavior = DXIL_SPV_DEBUG_BREAK_BEHAVIOR_ALWAYS_BREAK;
	if (opt.behavior != 1)
	{
		fprintf(stderr, "FAIL: unexpected ALWAYS_BREAK enum value\n");
		return 1;
	}

	opt.behavior = DXIL_SPV_DEBUG_BREAK_BEHAVIOR_FORCE_NOP;
	if (opt.behavior != 2)
	{
		fprintf(stderr, "FAIL: unexpected FORCE_NOP enum value\n");
		return 1;
	}

	if (dxil_spv_converter_get_group_shared_limit_bytes(NULL, &limit_bytes) != DXIL_SPV_ERROR_INVALID_ARGUMENT)
	{
		fprintf(stderr, "FAIL: expected INVALID_ARGUMENT for NULL converter\n");
		return 1;
	}

	{
		dxil_spv_option_linear_algebra_support la_opt;
		dxil_spv_option_bfloat16_support bf16_opt;

		la_opt.base.type = DXIL_SPV_OPTION_LINEAR_ALGEBRA_SUPPORT;
		la_opt.enabled = DXIL_SPV_TRUE;
		bf16_opt.base.type = DXIL_SPV_OPTION_BFLOAT16_SUPPORT;
		bf16_opt.enabled = DXIL_SPV_TRUE;

		if (dxil_spv_converter_supports_option(la_opt.base.type) != DXIL_SPV_TRUE)
		{
			fprintf(stderr, "FAIL: DXIL_SPV_OPTION_LINEAR_ALGEBRA_SUPPORT not supported\n");
			return 1;
		}
		if (dxil_spv_converter_supports_option(bf16_opt.base.type) != DXIL_SPV_TRUE)
		{
			fprintf(stderr, "FAIL: DXIL_SPV_OPTION_BFLOAT16_SUPPORT not supported\n");
			return 1;
		}
		if (dxil_spv_supports_linear_algebra_translation() != DXIL_SPV_TRUE)
		{
			fprintf(stderr, "FAIL: dxil_spv_supports_linear_algebra_translation returned FALSE\n");
			return 1;
		}
	}

	{
		dxil_spv_option_mixed_float_dot_product mixed_opt;
		mixed_opt.base.type = DXIL_SPV_OPTION_MIXED_FLOAT_DOT_PRODUCT;
		mixed_opt.fp16_fp16_fp32 = DXIL_SPV_TRUE;
		mixed_opt.fp16_fp16_fp16 = DXIL_SPV_TRUE;
		mixed_opt.reserved[0] = DXIL_SPV_FALSE;
		mixed_opt.reserved[1] = DXIL_SPV_FALSE;
		mixed_opt.reserved[2] = DXIL_SPV_FALSE;

		if (dxil_spv_converter_supports_option(mixed_opt.base.type) != DXIL_SPV_TRUE)
		{
			fprintf(stderr, "FAIL: DXIL_SPV_OPTION_MIXED_FLOAT_DOT_PRODUCT not supported\n");
			return 1;
		}
		if (sizeof(mixed_opt.reserved) != 3u * sizeof(dxil_spv_bool))
		{
			fprintf(stderr, "FAIL: unexpected mixed_float_dot_product reserved array size\n");
			return 1;
		}
		if (mixed_opt.fp16_fp16_fp16 != DXIL_SPV_TRUE || mixed_opt.fp16_fp16_fp32 != DXIL_SPV_TRUE)
		{
			fprintf(stderr, "FAIL: unexpected mixed_float_dot_product field values\n");
			return 1;
		}
	}

	printf("PASS: sm610_c_api_test (10 checks, 0 failures)\n");
	return 0;
}
