/* Copyright (c) 2026 the amdgpu-wddm fork of dxil-spirv
// Copyright (c) 2026 D-Ogi
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * Host unit tests for BD-497: Cross-Library DXIL Function Linking.
 *
 * Exercises:
 *   1. Defined function enumeration & entry_has_external_calls fast-path (direct & indirect)
 *   2. Cross-library calls (HLK 15dfd5f4 pattern: is0->ComputeCubeHit0, cs0->ComputeRayOrigin1)
 *   3. ExportToRename (mangled & plain alias, verifying old name does not leak)
 *   4. Overload disambiguation via structural signature matching (Pass 2 plain alias)
 *   5. Transitive chain A->B->(internal helper in B)->C->back-call A
 *   6. inout pointer parameters (float3 + cross-module renamed struct + IncomingRayPayloadKHR)
 *   7. External module resources & globals in both SM 6.3 (CreateHandleForLib) and SM 6.6
 *      (CreateHandleFromBinding + AnnotateHandle), including primary shader with zero resources
 *      and inactive external unbound resource filtering
 *   8. Cross-module ReportHit hit attribute structural compatibility
 *   9. Error paths: missing definition, ambiguous duplicate definition, mutual recursion cycle
 *  10. Optional spirv-val validation on every emitted SPIR-V binary
 */
#define _CRT_SECURE_NO_WARNINGS
#include "dxil_spirv_c.h"
#include "external_function_link_fixture.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#ifdef _WIN32
#include <process.h>
#endif

#define SPV_MAGIC_NUMBER 0x07230203u
#define SPV_OP_FUNCTION_CALL 57u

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

static bool spirv_has_function_call(const void *data, size_t size)
{
	if (!data || size < 20 || (size % 4) != 0)
		return false;
	const uint32_t *words = static_cast<const uint32_t *>(data);
	if (words[0] != SPV_MAGIC_NUMBER)
		return false;
	size_t n = size / 4;
	for (size_t i = 5; i < n;)
	{
		uint32_t word_count = words[i] >> 16;
		uint32_t opcode = words[i] & 0xffffu;
		if (word_count == 0 || i + word_count > n)
			return false;
		if (opcode == SPV_OP_FUNCTION_CALL)
			return true;
		i += word_count;
	}
	return false;
}

static bool validate_spirv(const char *tag, const void *data, size_t size)
{
	if (!data || size < 20 || (size % 4) != 0)
		return false;
	const uint32_t *words = static_cast<const uint32_t *>(data);
	if (words[0] != SPV_MAGIC_NUMBER)
		return false;

	if (!g_spirv_val || !g_spirv_val[0])
		return true;

	char path[512];
	const char *tmp = getenv("TEMP");
	if (!tmp || !tmp[0])
		tmp = ".";
	snprintf(path, sizeof(path), "%s/dxil_link_test_%d_%s.spv", tmp, ++g_spv_counter, tag);

	FILE *f = fopen(path, "wb");
	if (!f)
	{
		fprintf(stderr, "Failed to open temp SPIR-V file: %s\n", path);
		return false;
	}
	size_t written = fwrite(data, 1, size, f);
	fclose(f);
	if (written != size)
	{
		remove(path);
		return false;
	}

#ifdef _WIN32
	const char *args[] = { g_spirv_val, "--target-env", "vulkan1.3", path, nullptr };
	int rc = (int)_spawnv(_P_WAIT, g_spirv_val, args);
#else
	char cmd[1024];
	snprintf(cmd, sizeof(cmd), "\"%s\" --target-env vulkan1.3 \"%s\"", g_spirv_val, path);
	int rc = system(cmd);
#endif
	remove(path);
	if (rc != 0)
	{
		fprintf(stderr, "spirv-val FAILED for %s (rc=%d)\n", tag, rc);
		return false;
	}
	return true;
}

struct ExtSpec
{
	dxil_spv_parsed_blob blob;
	const char *defined_plain_or_mangled;
	const char *exported_mangled;
	const char *exported_plain;
};

static std::string find_defined_mangled(dxil_spv_parsed_blob blob, const char *plain_or_mangled)
{
	unsigned count = 0;
	if (dxil_spv_parsed_blob_get_num_functions(blob, &count) != DXIL_SPV_SUCCESS)
		return {};
	for (unsigned i = 0; i < count; i++)
	{
		const char *mangled = nullptr;
		const char *demangled = nullptr;
		dxil_spv_parsed_blob_get_function_name(blob, i, &mangled);
		dxil_spv_parsed_blob_get_function_demangled_name(blob, i, &demangled);
		if (mangled && strcmp(mangled, plain_or_mangled) == 0)
			return mangled;
		if (demangled && strcmp(demangled, plain_or_mangled) == 0)
			return mangled;
	}
	return {};
}

static bool register_all_functions(dxil_spv_converter conv, dxil_spv_parsed_blob blob,
                                   const char *plain_override = nullptr)
{
	unsigned count = 0;
	if (dxil_spv_parsed_blob_get_num_functions(blob, &count) != DXIL_SPV_SUCCESS)
		return false;
	for (unsigned i = 0; i < count; i++)
	{
		const char *mangled = nullptr;
		const char *demangled = nullptr;
		dxil_spv_parsed_blob_get_function_name(blob, i, &mangled);
		dxil_spv_parsed_blob_get_function_demangled_name(blob, i, &demangled);
		dxil_spv_external_function ext = {};
		ext.blob = blob;
		ext.defined_name = mangled;
		if (plain_override)
		{
			ext.exported_mangled_name = nullptr;
			ext.exported_plain_name = plain_override;
		}
		else
		{
			ext.exported_mangled_name = mangled;
			ext.exported_plain_name = demangled;
		}
		if (dxil_spv_converter_add_external_function(conv, &ext) != DXIL_SPV_SUCCESS)
			return false;
	}
	return true;
}

static bool compile_entry(const char *tag,
                          dxil_spv_parsed_blob primary,
                          const char *entry,
                          const std::vector<dxil_spv_external_function> &externals,
                          bool expect_success,
                          bool require_call_op = true)
{
	dxil_spv_converter conv = nullptr;
	if (dxil_spv_create_converter(primary, &conv) != DXIL_SPV_SUCCESS)
		return false;

	dxil_spv_converter_set_entry_point(conv, entry);

	for (const auto &ext : externals)
	{
		if (dxil_spv_converter_add_external_function(conv, &ext) != DXIL_SPV_SUCCESS)
		{
			dxil_spv_converter_free(conv);
			return false;
		}
	}

	dxil_spv_result res = dxil_spv_converter_run(conv);
	bool ok = false;
	if (expect_success)
	{
		if (res == DXIL_SPV_SUCCESS)
		{
			dxil_spv_compiled_spirv spv = {};
			if (dxil_spv_converter_get_compiled_spirv(conv, &spv) == DXIL_SPV_SUCCESS)
			{
				ok = validate_spirv(tag, spv.data, spv.size);
				if (ok && require_call_op)
					ok = spirv_has_function_call(spv.data, spv.size);
			}
		}
	}
	else
	{
		ok = (res != DXIL_SPV_SUCCESS);
	}

	dxil_spv_converter_free(conv);
	return ok;
}

static void log_cb(void *, dxil_spv_log_level, const char *)
{
	/* Silence expected negative-test error messages during unit tests. */
}

static void run_tests()
{
	dxil_spv_begin_thread_allocator_context();
	dxil_spv_set_thread_log_callback(log_cb, nullptr);

	/* Parse all DXIL blobs inside the thread allocator context. */
	dxil_spv_parsed_blob b_caller_hlk = nullptr;
	dxil_spv_parsed_blob b_helpers_hlk = nullptr;
	dxil_spv_parsed_blob b_helpers_hlk_dup = nullptr;
	dxil_spv_parsed_blob b_overloads_caller = nullptr;
	dxil_spv_parsed_blob b_overloads_def = nullptr;
	dxil_spv_parsed_blob b_chain_a = nullptr;
	dxil_spv_parsed_blob b_chain_b = nullptr;
	dxil_spv_parsed_blob b_chain_c = nullptr;
	dxil_spv_parsed_blob b_inout_caller = nullptr;
	dxil_spv_parsed_blob b_inout_def = nullptr;
	dxil_spv_parsed_blob b_res_caller_empty = nullptr;
	dxil_spv_parsed_blob b_res_caller_own = nullptr;
	dxil_spv_parsed_blob b_res_helper_63 = nullptr;
	dxil_spv_parsed_blob b_res_helper_66 = nullptr;
	dxil_spv_parsed_blob b_reporthit_caller = nullptr;
	dxil_spv_parsed_blob b_reporthit_helper = nullptr;
	dxil_spv_parsed_blob b_cycle_a = nullptr;
	dxil_spv_parsed_blob b_cycle_b = nullptr;
	dxil_spv_parsed_blob b_ch_uniform_caller = nullptr;
	dxil_spv_parsed_blob b_ch_uniform_helper = nullptr;

	check("parse_caller_hlk", dxil_spv_parse_dxil_blob(lib_caller_hlk_dxil, sizeof(lib_caller_hlk_dxil), &b_caller_hlk) == DXIL_SPV_SUCCESS);
	check("parse_helpers_hlk", dxil_spv_parse_dxil_blob(lib_helpers_hlk_dxil, sizeof(lib_helpers_hlk_dxil), &b_helpers_hlk) == DXIL_SPV_SUCCESS);
	check("parse_helpers_hlk_dup", dxil_spv_parse_dxil_blob(lib_helpers_hlk_dup_dxil, sizeof(lib_helpers_hlk_dup_dxil), &b_helpers_hlk_dup) == DXIL_SPV_SUCCESS);
	check("parse_overloads_caller", dxil_spv_parse_dxil_blob(lib_overloads_caller_dxil, sizeof(lib_overloads_caller_dxil), &b_overloads_caller) == DXIL_SPV_SUCCESS);
	check("parse_overloads_def", dxil_spv_parse_dxil_blob(lib_overloads_def_dxil, sizeof(lib_overloads_def_dxil), &b_overloads_def) == DXIL_SPV_SUCCESS);
	check("parse_chain_a", dxil_spv_parse_dxil_blob(lib_chain_a_dxil, sizeof(lib_chain_a_dxil), &b_chain_a) == DXIL_SPV_SUCCESS);
	check("parse_chain_b", dxil_spv_parse_dxil_blob(lib_chain_b_dxil, sizeof(lib_chain_b_dxil), &b_chain_b) == DXIL_SPV_SUCCESS);
	check("parse_chain_c", dxil_spv_parse_dxil_blob(lib_chain_c_dxil, sizeof(lib_chain_c_dxil), &b_chain_c) == DXIL_SPV_SUCCESS);
	check("parse_inout_caller", dxil_spv_parse_dxil_blob(lib_inout_caller_dxil, sizeof(lib_inout_caller_dxil), &b_inout_caller) == DXIL_SPV_SUCCESS);
	check("parse_inout_def", dxil_spv_parse_dxil_blob(lib_inout_def_dxil, sizeof(lib_inout_def_dxil), &b_inout_def) == DXIL_SPV_SUCCESS);
	check("parse_res_caller_empty", dxil_spv_parse_dxil_blob(lib_res_caller_empty_dxil, sizeof(lib_res_caller_empty_dxil), &b_res_caller_empty) == DXIL_SPV_SUCCESS);
	check("parse_res_caller_own", dxil_spv_parse_dxil_blob(lib_res_caller_own_dxil, sizeof(lib_res_caller_own_dxil), &b_res_caller_own) == DXIL_SPV_SUCCESS);
	check("parse_res_helper_63", dxil_spv_parse_dxil_blob(lib_res_helper_63_dxil, sizeof(lib_res_helper_63_dxil), &b_res_helper_63) == DXIL_SPV_SUCCESS);
	check("parse_res_helper_66", dxil_spv_parse_dxil_blob(lib_res_helper_66_dxil, sizeof(lib_res_helper_66_dxil), &b_res_helper_66) == DXIL_SPV_SUCCESS);
	check("parse_reporthit_caller", dxil_spv_parse_dxil_blob(lib_reporthit_caller_dxil, sizeof(lib_reporthit_caller_dxil), &b_reporthit_caller) == DXIL_SPV_SUCCESS);
	check("parse_reporthit_helper", dxil_spv_parse_dxil_blob(lib_reporthit_helper_dxil, sizeof(lib_reporthit_helper_dxil), &b_reporthit_helper) == DXIL_SPV_SUCCESS);
	check("parse_cycle_a", dxil_spv_parse_dxil_blob(lib_cycle_a_dxil, sizeof(lib_cycle_a_dxil), &b_cycle_a) == DXIL_SPV_SUCCESS);
	check("parse_cycle_b", dxil_spv_parse_dxil_blob(lib_cycle_b_dxil, sizeof(lib_cycle_b_dxil), &b_cycle_b) == DXIL_SPV_SUCCESS);
	check("parse_ch_uniform_caller", dxil_spv_parse_dxil_blob(dxil_fixture_createhandle_uniform_caller, sizeof(dxil_fixture_createhandle_uniform_caller), &b_ch_uniform_caller) == DXIL_SPV_SUCCESS);
	check("parse_ch_uniform_helper", dxil_spv_parse_dxil_blob(dxil_fixture_createhandle_uniform_helper, sizeof(dxil_fixture_createhandle_uniform_helper), &b_ch_uniform_helper) == DXIL_SPV_SUCCESS);

	/* 1. Enumeration & fast-path entry_has_external_calls */
	unsigned num_funcs = 0;
	check("get_num_functions_helpers", dxil_spv_parsed_blob_get_num_functions(b_helpers_hlk, &num_funcs) == DXIL_SPV_SUCCESS && num_funcs == 4);
	std::string m_cube0 = find_defined_mangled(b_helpers_hlk, "ComputeCubeHit0");
	std::string m_orig0 = find_defined_mangled(b_helpers_hlk, "ComputeRayOrigin0");
	std::string m_orig1 = find_defined_mangled(b_helpers_hlk, "ComputeRayOrigin1");
	std::string m_indir = find_defined_mangled(b_helpers_hlk, "ExternalForIndirect");
	check("enum_found_all_4_helpers", !m_cube0.empty() && !m_orig0.empty() && !m_orig1.empty() && !m_indir.empty());

	check("has_ext_is0_true", dxil_spv_parsed_blob_entry_has_external_calls(b_caller_hlk, "is0") == DXIL_SPV_TRUE);
	check("has_ext_cs0_true", dxil_spv_parsed_blob_entry_has_external_calls(b_caller_hlk, "cs0") == DXIL_SPV_TRUE);
	check("has_ext_ms_self_false", dxil_spv_parsed_blob_entry_has_external_calls(b_caller_hlk, "ms_self") == DXIL_SPV_FALSE);
	check("has_ext_ms_indirect_true", dxil_spv_parsed_blob_entry_has_external_calls(b_caller_hlk, "ms_indirect_ext") == DXIL_SPV_TRUE);

	/* 2. Cross-library calls (HLK 15dfd5f4 pattern) */
	{
		dxil_spv_external_function ext_cube = { b_helpers_hlk, m_cube0.c_str(), m_cube0.c_str(), "ComputeCubeHit0" };
		check("hlk_is0_cross_lib", compile_entry("hlk_is0", b_caller_hlk, "is0", { ext_cube }, true));

		dxil_spv_external_function ext_orig1 = { b_helpers_hlk, m_orig1.c_str(), m_orig1.c_str(), "ComputeRayOrigin1" };
		check("hlk_cs0_cross_lib", compile_entry("hlk_cs0", b_caller_hlk, "cs0", { ext_orig1 }, true));

		/* Duplicate identical external registration (same blob + same def_func) must deduplicate cleanly. */
		check("hlk_cs0_same_def_dedup", compile_entry("hlk_cs0_dedup", b_caller_hlk, "cs0", { ext_orig1, ext_orig1 }, true));

		/* Indirect call through internal helper */
		dxil_spv_external_function ext_ind = { b_helpers_hlk, m_indir.c_str(), nullptr, nullptr };
		check("hlk_ms_indirect_default_names", compile_entry("hlk_indirect", b_caller_hlk, "ms_indirect_ext", { ext_ind }, true));
	}

	/* 3. ExportToRename (ComputeRayOrigin0 -> ComputeRayOriginA) */
	{
		/* Plain-only alias rename (Pass 2) */
		dxil_spv_external_function ext_plain = { b_helpers_hlk, m_orig0.c_str(), nullptr, "ComputeRayOriginA" };
		check("rename_plain_alias", compile_entry("rename_plain", b_caller_hlk, "cs_renamed", { ext_plain }, true));

		/* Mangled alias rename (Pass 1) */
		std::string remangled_a = m_orig0;
		size_t pos = remangled_a.find("ComputeRayOrigin0");
		if (pos != std::string::npos)
			remangled_a.replace(pos, strlen("ComputeRayOrigin0"), "ComputeRayOriginA");
		dxil_spv_external_function ext_mangled = { b_helpers_hlk, m_orig0.c_str(), remangled_a.c_str(), "ComputeRayOriginA" };
		check("rename_mangled_alias", compile_entry("rename_mangled", b_caller_hlk, "cs_renamed", { ext_mangled }, true));

		/* Unrenamed ComputeRayOrigin0 must NOT satisfy ComputeRayOriginA */
		dxil_spv_external_function ext_wrong = { b_helpers_hlk, m_orig0.c_str(), m_orig0.c_str(), "ComputeRayOrigin0" };
		check("rename_old_name_rejected", compile_entry("rename_wrong", b_caller_hlk, "cs_renamed", { ext_wrong }, false));
	}

	/* 4. Overload disambiguation via structural type compatibility */
	{
		dxil_spv_converter conv = nullptr;
		check("overload_conv_create", dxil_spv_create_converter(b_overloads_caller, &conv) == DXIL_SPV_SUCCESS);
		dxil_spv_converter_set_entry_point(conv, "ms_overloads");
		/* Register all 3 overloads with ONLY plain name "Pick" to force Pass 2 signature disambiguation! */
		check("overload_reg_plain", register_all_functions(conv, b_overloads_def, "Pick"));
		dxil_spv_result res = dxil_spv_converter_run(conv);
		dxil_spv_compiled_spirv spv = {};
		bool ok = (res == DXIL_SPV_SUCCESS) &&
		          (dxil_spv_converter_get_compiled_spirv(conv, &spv) == DXIL_SPV_SUCCESS) &&
		          validate_spirv("overloads_plain", spv.data, spv.size) &&
		          spirv_has_function_call(spv.data, spv.size);
		check("overload_disambiguation_pass2", ok);
		dxil_spv_converter_free(conv);
	}

	/* 5. Transitive chain A -> B -> (InternalB) -> C -> BackInA */
	{
		std::string m_step_b = find_defined_mangled(b_chain_b, "StepB");
		std::string m_step_c = find_defined_mangled(b_chain_c, "StepC");
		std::string m_back_a = find_defined_mangled(b_chain_a, "BackInA");
		check("chain_names_found", !m_step_b.empty() && !m_step_c.empty() && !m_back_a.empty());

		std::vector<dxil_spv_external_function> exts = {
			{ b_chain_b, m_step_b.c_str(), m_step_b.c_str(), "StepB" },
			{ b_chain_c, m_step_c.c_str(), m_step_c.c_str(), "StepC" },
			{ b_chain_a, m_back_a.c_str(), m_back_a.c_str(), "BackInA" },
		};
		check("transitive_chain_with_internal_and_backcall", compile_entry("chain_abc", b_chain_a, "rgs_chain", exts, true));
	}

	/* 6. inout pointer parameters (float3 + cross-module renamed struct + IncomingRayPayloadKHR) */
	{
		std::string m_mvec = find_defined_mangled(b_inout_def, "MutateVec");
		std::string m_mdata = find_defined_mangled(b_inout_def, "MutateData");
		check("inout_names_found", !m_mvec.empty() && !m_mdata.empty());
		/* Notice MutateData has MyDataA in caller vs MyDataB in callee -> different mangled names,
		 * identical struct layout -> Pass 2 plain alias + types_compatible must link them! */
		std::vector<dxil_spv_external_function> exts = {
			{ b_inout_def, m_mvec.c_str(), m_mvec.c_str(), "MutateVec" },
			{ b_inout_def, m_mdata.c_str(), nullptr, "MutateData" },
		};
		check("inout_params_and_struct_compat", compile_entry("inout_struct", b_inout_caller, "chs_inout", exts, true));
	}

	/* 7. External module resources & globals: SM 6.3 and SM 6.6 (primary has ZERO resources,
	 *    external has CBV/SRV/Texture/Sampler/UAV + LUT global + inactive unbound resource) */
	{
		std::string m_rw63 = find_defined_mangled(b_res_helper_63, "ReadWriteAll");
		std::string m_rw66 = find_defined_mangled(b_res_helper_66, "ReadWriteAll");
		check("res_names_found", !m_rw63.empty() && !m_rw66.empty());

		dxil_spv_external_function ext63 = { b_res_helper_63, m_rw63.c_str(), m_rw63.c_str(), "ReadWriteAll" };
		check("external_resources_and_globals_sm63", compile_entry("ext_res_63", b_res_caller_empty, "chs_res", { ext63 }, true));
		check("both_modules_resources_offset_sm63", compile_entry("both_res_63", b_res_caller_own, "rgs_res_both", { ext63 }, true));

		dxil_spv_external_function ext66 = { b_res_helper_66, m_rw66.c_str(), m_rw66.c_str(), "ReadWriteAll" };
		check("external_resources_and_globals_sm66", compile_entry("ext_res_66", b_res_caller_empty, "chs_res", { ext66 }, true));
		check("both_modules_resources_offset_sm66", compile_entry("both_res_66", b_res_caller_own, "rgs_res_both", { ext66 }, true));
	}

	/* 8. Cross-module ReportHit structural hit attribute compatibility */
	{
		std::string m_rh = find_defined_mangled(b_reporthit_helper, "HelperReportHit");
		check("reporthit_name_found", !m_rh.empty());
		dxil_spv_external_function ext_rh = { b_reporthit_helper, m_rh.c_str(), m_rh.c_str(), "HelperReportHit" };
		check("cross_module_reporthit_struct_compat", compile_entry("ext_reporthit", b_reporthit_caller, "is_reporthit", { ext_rh }, true));
	}

	/* 9. Error paths: missing, ambiguous, recursion cycle */
	{
		/* Missing definition */
		check("error_missing_definition", compile_entry("err_missing", b_caller_hlk, "cs0", {}, false));

		/* Ambiguous definition (two distinct blobs both defining ComputeRayOrigin1) */
		std::string m_orig1_dup = find_defined_mangled(b_helpers_hlk_dup, "ComputeRayOrigin1");
		std::vector<dxil_spv_external_function> ambig = {
			{ b_helpers_hlk, m_orig1.c_str(), m_orig1.c_str(), "ComputeRayOrigin1" },
			{ b_helpers_hlk_dup, m_orig1_dup.c_str(), m_orig1_dup.c_str(), "ComputeRayOrigin1" },
		};
		check("error_ambiguous_definition", compile_entry("err_ambig", b_caller_hlk, "cs0", ambig, false));

		/* Mutual recursion cycle: rgs_cycle -> CycleA -> CycleB -> CycleA */
		std::string m_ca = find_defined_mangled(b_cycle_a, "CycleA");
		std::string m_cb = find_defined_mangled(b_cycle_b, "CycleB");
		std::vector<dxil_spv_external_function> cyc = {
			{ b_cycle_a, m_ca.c_str(), m_ca.c_str(), "CycleA" },
			{ b_cycle_b, m_cb.c_str(), m_cb.c_str(), "CycleB" },
		};
		check("error_mutual_recursion_cycle", compile_entry("err_cycle", b_cycle_a, "rgs_cycle", cyc, false));
	}

	/* 10. Regression (MUST-FIX #1): external CreateHandle with local SRV/CBV range_id
	 *     exceeding primary module's resource count + WaveReadLaneFirst uniform check */
	{
		std::string m_ch = find_defined_mangled(b_ch_uniform_helper, "cs_createhandle_uniform");
		check("ch_uniform_name_found", !m_ch.empty());
		dxil_spv_external_function ext_ch = { b_ch_uniform_helper, m_ch.c_str(), nullptr, "EvalCreateHandleUniform" };
		check("external_createhandle_uniform_readonly_offset",
		      compile_entry("ext_ch_uniform", b_ch_uniform_caller, "ms_createhandle_uniform", { ext_ch }, true));
	}

	dxil_spv_parsed_blob_free(b_caller_hlk);
	dxil_spv_parsed_blob_free(b_helpers_hlk);
	dxil_spv_parsed_blob_free(b_helpers_hlk_dup);
	dxil_spv_parsed_blob_free(b_overloads_caller);
	dxil_spv_parsed_blob_free(b_overloads_def);
	dxil_spv_parsed_blob_free(b_chain_a);
	dxil_spv_parsed_blob_free(b_chain_b);
	dxil_spv_parsed_blob_free(b_chain_c);
	dxil_spv_parsed_blob_free(b_inout_caller);
	dxil_spv_parsed_blob_free(b_inout_def);
	dxil_spv_parsed_blob_free(b_res_caller_empty);
	dxil_spv_parsed_blob_free(b_res_caller_own);
	dxil_spv_parsed_blob_free(b_res_helper_63);
	dxil_spv_parsed_blob_free(b_res_helper_66);
	dxil_spv_parsed_blob_free(b_reporthit_caller);
	dxil_spv_parsed_blob_free(b_reporthit_helper);
	dxil_spv_parsed_blob_free(b_cycle_a);
	dxil_spv_parsed_blob_free(b_cycle_b);
	dxil_spv_parsed_blob_free(b_ch_uniform_caller);
	dxil_spv_parsed_blob_free(b_ch_uniform_helper);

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
	       (g_spirv_val && g_spirv_val[0]) ? " (with spirv-val)" : "");
	return g_fails == 0 ? 0 : 1;
}
