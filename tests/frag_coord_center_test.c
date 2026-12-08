/* Copyright (c) 2026 the amdgpu-wddm fork of dxil-spirv
 * SPDX-License-Identifier: MIT
 *
 * Host test for BD-432: SV_Position pixel-center decision under sample-frequency execution
 * and DXBC interpolation flag decoding.
 */
#include "dxil_frag_coord_center.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int g_checks = 0;
static int g_fails = 0;
static bool g_neg = false;

static void check_bool(const char *label, bool got, bool expect)
{
	bool want = g_neg ? !expect : expect;
	++g_checks;
	if (got != want)
	{
		++g_fails;
		printf("FAIL %s: got %d, expected %d\n", label, (int)got, (int)want);
	}
	else
	{
		printf("PASS %s\n", label);
	}
}

static void check_u8(const char *label, uint8_t got, uint8_t expect)
{
	bool ok = (got == expect);
	if (g_neg)
		ok = !ok;
	++g_checks;
	if (!ok)
	{
		++g_fails;
		printf("FAIL %s: got %u, expected %u\n", label, (unsigned)got, (unsigned)expect);
	}
	else
	{
		printf("PASS %s\n", label);
	}
}

int main(int argc, char **argv)
{
	for (int i = 1; i < argc; ++i)
	{
		if (strcmp(argv[i], "--negative-control") == 0)
			g_neg = true;
	}

	/* 1. DXBC interpolation bitflag decoding */
	check_u8("dxbc_none", dxil_spv_convert_dxbc_interp_flags(0), DXIL_SPV_INTERP_UNDEFINED);
	check_u8("dxbc_flat", dxil_spv_convert_dxbc_interp_flags(DXIL_SPV_DXBC_INTERP_FLAT), DXIL_SPV_INTERP_CONSTANT);
	check_u8("dxbc_centroid", dxil_spv_convert_dxbc_interp_flags(DXIL_SPV_DXBC_INTERP_CENTROID),
	         DXIL_SPV_INTERP_LINEAR_CENTROID);
	check_u8("dxbc_sample", dxil_spv_convert_dxbc_interp_flags(DXIL_SPV_DXBC_INTERP_SAMPLE),
	         DXIL_SPV_INTERP_LINEAR_SAMPLE);
	check_u8("dxbc_nopersp", dxil_spv_convert_dxbc_interp_flags(DXIL_SPV_DXBC_INTERP_NOPERSPECTIVE),
	         DXIL_SPV_INTERP_LINEAR_NOPERSPECTIVE);
	check_u8("dxbc_nopersp_centroid",
	         dxil_spv_convert_dxbc_interp_flags(DXIL_SPV_DXBC_INTERP_NOPERSPECTIVE | DXIL_SPV_DXBC_INTERP_CENTROID),
	         DXIL_SPV_INTERP_LINEAR_NOPERSPECTIVE_CENTROID);
	check_u8("dxbc_nopersp_sample",
	         dxil_spv_convert_dxbc_interp_flags(DXIL_SPV_DXBC_INTERP_NOPERSPECTIVE | DXIL_SPV_DXBC_INTERP_SAMPLE),
	         DXIL_SPV_INTERP_LINEAR_NOPERSPECTIVE_SAMPLE);

	/* 2. Exhaustive matrix of frag_coord_needs_pixel_center */
	for (int per_sample = 0; per_sample < 2; ++per_sample)
	{
		for (uint8_t mode = 0; mode <= DXIL_SPV_INTERP_INVALID; ++mode)
		{
			for (uint32_t col = 0; col < 4; ++col)
			{
				for (int spv_sem = 0; spv_sem < 2; ++spv_sem)
				{
					bool is_center_mode = (mode == DXIL_SPV_INTERP_UNDEFINED ||
					                       mode == DXIL_SPV_INTERP_LINEAR ||
					                       mode == DXIL_SPV_INTERP_LINEAR_NOPERSPECTIVE);
					bool expect = (!spv_sem) && (per_sample != 0) && (col < 2) && is_center_mode;
					char label[128];
					snprintf(label, sizeof(label), "frag_coord per_sample=%d mode=%u col=%u spv_sem=%d",
					         per_sample, (unsigned)mode, (unsigned)col, spv_sem);
					check_bool(label,
					           dxil_spv_frag_coord_needs_pixel_center(per_sample != 0, mode, col, spv_sem != 0),
					           expect);
				}
			}
		}
	}

	/* 3. End-to-end HLK WGF11PixelShader UAVWrite combination */
	uint8_t hlk_mode = dxil_spv_convert_dxbc_interp_flags(DXIL_SPV_DXBC_INTERP_NOPERSPECTIVE);
	check_bool("hlk_uavwrite_pos_x", dxil_spv_frag_coord_needs_pixel_center(true, hlk_mode, 0, false), true);
	check_bool("hlk_uavwrite_pos_y", dxil_spv_frag_coord_needs_pixel_center(true, hlk_mode, 1, false), true);
	check_bool("hlk_uavwrite_pos_z", dxil_spv_frag_coord_needs_pixel_center(true, hlk_mode, 2, false), false);
	check_bool("hlk_uavwrite_pos_w", dxil_spv_frag_coord_needs_pixel_center(true, hlk_mode, 3, false), false);

	/* Explicit sample SV_Position in DXBC (eNoPerspective | eSample) must NOT be snapped */
	uint8_t sample_pos_mode = dxil_spv_convert_dxbc_interp_flags(
	    DXIL_SPV_DXBC_INTERP_NOPERSPECTIVE | DXIL_SPV_DXBC_INTERP_SAMPLE);
	check_bool("dxbc_sample_pos_x", dxil_spv_frag_coord_needs_pixel_center(true, sample_pos_mode, 0, false), false);
	check_bool("dxbc_sample_pos_y", dxil_spv_frag_coord_needs_pixel_center(true, sample_pos_mode, 1, false), false);

	if (g_fails)
	{
		printf("FAILED: %d of %d checks failed\n", g_fails, g_checks);
		return 1;
	}
	printf("PASSED: %d of %d checks passed\n", g_checks, g_checks);
	return 0;
}
