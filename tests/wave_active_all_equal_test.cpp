/* Copyright (c) 2026 the amdgpu-wddm fork of dxil-spirv
// Copyright (c) 2026 D-Ogi
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * Host unit tests for BD-499: WaveActiveAllEqual helper-lane masking and
 * [WaveOpsIncludeHelperLanes] RequireFullQuadsKHR execution mode.
 */
#define _CRT_SECURE_NO_WARNINGS
#include "dxil_spirv_c.h"
#include "spirv.hpp"
#include "wave_active_all_equal_fixture.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#ifdef _WIN32
#include <process.h>
#endif

static int g_checks = 0;
static int g_fails = 0;
static const char *g_spirv_val = nullptr;
static int g_spv_counter = 0;

static void check(const char *label, bool cond)
{
	++g_checks;
	if (!cond)
	{
		++g_fails;
		fprintf(stderr, "FAIL: %s\n", label);
	}
	else
	{
		printf("PASS: %s\n", label);
	}
}

static bool validate_spirv(const char *tag, const void *data, size_t size)
{
	if (!data || size < 20 || (size % 4) != 0)
		return false;

	const uint32_t *words = static_cast<const uint32_t *>(data);
	if (words[0] != spv::MagicNumber)
		return false;

	if (!g_spirv_val || !g_spirv_val[0])
		return true;

	char path[512];
	snprintf(path, sizeof(path), "wave_all_equal_%02d_%s.spv", ++g_spv_counter, tag);
	FILE *f = fopen(path, "wb");
	if (!f)
		return false;
	bool wrote = fwrite(data, 1, size, f) == size;
	fclose(f);
	if (!wrote)
		return false;

	int rc = -1;
#ifdef _WIN32
	const char *argv_val[] = { g_spirv_val, "--target-env", "vulkan1.3", path, nullptr };
	rc = (int)_spawnv(_P_WAIT, g_spirv_val, argv_val);
#else
	std::string cmd = std::string("\"") + g_spirv_val + "\" --target-env vulkan1.3 \"" + path + "\"";
	rc = system(cmd.c_str());
#endif
	remove(path);
	if (rc != 0)
	{
		fprintf(stderr, "  spirv-val failed (rc=%d) for %s\n", rc, tag);
		return false;
	}
	return true;
}

struct SpirvScan
{
	unsigned op_undef = 0;
	unsigned op_is_helper = 0;
	unsigned op_all_equal = 0;
	unsigned op_ballot = 0;
	unsigned op_ballot_find_lsb = 0;
	unsigned op_any = 0;
	unsigned op_all = 0;
	unsigned op_select = 0;
	unsigned op_shuffle = 0;
	unsigned op_iequal = 0;
	unsigned op_ford_equal = 0;
	unsigned op_logical_equal = 0;
	unsigned op_logical_or = 0;
	bool has_cap_quad_control = false;
	bool has_cap_shuffle = false;
	bool has_mode_require_full_quads = false;
	bool has_mode_quad_derivatives = false;
	bool has_mode_maximally_reconverges = false;
};

static SpirvScan scan_spirv(const void *data, size_t size)
{
	SpirvScan s = {};
	if (!data || size < 20 || (size % 4) != 0)
		return s;

	const uint32_t *w = static_cast<const uint32_t *>(data);
	size_t n = size / 4;
	size_t i = 5;
	while (i < n)
	{
		uint32_t wc = w[i] >> 16;
		uint32_t op = w[i] & 0xffffu;
		if (wc == 0 || i + wc > n)
			break;

		switch (op)
		{
		case spv::OpUndef: s.op_undef++; break;
		case spv::OpIsHelperInvocationEXT: s.op_is_helper++; break;
		case spv::OpGroupNonUniformAllEqual: s.op_all_equal++; break;
		case spv::OpGroupNonUniformBallot: s.op_ballot++; break;
		case spv::OpGroupNonUniformBallotFindLSB: s.op_ballot_find_lsb++; break;
		case spv::OpGroupNonUniformAny: s.op_any++; break;
		case spv::OpGroupNonUniformAll: s.op_all++; break;
		case spv::OpSelect: s.op_select++; break;
		case spv::OpGroupNonUniformShuffle: s.op_shuffle++; break;
		case spv::OpIEqual: s.op_iequal++; break;
		case spv::OpFOrdEqual: s.op_ford_equal++; break;
		case spv::OpLogicalEqual: s.op_logical_equal++; break;
		case spv::OpLogicalOr: s.op_logical_or++; break;
		case spv::OpCapability:
			if (wc >= 2)
			{
				if (w[i + 1] == spv::CapabilityQuadControlKHR)
					s.has_cap_quad_control = true;
				else if (w[i + 1] == spv::CapabilityGroupNonUniformShuffle)
					s.has_cap_shuffle = true;
			}
			break;
		case spv::OpExecutionMode:
			if (wc >= 3)
			{
				if (w[i + 2] == spv::ExecutionModeRequireFullQuadsKHR)
					s.has_mode_require_full_quads = true;
				else if (w[i + 2] == spv::ExecutionModeQuadDerivativesKHR)
					s.has_mode_quad_derivatives = true;
				else if (w[i + 2] == spv::ExecutionModeMaximallyReconvergesKHR)
					s.has_mode_maximally_reconverges = true;
			}
			break;
		default:
			break;
		}
		i += wc;
	}
	return s;
}

static bool compile_shader(const char *tag, const uint8_t *dxil, size_t dxil_size,
                           bool supports_quad_control, bool supports_maximal_reconvergence,
                           SpirvScan &out_scan)
{
	dxil_spv_parsed_blob blob = nullptr;
	if (dxil_spv_parse_dxil_blob(dxil, dxil_size, &blob) != DXIL_SPV_SUCCESS)
		return false;

	dxil_spv_converter conv = nullptr;
	if (dxil_spv_create_converter(blob, &conv) != DXIL_SPV_SUCCESS)
	{
		dxil_spv_parsed_blob_free(blob);
		return false;
	}

	/* Enable 16-bit/64-bit scalar types, demote-to-helper, and Vulkan 1.3 / SPIR-V 1.6 features. */
	dxil_spv_option_shader_demote_to_helper demote = { { DXIL_SPV_OPTION_SHADER_DEMOTE_TO_HELPER }, DXIL_SPV_TRUE };
	dxil_spv_converter_add_option(conv, &demote.base);

	dxil_spv_option_quad_control_reconvergence qcr = { { DXIL_SPV_OPTION_QUAD_CONTROL_RECONVERGENCE } };
	qcr.supports_quad_control = supports_quad_control ? DXIL_SPV_TRUE : DXIL_SPV_FALSE;
	qcr.supports_maximal_reconvergence = supports_maximal_reconvergence ? DXIL_SPV_TRUE : DXIL_SPV_FALSE;
	qcr.force_maximal_reconvergence = DXIL_SPV_FALSE;
	dxil_spv_converter_add_option(conv, &qcr.base);

	bool ok = (dxil_spv_converter_run(conv) == DXIL_SPV_SUCCESS);
	if (ok)
	{
		dxil_spv_compiled_spirv spv = {};
		ok = (dxil_spv_converter_get_compiled_spirv(conv, &spv) == DXIL_SPV_SUCCESS) &&
		     validate_spirv(tag, spv.data, spv.size);
		if (ok)
			out_scan = scan_spirv(spv.data, spv.size);
	}

	dxil_spv_converter_free(conv);
	dxil_spv_parsed_blob_free(blob);
	return ok;
}

static void run_tests()
{
	dxil_spv_begin_thread_allocator_context();

	/* 1. PS 6.6 without [WaveOpsIncludeHelperLanes]:
	 *    int, float, bool, int16, float16, int64, double + quad ops + post-discard WaveActiveAllEqual. */
	{
		SpirvScan s = {};
		check("ps66_masked_compile_and_val",
		      compile_shader("ps66_masked", dxil_wave_ps_masked, sizeof(dxil_wave_ps_masked), true, true, s));
		check("ps66_masked_zero_unmasked_all_equal", s.op_all_equal == 0);
		check("ps66_masked_zero_undef", s.op_undef == 0);
		check("ps66_masked_has_is_helper", s.op_is_helper > 0);
		check("ps66_masked_has_ballot_find_lsb", s.op_ballot > 0 && s.op_ballot_find_lsb > 0);
		check("ps66_masked_has_any_select_shuffle", s.op_any > 0 && s.op_select > 0 && s.op_shuffle > 0 && s.has_cap_shuffle);
		check("ps66_masked_has_all_3_cmp_ops", s.op_iequal > 0 && s.op_ford_equal > 0 && s.op_logical_equal > 0);
		check("ps66_masked_has_logical_or_and_all", s.op_logical_or > 0 && s.op_all > 0);
		check("ps66_masked_no_require_full_quads", !s.has_mode_require_full_quads);
	}

	/* 2. PS 6.7 with [WaveOpsIncludeHelperLanes] and quad control supported:
	 *    must emit unmasked OpGroupNonUniformAllEqual + RequireFullQuadsKHR + MaximallyReconvergesKHR. */
	{
		SpirvScan s = {};
		check("ps67_include_qc_compile_and_val",
		      compile_shader("ps67_include_qc", dxil_wave_ps_include, sizeof(dxil_wave_ps_include), true, true, s));
		check("ps67_include_qc_unmasked_all_equal", s.op_all_equal == 3 && s.op_shuffle == 0 && s.op_ballot_find_lsb == 0);
		check("ps67_include_qc_require_full_quads", s.has_cap_quad_control && s.has_mode_require_full_quads);
		check("ps67_include_qc_no_quad_derivatives", !s.has_mode_quad_derivatives);
		check("ps67_include_qc_maximally_reconverges", s.has_mode_maximally_reconverges);
	}

	/* 3. PS 6.7 with [WaveOpsIncludeHelperLanes] when quad control is NOT supported:
	 *    still unmasked, must NOT emit RequireFullQuadsKHR / QuadControlKHR. */
	{
		SpirvScan s = {};
		check("ps67_include_noqc_compile_and_val",
		      compile_shader("ps67_include_noqc", dxil_wave_ps_include, sizeof(dxil_wave_ps_include), false, true, s));
		check("ps67_include_noqc_unmasked_all_equal", s.op_all_equal == 3 && s.op_shuffle == 0);
		check("ps67_include_noqc_no_quad_control", !s.has_cap_quad_control && !s.has_mode_require_full_quads);
	}

	/* 4. CS 6.6 with WaveActiveAllEqual: unaffected (plain OpGroupNonUniformAllEqual). */
	{
		SpirvScan s = {};
		check("cs66_wave_compile_and_val",
		      compile_shader("cs66_wave", dxil_wave_cs, sizeof(dxil_wave_cs), true, true, s));
		check("cs66_wave_unmasked", s.op_all_equal == 3 && s.op_is_helper == 0 && s.op_shuffle == 0);
		check("cs66_wave_no_full_quads", !s.has_mode_require_full_quads);
	}

	/* 5. VS 6.6 with WaveActiveAllEqual: unaffected (plain OpGroupNonUniformAllEqual). */
	{
		SpirvScan s = {};
		check("vs66_wave_compile_and_val",
		      compile_shader("vs66_wave", dxil_wave_vs, sizeof(dxil_wave_vs), true, true, s));
		check("vs66_wave_unmasked", s.op_all_equal == 1 && s.op_is_helper == 0 && s.op_shuffle == 0);
		check("vs66_wave_no_full_quads", !s.has_mode_require_full_quads);
	}

	dxil_spv_end_thread_allocator_context();
}

int main(int argc, char **argv)
{
	g_spirv_val = getenv("DXIL_SPV_SPIRV_VAL");
	for (int i = 1; i < argc; i++)
	{
		if (strcmp(argv[i], "--spirv-val") == 0 && i + 1 < argc)
			g_spirv_val = argv[++i];
	}

	run_tests();

	printf("Total checks: %d, failures: %d%s\n", g_checks, g_fails,
	       (g_spirv_val && g_spirv_val[0]) ? " (with spirv-val)" : " (no spirv-val)");
	return g_fails == 0 ? 0 : 1;
}
