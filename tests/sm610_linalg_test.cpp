/* Copyright (c) 2026 the amdgpu-wddm fork of dxil-spirv
 * SPDX-License-Identifier: MIT
 *
 * Host tests for Shader Model 6.10 Linear Algebra matrix types, BD-549 legality validation,
 * and Commit 1 Wave/ThreadGroup matrix opcodes (323, 325..333).
 *
 * Two BD-549 rules (measured on retail WARP 1.0.23 with debug layer on):
 * 1. The runtime removes the device with no validation message on an illegal scope, use,
 *    or layout. The translator refuses every illegal form itself before emitting SPIR-V.
 * 2. !dx.targetTypes is the authoritative record of the five matrix fields and must match
 *    the struct name; legal forms are derived from operation definitions.
 */
#define _CRT_SECURE_NO_WARNINGS
#include "dxil_spirv_c.h"
#include "sm610_linalg_fixture.h"
#include "sm610_linalg_ops_fixture.h"
#include "spirv.hpp"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#ifdef _WIN32
#include <process.h>
static int test_getpid() { return _getpid(); }
#else
#include <unistd.h>
static int test_getpid() { return static_cast<int>(getpid()); }
#endif

static int g_checks;
static int g_fails;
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

struct CompileOptions
{
	bool linear_algebra = true;
	bool bfloat16 = false;
	bool get_coordinate = true;
	bool use_bda = false;
	bool min_precision_native_16bit = true;
};

struct CompileResult
{
	dxil_spv_result res = DXIL_SPV_ERROR_GENERIC;
	std::string errors;
	std::vector<uint32_t> spirv;
};

static void capture_log_cb(void *userdata, dxil_spv_log_level level, const char *msg)
{
	if (level == DXIL_SPV_LOG_LEVEL_ERROR && userdata && msg)
		static_cast<std::string *>(userdata)->append(msg);
}

static dxil_spv_bool remap_srv_ssbo_cb(void *, const dxil_spv_d3d_binding *d3d, dxil_spv_srv_vulkan_binding *vk)
{
	memset(vk, 0, sizeof(*vk));
	vk->buffer_binding.set = d3d->register_space;
	vk->buffer_binding.binding = d3d->register_index;
	vk->buffer_binding.descriptor_type = DXIL_SPV_VULKAN_DESCRIPTOR_TYPE_SSBO;
	return DXIL_SPV_TRUE;
}

static dxil_spv_bool remap_uav_ssbo_cb(void *, const dxil_spv_uav_d3d_binding *d3d, dxil_spv_uav_vulkan_binding *vk)
{
	memset(vk, 0, sizeof(*vk));
	vk->buffer_binding.set = d3d->d3d_binding.register_space;
	vk->buffer_binding.binding = d3d->d3d_binding.register_index + 10;
	vk->buffer_binding.descriptor_type = DXIL_SPV_VULKAN_DESCRIPTOR_TYPE_SSBO;
	return DXIL_SPV_TRUE;
}

static dxil_spv_bool remap_srv_bda_cb(void *, const dxil_spv_d3d_binding *d3d, dxil_spv_srv_vulkan_binding *vk)
{
	memset(vk, 0, sizeof(*vk));
	vk->buffer_binding.set = d3d->register_space;
	vk->buffer_binding.binding = d3d->register_index;
	vk->buffer_binding.descriptor_type = DXIL_SPV_VULKAN_DESCRIPTOR_TYPE_BUFFER_DEVICE_ADDRESS;
	vk->buffer_binding.root_constant_index = 0;
	return DXIL_SPV_TRUE;
}

static dxil_spv_bool remap_uav_bda_cb(void *, const dxil_spv_uav_d3d_binding *d3d, dxil_spv_uav_vulkan_binding *vk)
{
	memset(vk, 0, sizeof(*vk));
	vk->buffer_binding.set = d3d->d3d_binding.register_space;
	vk->buffer_binding.binding = d3d->d3d_binding.register_index + 10;
	vk->buffer_binding.descriptor_type = DXIL_SPV_VULKAN_DESCRIPTOR_TYPE_BUFFER_DEVICE_ADDRESS;
	vk->buffer_binding.root_constant_index = 1;
	return DXIL_SPV_TRUE;
}

static CompileResult compile_fixture_ex(const uint8_t *blob, size_t size, const CompileOptions &opts)
{
	CompileResult result;
	dxil_spv_set_thread_log_callback(capture_log_cb, &result.errors);

	dxil_spv_parsed_blob parsed = nullptr;
	if (dxil_spv_parse_dxil_blob(blob, size, &parsed) == DXIL_SPV_SUCCESS)
	{
		dxil_spv_converter converter = nullptr;
		if (dxil_spv_create_converter(parsed, &converter) == DXIL_SPV_SUCCESS)
		{
			if (opts.use_bda)
			{
				dxil_spv_converter_set_srv_remapper(converter, remap_srv_bda_cb, nullptr);
				dxil_spv_converter_set_uav_remapper(converter, remap_uav_bda_cb, nullptr);
				dxil_spv_converter_set_root_descriptor_count(converter, 2);
				dxil_spv_option_physical_storage_buffer phys = {
					{ DXIL_SPV_OPTION_PHYSICAL_STORAGE_BUFFER }, DXIL_SPV_TRUE
				};
				dxil_spv_converter_add_option(converter, &phys.base);
			}
			else
			{
				dxil_spv_converter_set_srv_remapper(converter, remap_srv_ssbo_cb, nullptr);
				dxil_spv_converter_set_uav_remapper(converter, remap_uav_ssbo_cb, nullptr);
			}

			if (opts.linear_algebra)
			{
				dxil_spv_option_linear_algebra_support option = {
					{ DXIL_SPV_OPTION_LINEAR_ALGEBRA_SUPPORT }, DXIL_SPV_TRUE
				};
				dxil_spv_converter_add_option(converter, &option.base);
			}

			if (opts.bfloat16)
			{
				dxil_spv_option_bfloat16_support option = {
					{ DXIL_SPV_OPTION_BFLOAT16_SUPPORT }, DXIL_SPV_TRUE
				};
				dxil_spv_converter_add_option(converter, &option.base);
			}

			if (opts.get_coordinate)
			{
				dxil_spv_option_cooperative_matrix_maintenance1_support option = {
					{ DXIL_SPV_OPTION_COOPERATIVE_MATRIX_MAINTENANCE_1_SUPPORT },
					DXIL_SPV_TRUE, DXIL_SPV_TRUE, DXIL_SPV_TRUE, DXIL_SPV_TRUE
				};
				dxil_spv_converter_add_option(converter, &option.base);
			}

			if (opts.min_precision_native_16bit)
			{
				dxil_spv_option_min_precision_native_16bit option = {
					{ DXIL_SPV_OPTION_MIN_PRECISION_NATIVE_16BIT }, DXIL_SPV_TRUE
				};
				dxil_spv_converter_add_option(converter, &option.base);
			}

			result.res = dxil_spv_converter_run(converter);
			if (result.res == DXIL_SPV_SUCCESS)
			{
				dxil_spv_compiled_spirv spv = {};
				if (dxil_spv_converter_get_compiled_spirv(converter, &spv) == DXIL_SPV_SUCCESS &&
				    spv.data && spv.size >= 20 && (spv.size % 4) == 0)
				{
					const uint32_t *words = static_cast<const uint32_t *>(spv.data);
					result.spirv.assign(words, words + (spv.size / 4));
				}
			}
			dxil_spv_converter_free(converter);
		}
		dxil_spv_parsed_blob_free(parsed);
	}

	dxil_spv_set_thread_log_callback(nullptr, nullptr);
	return result;
}

static CompileResult compile_fixture(const uint8_t *blob, size_t size, bool linear_algebra, bool bfloat16)
{
	CompileOptions opts;
	opts.linear_algebra = linear_algebra;
	opts.bfloat16 = bfloat16;
	return compile_fixture_ex(blob, size, opts);
}

static bool says(const std::string &errors, const char *what)
{
	return errors.find(what) != std::string::npos;
}

static bool validate_spirv(const char *tag, const std::vector<uint32_t> &words)
{
	if (words.size() < 5 || words[0] != spv::MagicNumber)
		return false;

	if (!g_spirv_val || !g_spirv_val[0])
		return true;

	char path[512];
	snprintf(path, sizeof(path), "sm610_linalg_%d_%02d_%s.spv", test_getpid(), ++g_spv_counter, tag);
	FILE *f = fopen(path, "wb");
	if (!f)
		return false;
	bool wrote = fwrite(words.data(), sizeof(uint32_t), words.size(), f) == words.size();
	fclose(f);
	if (!wrote)
	{
		remove(path);
		return false;
	}

	int rc = -1;
#ifdef _WIN32
	const char *argv_val[] = { g_spirv_val, "--target-env", "vulkan1.3", path, nullptr };
	rc = static_cast<int>(_spawnv(_P_WAIT, g_spirv_val, argv_val));
#else
	char cmd[1024];
	snprintf(cmd, sizeof(cmd), "\"%s\" --target-env vulkan1.3 \"%s\"", g_spirv_val, path);
	rc = system(cmd);
#endif
	remove(path);
	return rc == 0;
}

static unsigned count_opcode(const std::vector<uint32_t> &words, spv::Op op)
{
	unsigned count = 0;
	for (size_t i = 5; i < words.size(); )
	{
		uint32_t word_count = words[i] >> 16;
		uint32_t opcode = words[i] & 0xffffu;
		if (word_count == 0 || i + word_count > words.size())
			break;
		if (opcode == uint32_t(op))
			++count;
		i += word_count;
	}
	return count;
}

static bool has_capability(const std::vector<uint32_t> &words, spv::Capability cap)
{
	for (size_t i = 5; i < words.size(); )
	{
		uint32_t word_count = words[i] >> 16;
		uint32_t opcode = words[i] & 0xffffu;
		if (word_count == 0 || i + word_count > words.size())
			break;
		if (opcode == uint32_t(spv::OpCapability) && word_count >= 2 && words[i + 1] == uint32_t(cap))
			return true;
		i += word_count;
	}
	return false;
}

static bool has_extension(const std::vector<uint32_t> &words, const char *ext_name)
{
	for (size_t i = 5; i < words.size(); )
	{
		uint32_t word_count = words[i] >> 16;
		uint32_t opcode = words[i] & 0xffffu;
		if (word_count == 0 || i + word_count > words.size())
			break;
		if (opcode == uint32_t(spv::OpExtension) && word_count >= 2)
		{
			const char *s = reinterpret_cast<const char *>(&words[i + 1]);
			if (strcmp(s, ext_name) == 0)
				return true;
		}
		i += word_count;
	}
	return false;
}

static bool has_uint32_constant(const std::vector<uint32_t> &words, uint32_t value)
{
	uint32_t u32_type_id = 0;
	for (size_t i = 5; i < words.size(); )
	{
		uint32_t word_count = words[i] >> 16;
		uint32_t opcode = words[i] & 0xffffu;
		if (word_count == 0 || i + word_count > words.size())
			break;
		if (opcode == uint32_t(spv::OpTypeInt) && word_count == 4 &&
		    words[i + 2] == 32 && words[i + 3] == 0)
		{
			u32_type_id = words[i + 1];
		}
		if (opcode == uint32_t(spv::OpConstant) && word_count == 4 &&
		    words[i + 1] == u32_type_id && words[i + 3] == value)
		{
			return true;
		}
		i += word_count;
	}
	return false;
}

/* --- Original 25 checks (updated for implemented 325/331) --- */

static void test_options_are_reported()
{
	check("the linear algebra option is reported as supported",
	      dxil_spv_converter_supports_option(DXIL_SPV_OPTION_LINEAR_ALGEBRA_SUPPORT) == DXIL_SPV_TRUE);
	check("the bfloat16 option is reported as supported",
	      dxil_spv_converter_supports_option(DXIL_SPV_OPTION_BFLOAT16_SUPPORT) == DXIL_SPV_TRUE);
}

static void test_control_succeeds()
{
	auto r = compile_fixture(linalg_legal_control_dxil, sizeof(linalg_legal_control_dxil), true, false);
	check("control: succeeds now that 325 and 331 are translated", r.res == DXIL_SPV_SUCCESS);
	check("control: emits coopmat type, load, and store",
	      count_opcode(r.spirv, spv::OpTypeCooperativeMatrixKHR) == 1 &&
	      count_opcode(r.spirv, spv::OpCooperativeMatrixLoadKHR) == 1 &&
	      count_opcode(r.spirv, spv::OpCooperativeMatrixStoreKHR) == 1);
	check("control: no fault of the type itself",
	      !says(r.errors, "is not a scope") && !says(r.errors, "is not a use") &&
	      !says(r.errors, "no !dx.targetTypes tuple"));
	check("control: spirv-val passes", validate_spirv("control", r.spirv));
}

static void test_illegal_scope()
{
	auto r = compile_fixture(linalg_illegal_scope_dxil, sizeof(linalg_illegal_scope_dxil), true, false);
	check("illegal scope: refused", r.res != DXIL_SPV_SUCCESS);
	check("illegal scope: the error names the field and the value", says(r.errors, "scope 3 is not a scope"));
	check("illegal scope: refused before the opcode refusal", !says(r.errors, "is not implemented yet"));
}

static void test_illegal_use()
{
	auto r = compile_fixture(linalg_illegal_use_dxil, sizeof(linalg_illegal_use_dxil), true, false);
	check("illegal use: refused", r.res != DXIL_SPV_SUCCESS);
	check("illegal use: the error names the field and the value", says(r.errors, "use 3 is not a use"));
	check("illegal use: refused before the opcode refusal", !says(r.errors, "is not implemented yet"));
}

static void test_name_tuple_mismatch()
{
	auto r = compile_fixture(linalg_name_tuple_mismatch_dxil, sizeof(linalg_name_tuple_mismatch_dxil), true, false);
	check("name and tuple disagree: refused", r.res != DXIL_SPV_SUCCESS);
	check("name and tuple disagree: the error gives the five fields the tuple records",
	      says(r.errors, "the tuple of that type records component 9, 4 by 8, use 2, scope 1"));
	check("name and tuple disagree: not refused as a type that no tuple records",
	      !says(r.errors, "no !dx.targetTypes tuple records it"));
	check("name and tuple disagree: refused before the opcode refusal",
	      !says(r.errors, "is not implemented yet"));
}

static void test_no_target_type()
{
	auto r = compile_fixture(linalg_no_target_type_dxil, sizeof(linalg_no_target_type_dxil), true, false);
	check("no tuple: refused", r.res != DXIL_SPV_SUCCESS);
	check("no tuple: the error says that no tuple records the type",
	      says(r.errors, "no !dx.targetTypes tuple records it"));
	check("no tuple: refused before the opcode refusal", !says(r.errors, "is not implemented yet"));
}

static void test_bfloat16_option()
{
	auto off = compile_fixture(linalg_bfloat16_dxil, sizeof(linalg_bfloat16_dxil), true, false);
	check("bfloat16 off: refused", off.res != DXIL_SPV_SUCCESS);
	check("bfloat16 off: the error names the component and the option",
	      says(off.errors, "is BFLOAT16, and bfloat16 support is off"));

	auto on = compile_fixture(linalg_bfloat16_dxil, sizeof(linalg_bfloat16_dxil), true, true);
	check("bfloat16 on: succeeds with BFloat16 capabilities and no Float16 capability",
	      on.res == DXIL_SPV_SUCCESS &&
	      has_extension(on.spirv, "SPV_KHR_bfloat16") &&
	      has_capability(on.spirv, spv::CapabilityBFloat16TypeKHR) &&
	      has_capability(on.spirv, spv::CapabilityBFloat16CooperativeMatrixKHR) &&
	      !has_capability(on.spirv, spv::CapabilityFloat16));
	check("bfloat16 on: no fault of the component", !says(on.errors, "bfloat16 support is off"));
	check("bfloat16 on: spirv-val passes", validate_spirv("bfloat16", on.spirv));
}

static void test_option_off_keeps_the_old_refusal()
{
	auto r = compile_fixture(linalg_illegal_scope_dxil, sizeof(linalg_illegal_scope_dxil), false, false);
	check("option off: refused", r.res != DXIL_SPV_SUCCESS);
	check("option off: the refusal is the opcode one", says(r.errors, "is not implemented yet"));
	check("option off: the type is not read", !says(r.errors, "is not a scope"));
}

/* --- Commit 1 positive opcode tests --- */

static void test_matrix_basic_fixture()
{
	CompileOptions ssbo_opts;
	auto ssbo = compile_fixture_ex(linalg_matrix_basic_dxil, sizeof(linalg_matrix_basic_dxil), ssbo_opts);
	check("matrix-basic [SSBO]: succeeds", ssbo.res == DXIL_SPV_SUCCESS);
	check("matrix-basic [SSBO]: emits 323/327/328/329/330/331 SPIR-V ops",
	      count_opcode(ssbo.spirv, spv::OpTypeCooperativeMatrixKHR) == 1 &&
	      count_opcode(ssbo.spirv, spv::OpCooperativeMatrixLengthKHR) == 1 &&
	      count_opcode(ssbo.spirv, spv::OpCooperativeMatrixGetCoordinateEXT) == 1 &&
	      count_opcode(ssbo.spirv, spv::OpCompositeInsert) == 1 &&
	      count_opcode(ssbo.spirv, spv::OpCooperativeMatrixStoreKHR) == 1 &&
	      has_extension(ssbo.spirv, "SPV_EXT_cooperative_matrix_maintenance1") &&
	      has_capability(ssbo.spirv, spv::CapabilityCooperativeMatrixGetCoordinateEXT));
	check("matrix-basic [SSBO]: spirv-val passes", validate_spirv("basic_ssbo", ssbo.spirv));

	CompileOptions bda_opts;
	bda_opts.use_bda = true;
	auto bda = compile_fixture_ex(linalg_matrix_basic_dxil, sizeof(linalg_matrix_basic_dxil), bda_opts);
	check("matrix-basic [BDA]: succeeds", bda.res == DXIL_SPV_SUCCESS);
	check("matrix-basic [BDA]: emits PhysicalStorageBufferAddresses + store",
	      has_capability(bda.spirv, spv::CapabilityPhysicalStorageBufferAddresses) &&
	      count_opcode(bda.spirv, spv::OpCooperativeMatrixStoreKHR) == 1);
	check("matrix-basic [BDA]: spirv-val passes", validate_spirv("basic_bda", bda.spirv));
}

static void test_c1_memory_tg_and_optimal_layouts()
{
	CompileOptions ssbo_opts;
	auto ssbo = compile_fixture_ex(linalg_c1_memory_tg_dxil, sizeof(linalg_c1_memory_tg_dxil), ssbo_opts);
	check("c1-memory-tg [SSBO]: succeeds", ssbo.res == DXIL_SPV_SUCCESS);
	check("c1-memory-tg [SSBO]: emits both Wave and ThreadGroup coopmat types + load/store",
	      count_opcode(ssbo.spirv, spv::OpTypeCooperativeMatrixKHR) == 2 &&
	      count_opcode(ssbo.spirv, spv::OpCooperativeMatrixLoadKHR) == 6 &&
	      count_opcode(ssbo.spirv, spv::OpCooperativeMatrixStoreKHR) == 7 &&
	      count_opcode(ssbo.spirv, spv::OpCooperativeMatrixLengthKHR) == 1 &&
	      has_uint32_constant(ssbo.spirv, 32) &&
	      has_uint32_constant(ssbo.spirv, 16));
	check("c1-memory-tg [SSBO]: spirv-val passes", validate_spirv("c1_mem_tg_ssbo", ssbo.spirv));

	CompileOptions bda_opts;
	bda_opts.use_bda = true;
	auto bda = compile_fixture_ex(linalg_c1_memory_tg_dxil, sizeof(linalg_c1_memory_tg_dxil), bda_opts);
	check("c1-memory-tg [BDA]: succeeds", bda.res == DXIL_SPV_SUCCESS);
	check("c1-memory-tg [BDA]: spirv-val passes", validate_spirv("c1_mem_tg_bda", bda.spirv));
}

static void test_c1_f16_and_int_conversions()
{
	CompileOptions native16_opts;
	native16_opts.min_precision_native_16bit = true;
	auto n16 = compile_fixture_ex(linalg_c1_f16_int_dxil, sizeof(linalg_c1_f16_int_dxil), native16_opts);
	check("c1-f16-int [native16=true]: succeeds", n16.res == DXIL_SPV_SUCCESS);
	check("c1-f16-int [native16=true]: emits signed+unsigned int->float conversions",
	      count_opcode(n16.spirv, spv::OpConvertSToF) >= 1 &&
	      count_opcode(n16.spirv, spv::OpConvertUToF) >= 1);
	check("c1-f16-int [native16=true]: spirv-val passes", validate_spirv("c1_f16_native", n16.spirv));

	CompileOptions emu16_opts;
	emu16_opts.min_precision_native_16bit = false;
	auto e16 = compile_fixture_ex(linalg_c1_f16_int_dxil, sizeof(linalg_c1_f16_int_dxil), emu16_opts);
	check("c1-f16-int [native16=false]: succeeds with f32<->f16 boundary OpFConvert",
	      e16.res == DXIL_SPV_SUCCESS && count_opcode(e16.spirv, spv::OpFConvert) >= 3);
	check("c1-f16-int [native16=false]: spirv-val passes", validate_spirv("c1_f16_emu", e16.spirv));
}

static void test_c1_sub32_fill_normalization()
{
	CompileOptions opts;
	opts.min_precision_native_16bit = false;
	auto r = compile_fixture_ex(linalg_c1_sub32_fill_dxil, sizeof(linalg_c1_sub32_fill_dxil), opts);
	check("c1-sub32-fill [native16=false]: succeeds", r.res == DXIL_SPV_SUCCESS);
	check("c1-sub32-fill [native16=false]: emits OpBitFieldSExtract and OpBitFieldUExtract",
	      count_opcode(r.spirv, spv::OpBitFieldSExtract) >= 2 &&
	      count_opcode(r.spirv, spv::OpBitFieldUExtract) >= 1);
	check("c1-sub32-fill [native16=false]: spirv-val passes", validate_spirv("c1_sub32_fill", r.spirv));
}

static void test_c1_raw_u32_tgsm_roundtrip()
{
	CompileOptions opts;
	auto r = compile_fixture_ex(linalg_c1_raw_u32_tgsm_dxil, sizeof(linalg_c1_raw_u32_tgsm_dxil), opts);
	check("c1-raw-u32-tgsm: succeeds on group_shared_raw_u32 float TGSM + i64 GEP index",
	      r.res == DXIL_SPV_SUCCESS);
	check("c1-raw-u32-tgsm: emits OpUConvert for i64 GEP index + TGSM load/store",
	      count_opcode(r.spirv, spv::OpUConvert) >= 1 &&
	      count_opcode(r.spirv, spv::OpCooperativeMatrixLoadKHR) == 1 &&
	      count_opcode(r.spirv, spv::OpCooperativeMatrixStoreKHR) == 2);
	check("c1-raw-u32-tgsm: spirv-val passes", validate_spirv("c1_raw_u32_tgsm", r.spirv));
}

static void test_warp_memory_fixture_reaches_deferred_339()
{
	CompileOptions opts;
	auto r = compile_fixture_ex(linalg_matrix_memory_dxil, sizeof(linalg_matrix_memory_dxil), opts);
	check("matrix-memory [Commit 1]: translates 325/332/323 and cleanly stops at deferred 339",
	      r.res != DXIL_SPV_SUCCESS && says(r.errors, "opcode 339 is not implemented yet"));
}

/* --- BD-549 negative legality checks --- */

static void test_bd549_negative_rules()
{
	CompileOptions opts;

	auto ps = compile_fixture_ex(linalg_neg_ps_stage_dxil, sizeof(linalg_neg_ps_stage_dxil), opts);
	check("BD-549 illegal stage (PS Wave 323): refused",
	      ps.res != DXIL_SPV_SUCCESS && says(ps.errors, "only legal in compute shaders"));

	auto tf = compile_fixture_ex(linalg_neg_thread_fill_dxil, sizeof(linalg_neg_thread_fill_dxil), opts);
	check("BD-549 Thread scope on 323 FillMatrix: refused",
	      tf.res != DXIL_SPV_SUCCESS && says(tf.errors, "scope 0 is not legal"));

	auto tlm = compile_fixture_ex(linalg_neg_thread_load_mem_dxil, sizeof(linalg_neg_thread_load_mem_dxil), opts);
	check("BD-549 Thread scope on 326 LoadFromMemory: refused",
	      tlm.res != DXIL_SPV_SUCCESS && says(tlm.errors, "scope 0 is not legal"));

	auto tsd = compile_fixture_ex(linalg_neg_thread_store_desc_dxil, sizeof(linalg_neg_thread_store_desc_dxil), opts);
	check("BD-549 Thread scope on 331 StoreToDescriptor: refused",
	      tsd.res != DXIL_SPV_SUCCESS && says(tsd.errors, "scope 0 is not legal"));

	CompileOptions no_coord_opts;
	no_coord_opts.get_coordinate = false;
	auto nc = compile_fixture_ex(linalg_matrix_basic_dxil, sizeof(linalg_matrix_basic_dxil), no_coord_opts);
	check("BD-549 missing get_coordinate option on 328: refused",
	      nc.res != DXIL_SPV_SUCCESS && says(nc.errors, "get_coordinate support"));

	auto ntl = compile_fixture_ex(linalg_neg_non_tgsm_load_dxil, sizeof(linalg_neg_non_tgsm_load_dxil), opts);
	check("BD-549 non-TGSM pointer on 326 LoadFromMemory: refused",
	      ntl.res != DXIL_SPV_SUCCESS && says(ntl.errors, "groupshared (addrspace 3)"));

	auto nts = compile_fixture_ex(linalg_neg_non_tgsm_store_dxil, sizeof(linalg_neg_non_tgsm_store_dxil), opts);
	check("BD-549 non-TGSM pointer on 332 StoreToMemory: refused",
	      nts.res != DXIL_SPV_SUCCESS && says(nts.errors, "groupshared (addrspace 3)"));

	auto srv = compile_fixture_ex(linalg_neg_srv_store_dxil, sizeof(linalg_neg_srv_store_dxil), opts);
	check("BD-549 SRV handle on 331 StoreToDescriptor: refused",
	      srv.res != DXIL_SPV_SUCCESS && says(srv.errors, "writable UAV"));

	auto optl = compile_fixture_ex(linalg_neg_tgsm_opt_layout_dxil, sizeof(linalg_neg_tgsm_opt_layout_dxil), opts);
	check("BD-549 MulOptimal layout on 326 LoadFromMemory: refused",
	      optl.res != DXIL_SPV_SUCCESS && says(optl.errors, "layout 2 is not legal"));
}

int main()
{
	g_spirv_val = getenv("DXIL_SPV_SPIRV_VAL");
	dxil_spv_begin_thread_allocator_context();

	test_options_are_reported();
	test_control_succeeds();
	test_illegal_scope();
	test_illegal_use();
	test_name_tuple_mismatch();
	test_no_target_type();
	test_bfloat16_option();
	test_option_off_keeps_the_old_refusal();

	test_matrix_basic_fixture();
	test_c1_memory_tg_and_optimal_layouts();
	test_c1_f16_and_int_conversions();
	test_c1_sub32_fill_normalization();
	test_c1_raw_u32_tgsm_roundtrip();
	test_warp_memory_fixture_reaches_deferred_339();
	test_bd549_negative_rules();

	dxil_spv_end_thread_allocator_context();

	printf("Total checks: %d, failures: %d (%s)\n", g_checks, g_fails,
	       (g_spirv_val && g_spirv_val[0]) ? "with spirv-val" : "no spirv-val");
	return g_fails == 0 ? 0 : 1;
}
