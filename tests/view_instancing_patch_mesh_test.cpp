/* Copyright (c) 2026 the amdgpu-wddm fork of dxil-spirv
// Copyright (c) 2026 D-Ogi
 * SPDX-License-Identifier: LGPL-2.1-or-later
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
#include "dxil_converter.hpp"
#include "dxil_parser.hpp"
#include "llvm_bitcode_parser.hpp"
#include "spirv_module.hpp"
#include "bc/metadata.hpp"
#include "bc/value.hpp"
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

	bool has_patch_location = false;
	uint32_t min_patch_location = ~0u;
	uint32_t max_patch_location = 0;
	bool has_per_primitive_location = false;
	uint32_t min_per_primitive_location = ~0u;
	uint32_t max_per_primitive_location = 0;
	bool has_invalid_component = false;
	unsigned patch_location_offset = ~0u;
	std::unordered_set<uint32_t> patch_locations;
	std::unordered_set<uint32_t> vertex_locations;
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
	std::unordered_map<uint32_t, uint32_t> var_location;
	std::unordered_map<uint32_t, uint32_t> var_component;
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
			else if (dec == spv::DecorationLocation && wc >= 4)
				var_location[target] = w[i + 3];
			else if (dec == spv::DecorationComponent && wc >= 4)
				var_component[target] = w[i + 3];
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
		auto loc_it = var_location.find(id);
		auto comp_it = var_component.find(id);
		bool has_loc = loc_it != var_location.end();
		auto bi_it = var_builtin.find(id);

		if (comp_it != var_component.end() && comp_it->second > 3)
			s.has_invalid_component = true;

		if (is_per_prim)
		{
			s.per_primitive_vars++;
			if (has_loc)
			{
				uint32_t loc = loc_it->second;
				s.has_per_primitive_location = true;
				if (loc < s.min_per_primitive_location)
					s.min_per_primitive_location = loc;
				if (loc > s.max_per_primitive_location)
					s.max_per_primitive_location = loc;
			}
		}

		if (is_patch)
		{
			if (has_loc)
			{
				uint32_t loc = loc_it->second;
				s.patch_location_vars++;
				s.has_patch_location = true;
				if (loc < s.min_patch_location)
					s.min_patch_location = loc;
				if (loc > s.max_patch_location)
					s.max_patch_location = loc;
				s.patch_locations.insert(loc);
			}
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
		else if (!is_per_prim && has_loc &&
		         (sc == spv::StorageClassOutput || sc == spv::StorageClassInput))
		{
			s.vertex_locations.insert(loc_it->second);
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

static bool compile_shader_ex(const char *tag, const uint8_t *blob_bytes, size_t blob_size,
                              bool is_dxbc, bool enable_view_instancing, bool last_pre_raster,
                              SpirvIoScan &out_scan)
{
	(void)is_dxbc;
	dxil_spv_parsed_blob blob = nullptr;
	if (dxil_spv_parse_dxil_blob(blob_bytes, blob_size, &blob) != DXIL_SPV_SUCCESS)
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
		unsigned offset = ~0u;
		ok = (dxil_spv_converter_get_compiled_spirv(conv, &spv) == DXIL_SPV_SUCCESS) &&
		     validate_spirv(tag, spv.data, spv.size);
		if (ok)
		{
			out_scan = scan_spirv_io(spv.data, spv.size);
			if (dxil_spv_converter_get_patch_location_offset(conv, &offset) == DXIL_SPV_SUCCESS)
				out_scan.patch_location_offset = offset;
		}
	}

	dxil_spv_converter_free(conv);
	dxil_spv_parsed_blob_free(blob);
	return ok;
}

static bool compile_shader(const char *tag, const uint8_t *dxil, size_t dxil_size,
                           bool enable_view_instancing, bool last_pre_raster,
                           SpirvIoScan &out_scan)
{
	return compile_shader_ex(tag, dxil, dxil_size, false, enable_view_instancing, last_pre_raster, out_scan);
}

static bool test_unassigned_patch_start_row_guard(SpirvIoScan &out_scan)
{
	dxil_spv::DXILContainerParser container;
	if (!container.parse_container(hs_patch_sv_dxil, sizeof(hs_patch_sv_dxil), false))
		return false;

	dxil_spv::LLVMBCParser bc_parser;
	if (!bc_parser.parse(container.get_blob().data(), container.get_blob().size()))
		return false;

	auto &mod = bc_parser.get_module();
	auto *entry_points = mod.getNamedMetadata("dx.entryPoints");
	if (!entry_points || entry_points->getNumOperands() == 0)
		return false;
	auto *ep = entry_points->getOperand(0);
	if (ep->getOperand(2).get_metadata_kind() != LLVMBC::MetadataKind::Node)
		return false;
	auto *sig = static_cast<LLVMBC::MDNode *>(&ep->getOperand(2));
	if (sig->getOperand(2).get_metadata_kind() != LLVMBC::MetadataKind::Node)
		return false;
	auto *patch_node = static_cast<LLVMBC::MDNode *>(&sig->getOperand(2));

	/* Replace start_row and start_col on SV_RenderTargetArrayIndex with ~0u using
	 * fresh ConstantAsMetadata objects (never mutating shared constant metadata). */
	dxil_spv::Vector<LLVMBC::ConstantAsMetadata> fresh_meta;
	fresh_meta.reserve(2);
	bool mutated = false;
	for (unsigned i = 0; i < patch_node->getNumOperands(); i++)
	{
		if (patch_node->getOperand(i).get_metadata_kind() != LLVMBC::MetadataKind::Node)
			continue;
		auto *patch = static_cast<LLVMBC::MDNode *>(&patch_node->getOperand(i));
		if (patch->getOperand(1).get_metadata_kind() != LLVMBC::MetadataKind::String)
			continue;
		auto *name_md = static_cast<LLVMBC::MDString *>(&patch->getOperand(1));
		if (name_md->getString() == "SV_RenderTargetArrayIndex")
		{
			auto *sr_md = static_cast<LLVMBC::ConstantAsMetadata *>(&patch->getOperand(8));
			auto *sc_md = static_cast<LLVMBC::ConstantAsMetadata *>(&patch->getOperand(9));
			fresh_meta.emplace_back(sr_md->getParent(),
			                        LLVMBC::ConstantInt::get(sr_md->getValue()->getType(), ~0u));
			fresh_meta.emplace_back(sc_md->getParent(),
			                        LLVMBC::ConstantInt::get(sc_md->getValue()->getType(), ~0u));
			dxil_spv::Vector<LLVMBC::MDOperand *> new_ops;
			new_ops.reserve(patch->getNumOperands());
			for (unsigned j = 0; j < patch->getNumOperands(); j++)
			{
				if (j == 8)
					new_ops.push_back(&fresh_meta[0]);
				else if (j == 9)
					new_ops.push_back(&fresh_meta[1]);
				else
					new_ops.push_back(&patch->getOperand(j));
			}
			*patch = LLVMBC::MDNode(patch->getParent(), std::move(new_ops));
			mutated = true;
			break;
		}
	}
	if (!mutated)
		return false;

	dxil_spv::SPIRVModule spv_module;
	dxil_spv::Converter conv(bc_parser, nullptr, spv_module);
	auto converted = conv.convert_entry_point();
	if (!converted.entry.entry)
		return false;

	{
		dxil_spv::CFGStructurizer structurizer(converted.entry.entry, *converted.node_pool, spv_module);
		spv_module.set_entry_build_point(converted.entry.func);
		if (converted.entry.is_structured)
			structurizer.run_trivial();
		else
			structurizer.run_structurizer();
		spv_module.emit_entry_point_function_body(structurizer);
	}
	for (auto &leaf : converted.leaf_functions)
	{
		dxil_spv::CFGStructurizer structurizer(leaf.entry, *converted.node_pool, spv_module);
		spv_module.set_entry_build_point(leaf.func);
		if (leaf.is_structured)
			structurizer.run_trivial();
		else
			structurizer.run_structurizer();
		spv_module.emit_leaf_function_body(leaf.func, structurizer);
	}

	dxil_spv::Vector<uint32_t> spirv;
	if (!spv_module.finalize_spirv(spirv))
		return false;

	if (!validate_spirv("hs_unassigned_start_row", spirv.data(), spirv.size() * sizeof(uint32_t)))
		return false;

	out_scan = scan_spirv_io(spirv.data(), spirv.size() * sizeof(uint32_t));
	out_scan.patch_location_offset = conv.get_patch_location_offset();
	return true;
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

	/* 7. High-register HS+DS pair (32 control-point rows Location 0..31 + patch constants &
	 *    demoted SVs starting at DecorationPatch Location 0) under View Instancing:
	 *    DecorationPatch must stay in its own per-patch namespace (< 30, overlapping CP Location 0)
	 *    and pass spirv-val. */
	{
		SpirvIoScan hs_s = {}, ds_s = {};
		check("hs_high_reg_vi_compile_and_val",
		      compile_shader("hs_high_reg_vi", hs_high_reg_dxil, sizeof(hs_high_reg_dxil), true, false, hs_s));
		check("hs_high_reg_vi_patch_offset_zero", hs_s.patch_location_offset == 0);
		check("hs_high_reg_vi_patch_locs_under_30",
		      hs_s.has_patch_location && hs_s.min_patch_location == 0 && hs_s.max_patch_location < 30);
		check("hs_high_reg_vi_overlaps_cp_loc0",
		      hs_s.vertex_locations.count(0) == 1 && hs_s.patch_locations.count(0) == 1);
		check("hs_high_reg_vi_no_invalid_builtins",
		      hs_s.patch_builtin_layer == 0 && hs_s.patch_builtin_viewport == 0 && hs_s.patch_builtin_position == 0);

		check("ds_high_reg_vi_compile_and_val",
		      compile_shader("ds_high_reg_vi", ds_high_reg_dxil, sizeof(ds_high_reg_dxil), true, true, ds_s));
		check("ds_high_reg_vi_patch_offset_zero", ds_s.patch_location_offset == 0);
		check("ds_high_reg_vi_patch_locs_under_30",
		      ds_s.has_patch_location && ds_s.min_patch_location == 0 && ds_s.max_patch_location < 30);
		check("ds_high_reg_vi_matches_hs_patch_locs", hs_s.patch_locations == ds_s.patch_locations);
		check("ds_high_reg_vi_overlaps_cp_loc0",
		      ds_s.vertex_locations.count(0) == 1 && ds_s.patch_locations.count(0) == 1);
	}

	/* 8. MeshEXT shader: DecorationPerPrimitiveEXT user outputs MUST still offset past per-vertex outputs. */
	{
		SpirvIoScan ms_s = {};
		check("ms_per_prim_offset_vi_compile_and_val",
		      compile_shader("ms_per_prim_vi", ms_per_prim_offset_dxil, sizeof(ms_per_prim_offset_dxil),
		                     true, true, ms_s));
		check("ms_per_prim_offset_nonzero", ms_s.patch_location_offset == 3);
		check("ms_per_prim_locs_offset_past_vertex",
		      ms_s.has_per_primitive_location && ms_s.min_per_primitive_location >= 3 &&
		      ms_s.vertex_locations.count(1) == 1 && ms_s.vertex_locations.count(2) == 1);
	}

	/* 9. DXBC hs_5_0 with SV_Position control point (start_row == ~0u in dxbc-spirv) + patch constants. */
	{
		SpirvIoScan hs50_s = {};
		check("hs50_dxbc_patch_sv_compile_and_val",
		      compile_shader_ex("hs50_patch_sv", hs50_patch_sv_dxbc, sizeof(hs50_patch_sv_dxbc),
		                        true, true, false, hs50_s));
		check("hs50_dxbc_patch_offset_zero", hs50_s.patch_location_offset == 0);
		check("hs50_dxbc_patch_locs_under_30",
		      hs50_s.has_patch_location && hs50_s.max_patch_location < 30);
	}

	/* 10. Demoted patch SV with start_row == ~0u and start_col == ~0u allocates unused row < 30. */
	{
		SpirvIoScan u_s = {};
		check("hs_unassigned_start_row_compile_and_val", test_unassigned_patch_start_row_guard(u_s));
		check("hs_unassigned_start_row_valid_loc_and_comp",
		      u_s.has_patch_location && u_s.max_patch_location < 30 &&
		      !u_s.has_invalid_component && u_s.patch_location_vars == 3);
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
