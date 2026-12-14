/* Copyright (c) 2026 the amdgpu-wddm fork of dxil-spirv
 * SPDX-License-Identifier: MIT
 *
 * Host regression tests for view instancing:
 * 1. HS/DS patch constant non-tessellation-factor system values are demoted to User
 *    (no invalid BuiltInLayer / BuiltInViewportIndex / BuiltInPosition on patch variables).
 * 2. Mesh shader signed-int SV_RenderTargetArrayIndex / SV_ViewportArrayIndex stores
 *    apply fixup_store_type_io() after view-instancing offset + clamp (no OpStore type mismatch).
 */
#define _CRT_SECURE_NO_WARNINGS
#define DXIL_SPV_ENABLE_EXPERIMENTAL_MULTIVIEW
#include "dxil_spirv_c.h"
#include "spirv.hpp"
#include "view_instancing_patch_mesh_fixture.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <unordered_map>
#include <unordered_set>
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
	snprintf(path, sizeof(path), "view_inst_patch_mesh_%02d_%s.spv", ++g_spv_counter, tag);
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

struct SpirvIoScan
{
	unsigned patch_builtin_layer = 0;
	unsigned patch_builtin_viewport = 0;
	unsigned patch_builtin_position = 0;
	unsigned patch_builtin_tess_outer = 0;
	unsigned patch_builtin_tess_inner = 0;
	unsigned patch_location_vars = 0;

	unsigned output_builtin_layer = 0;
	unsigned output_builtin_viewport = 0;
	unsigned output_builtin_position = 0;
	unsigned output_builtin_cull_prim = 0;
	unsigned per_primitive_vars = 0;
};

static SpirvIoScan scan_spirv_io(const void *data, size_t size)
{
	SpirvIoScan s = {};
	if (!data || size < 20 || (size % 4) != 0)
		return s;

	const uint32_t *w = static_cast<const uint32_t *>(data);
	size_t n = size / 4;

	std::unordered_map<uint32_t, uint32_t> var_storage;
	std::unordered_map<uint32_t, uint32_t> var_builtin;
	std::unordered_set<uint32_t> var_has_location;
	std::unordered_set<uint32_t> var_is_patch;
	std::unordered_set<uint32_t> var_is_per_primitive;

	size_t i = 5;
	while (i < n)
	{
		uint32_t wc = w[i] >> 16;
		uint32_t op = w[i] & 0xffffu;
		if (wc == 0 || i + wc > n)
			break;

		if (op == spv::OpVariable && wc >= 4)
		{
			uint32_t id = w[i + 2];
			uint32_t sc = w[i + 3];
			var_storage[id] = sc;
		}
		else if (op == spv::OpDecorate && wc >= 3)
		{
			uint32_t target = w[i + 1];
			uint32_t dec = w[i + 2];
			if (dec == spv::DecorationBuiltIn && wc >= 4)
				var_builtin[target] = w[i + 3];
			else if (dec == spv::DecorationLocation)
				var_has_location.insert(target);
			else if (dec == spv::DecorationPatch)
				var_is_patch.insert(target);
			else if (dec == spv::DecorationPerPrimitiveEXT)
				var_is_per_primitive.insert(target);
		}

		i += wc;
	}

	for (const auto &kv : var_storage)
	{
		uint32_t id = kv.first;
		uint32_t sc = kv.second;
		bool is_patch = var_is_patch.count(id) != 0;
		bool is_per_prim = var_is_per_primitive.count(id) != 0;
		bool has_loc = var_has_location.count(id) != 0;
		auto bi_it = var_builtin.find(id);

		if (is_per_prim)
			s.per_primitive_vars++;

		if (is_patch)
		{
			if (has_loc)
				s.patch_location_vars++;
			if (bi_it != var_builtin.end())
			{
				if (bi_it->second == spv::BuiltInLayer)
					s.patch_builtin_layer++;
				else if (bi_it->second == spv::BuiltInViewportIndex)
					s.patch_builtin_viewport++;
				else if (bi_it->second == spv::BuiltInPosition)
					s.patch_builtin_position++;
				else if (bi_it->second == spv::BuiltInTessLevelOuter)
					s.patch_builtin_tess_outer++;
				else if (bi_it->second == spv::BuiltInTessLevelInner)
					s.patch_builtin_tess_inner++;
			}
		}

		if (sc == spv::StorageClassOutput && bi_it != var_builtin.end())
		{
			if (bi_it->second == spv::BuiltInLayer)
				s.output_builtin_layer++;
			else if (bi_it->second == spv::BuiltInViewportIndex)
				s.output_builtin_viewport++;
			else if (bi_it->second == spv::BuiltInPosition)
				s.output_builtin_position++;
			else if (bi_it->second == spv::BuiltInCullPrimitiveEXT)
				s.output_builtin_cull_prim++;
		}
	}

	return s;
}

static bool compile_shader(const char *tag, const uint8_t *dxil, size_t dxil_size,
                           bool enable_view_instancing, bool last_pre_raster,
                           SpirvIoScan &out_scan)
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

	if (enable_view_instancing)
	{
		dxil_spv_option_view_instancing vi = { { DXIL_SPV_OPTION_VIEW_INSTANCING } };
		vi.enabled = DXIL_SPV_TRUE;
		vi.last_pre_rasterization_stage = last_pre_raster ? DXIL_SPV_TRUE : DXIL_SPV_FALSE;
		vi.view_index_to_view_instance_spec_id = 0;
		vi.view_instance_to_viewport_spec_id = 1;
		dxil_spv_converter_add_option(conv, &vi.base);

		dxil_spv_option_view_instancing_draw_loop dl = { { DXIL_SPV_OPTION_VIEW_INSTANCING_DRAW_LOOP } };
		dl.base_spec_id = 10;
		dxil_spv_converter_add_option(conv, &dl.base);
	}

	bool ok = (dxil_spv_converter_run(conv) == DXIL_SPV_SUCCESS);
	if (ok)
	{
		dxil_spv_compiled_spirv spv = {};
		ok = (dxil_spv_converter_get_compiled_spirv(conv, &spv) == DXIL_SPV_SUCCESS) &&
		     validate_spirv(tag, spv.data, spv.size);
		if (ok)
			out_scan = scan_spirv_io(spv.data, spv.size);
	}

	dxil_spv_converter_free(conv);
	dxil_spv_parsed_blob_free(blob);
	return ok;
}

static void run_tests()
{
	dxil_spv_begin_thread_allocator_context();

	/* 1. HS patch constants with SV_RenderTargetArrayIndex / SV_ViewportArrayIndex / SV_Position
	 *    (no view instancing): demote non-tess-factor SVs to User Locations. */
	{
		SpirvIoScan s = {};
		check("hs_patch_sv_plain_compile_and_val",
		      compile_shader("hs_patch_plain", hs_patch_sv_dxil, sizeof(hs_patch_sv_dxil), false, false, s));
		check("hs_patch_sv_plain_keeps_tess_factors",
		      s.patch_builtin_tess_outer == 1 && s.patch_builtin_tess_inner == 1);
		check("hs_patch_sv_plain_no_invalid_builtins",
		      s.patch_builtin_layer == 0 && s.patch_builtin_viewport == 0 && s.patch_builtin_position == 0);
		check("hs_patch_sv_plain_demoted_to_locations", s.patch_location_vars == 3);
	}

	/* 2. HS patch constants under View Instancing (non-last pre-raster stage). */
	{
		SpirvIoScan s = {};
		check("hs_patch_sv_vi_compile_and_val",
		      compile_shader("hs_patch_vi", hs_patch_sv_dxil, sizeof(hs_patch_sv_dxil), true, false, s));
		check("hs_patch_sv_vi_keeps_tess_factors",
		      s.patch_builtin_tess_outer == 1 && s.patch_builtin_tess_inner == 1);
		check("hs_patch_sv_vi_no_invalid_builtins",
		      s.patch_builtin_layer == 0 && s.patch_builtin_viewport == 0 && s.patch_builtin_position == 0);
		check("hs_patch_sv_vi_demoted_to_locations", s.patch_location_vars == 3);
	}

	/* 3. DS patch constant inputs (plain): patch inputs demoted, DS outputs keep BuiltIns. */
	{
		SpirvIoScan s = {};
		check("ds_patch_sv_plain_compile_and_val",
		      compile_shader("ds_patch_plain", ds_patch_sv_dxil, sizeof(ds_patch_sv_dxil), false, true, s));
		check("ds_patch_sv_plain_keeps_tess_factors",
		      s.patch_builtin_tess_outer == 1 && s.patch_builtin_tess_inner == 1);
		check("ds_patch_sv_plain_no_invalid_patch_builtins",
		      s.patch_builtin_layer == 0 && s.patch_builtin_viewport == 0 && s.patch_builtin_position == 0);
		check("ds_patch_sv_plain_demoted_to_locations", s.patch_location_vars == 3);
		check("ds_patch_sv_plain_outputs_keep_builtins",
		      s.output_builtin_layer == 1 && s.output_builtin_viewport == 1 && s.output_builtin_position == 1);
	}

	/* 4. DS patch constant inputs under View Instancing (last pre-raster stage). */
	{
		SpirvIoScan s = {};
		check("ds_patch_sv_vi_compile_and_val",
		      compile_shader("ds_patch_vi", ds_patch_sv_dxil, sizeof(ds_patch_sv_dxil), true, true, s));
		check("ds_patch_sv_vi_keeps_tess_factors",
		      s.patch_builtin_tess_outer == 1 && s.patch_builtin_tess_inner == 1);
		check("ds_patch_sv_vi_no_invalid_patch_builtins",
		      s.patch_builtin_layer == 0 && s.patch_builtin_viewport == 0 && s.patch_builtin_position == 0);
		check("ds_patch_sv_vi_demoted_to_locations", s.patch_location_vars == 3);
		check("ds_patch_sv_vi_outputs_keep_builtins",
		      s.output_builtin_layer == 1 && s.output_builtin_viewport == 1 && s.output_builtin_position == 1);
	}

	/* 5. Mesh shader with signed int SV_RenderTargetArrayIndex / SV_ViewportArrayIndex (plain). */
	{
		SpirvIoScan s = {};
		check("ms_signed_rt_vp_plain_compile_and_val",
		      compile_shader("ms_signed_plain", ms_signed_rt_vp_dxil, sizeof(ms_signed_rt_vp_dxil), false, true, s));
		check("ms_signed_rt_vp_plain_builtins",
		      s.output_builtin_layer == 1 && s.output_builtin_viewport == 1 && s.output_builtin_cull_prim == 1);
	}

	/* 6. Mesh shader with signed int SV_RenderTargetArrayIndex / SV_ViewportArrayIndex under View Instancing. */
	{
		SpirvIoScan s = {};
		check("ms_signed_rt_vp_vi_compile_and_val",
		      compile_shader("ms_signed_vi", ms_signed_rt_vp_dxil, sizeof(ms_signed_rt_vp_dxil), true, true, s));
		check("ms_signed_rt_vp_vi_builtins",
		      s.output_builtin_layer == 1 && s.output_builtin_viewport == 1 && s.output_builtin_cull_prim == 1);
		check("ms_signed_rt_vp_vi_per_primitive", s.per_primitive_vars == 3);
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
