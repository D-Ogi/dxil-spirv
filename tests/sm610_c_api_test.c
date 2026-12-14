/* Copyright (c) 2026 the amdgpu-wddm fork of dxil-spirv
 * SPDX-License-Identifier: MIT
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

	printf("PASS: sm610_c_api_test (4 checks, 0 failures)\n");
	return 0;
}
