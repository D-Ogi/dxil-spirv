/* Copyright (c) 2026 the amdgpu-wddm fork of dxil-spirv
// Copyright (c) 2026 D-Ogi
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * Host tests for Shader Model 6.10 Linear Algebra matrix types, BD-549 legality validation,
 * and full opcode suite (322..342: Wave/ThreadGroup and Thread-scope operations).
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
	bool coopmat_conversions = true;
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

			if (opts.get_coordinate || opts.coopmat_conversions)
			{
				dxil_spv_option_cooperative_matrix_maintenance1_support option = {
					{ DXIL_SPV_OPTION_COOPERATIVE_MATRIX_MAINTENANCE_1_SUPPORT },
					DXIL_SPV_TRUE,
					opts.coopmat_conversions ? DXIL_SPV_TRUE : DXIL_SPV_FALSE,
					DXIL_SPV_TRUE,
					opts.get_coordinate ? DXIL_SPV_TRUE : DXIL_SPV_FALSE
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

static unsigned count_decoration(const std::vector<uint32_t> &words, spv::Decoration dec)
{
	unsigned count = 0;
	for (size_t i = 5; i < words.size(); )
	{
		uint32_t word_count = words[i] >> 16;
		uint32_t opcode = words[i] & 0xffffu;
		if (word_count == 0 || i + word_count > words.size())
			break;
		if (opcode == uint32_t(spv::OpDecorate) && word_count >= 3 && words[i + 2] == uint32_t(dec))
			++count;
		i += word_count;
	}
	return count;
}

static std::vector<uint32_t> muladd_operand_masks(const std::vector<uint32_t> &words)
{
	std::vector<uint32_t> masks;
	for (size_t i = 5; i < words.size(); )
	{
		uint32_t word_count = words[i] >> 16;
		uint32_t opcode = words[i] & 0xffffu;
		if (word_count == 0 || i + word_count > words.size())
			break;
		if (opcode == uint32_t(spv::OpCooperativeMatrixMulAddKHR))
			masks.push_back(word_count >= 7 ? words[i + 6] : 0u);
		i += word_count;
	}
	return masks;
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

static void test_matrix_memory_fixture()
{
	CompileOptions ssbo_opts;
	auto ssbo = compile_fixture_ex(linalg_matrix_memory_dxil, sizeof(linalg_matrix_memory_dxil), ssbo_opts);
	check("matrix-memory [SSBO]: succeeds end-to-end (325/332/323/339/326/331/324/338)",
	      ssbo.res == DXIL_SPV_SUCCESS);
	check("matrix-memory [SSBO]: emits OpAtomicFAddEXT + GetCoordinateEXT + LoopMerge",
	      has_extension(ssbo.spirv, "SPV_EXT_shader_atomic_float_add") &&
	      has_capability(ssbo.spirv, spv::CapabilityAtomicFloat32AddEXT) &&
	      has_capability(ssbo.spirv, spv::CapabilityCooperativeMatrixGetCoordinateEXT) &&
	      count_opcode(ssbo.spirv, spv::OpAtomicFAddEXT) == 2 &&
	      count_opcode(ssbo.spirv, spv::OpLoopMerge) == 2);
	check("matrix-memory [SSBO]: spirv-val passes", validate_spirv("mem_ssbo", ssbo.spirv));

	CompileOptions bda_opts;
	bda_opts.use_bda = true;
	auto bda = compile_fixture_ex(linalg_matrix_memory_dxil, sizeof(linalg_matrix_memory_dxil), bda_opts);
	check("matrix-memory [BDA]: succeeds end-to-end", bda.res == DXIL_SPV_SUCCESS);
	check("matrix-memory [BDA]: emits PhysicalStorageBufferAddresses + OpAtomicFAddEXT",
	      has_capability(bda.spirv, spv::CapabilityPhysicalStorageBufferAddresses) &&
	      count_opcode(bda.spirv, spv::OpAtomicFAddEXT) == 2);
	check("matrix-memory [BDA]: spirv-val passes", validate_spirv("mem_bda", bda.spirv));

	CompileOptions no_coord_opts;
	no_coord_opts.get_coordinate = false;
	auto nc = compile_fixture_ex(linalg_matrix_memory_dxil, sizeof(linalg_matrix_memory_dxil), no_coord_opts);
	check("BD-549 339 missing get_coordinate option: refused",
	      nc.res != DXIL_SPV_SUCCESS && says(nc.errors, "get_coordinate support"));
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

/* --- Commit 2 positive and negative tests (322, 324, 334, 335) --- */

static void test_matrix_multiply_fixture()
{
	CompileOptions ssbo_opts;
	auto ssbo = compile_fixture_ex(linalg_matrix_multiply_dxil, sizeof(linalg_matrix_multiply_dxil), ssbo_opts);
	check("matrix-multiply [SSBO]: succeeds", ssbo.res == DXIL_SPV_SUCCESS);
	auto ssbo_masks = muladd_operand_masks(ssbo.spirv);
	check("matrix-multiply [SSBO]: emits 334+322 MulAdd (mask 0) and 335 OpFAdd",
	      ssbo_masks.size() == 2 && ssbo_masks[0] == 0u && ssbo_masks[1] == 0u &&
	      count_opcode(ssbo.spirv, spv::OpFAdd) >= 1 &&
	      count_opcode(ssbo.spirv, spv::OpConstantNull) >= 1 &&
	      count_opcode(ssbo.spirv, spv::OpCooperativeMatrixStoreKHR) == 1);
	check("matrix-multiply [SSBO]: spirv-val passes", validate_spirv("mul_ssbo", ssbo.spirv));

	CompileOptions bda_opts;
	bda_opts.use_bda = true;
	auto bda = compile_fixture_ex(linalg_matrix_multiply_dxil, sizeof(linalg_matrix_multiply_dxil), bda_opts);
	check("matrix-multiply [BDA]: succeeds", bda.res == DXIL_SPV_SUCCESS);
	check("matrix-multiply [BDA]: emits PhysicalStorageBufferAddresses + MulAdd",
	      has_capability(bda.spirv, spv::CapabilityPhysicalStorageBufferAddresses) &&
	      count_opcode(bda.spirv, spv::OpCooperativeMatrixMulAddKHR) == 2);
	check("matrix-multiply [BDA]: spirv-val passes", validate_spirv("mul_bda", bda.spirv));
}

static void test_c2_mul_signed_unsigned_and_float()
{
	const uint32_t kAllSignedMask =
	    spv::CooperativeMatrixOperandsMatrixASignedComponentsKHRMask |
	    spv::CooperativeMatrixOperandsMatrixBSignedComponentsKHRMask |
	    spv::CooperativeMatrixOperandsMatrixCSignedComponentsKHRMask |
	    spv::CooperativeMatrixOperandsMatrixResultSignedComponentsKHRMask;

	CompileOptions opts;
	auto si8 = compile_fixture_ex(linalg_c2_mul_signed_i8_dxil, sizeof(linalg_c2_mul_signed_i8_dxil), opts);
	check("c2-mul-signed-i8: succeeds", si8.res == DXIL_SPV_SUCCESS);
	auto si8_masks = muladd_operand_masks(si8.spirv);
	check("c2-mul-signed-i8: sets all 4 signed component mask bits (0xF)",
	      si8_masks.size() == 2 && si8_masks[0] == kAllSignedMask && si8_masks[1] == kAllSignedMask);
	check("c2-mul-signed-i8: spirv-val passes", validate_spirv("c2_mul_i8", si8.spirv));

	auto u8 = compile_fixture_ex(linalg_c2_mul_unsigned_u8_dxil, sizeof(linalg_c2_mul_unsigned_u8_dxil), opts);
	check("c2-mul-unsigned-u8: succeeds", u8.res == DXIL_SPV_SUCCESS);
	auto u8_masks = muladd_operand_masks(u8.spirv);
	check("c2-mul-unsigned-u8: omits signed mask bits (0)",
	      u8_masks.size() == 2 && u8_masks[0] == 0u && u8_masks[1] == 0u);
	check("c2-mul-unsigned-u8: spirv-val passes", validate_spirv("c2_mul_u8", u8.spirv));

	CompileOptions bf16_opts;
	bf16_opts.bfloat16 = true;
	auto f16_bf16 = compile_fixture_ex(linalg_c2_mul_f16_bf16_dxil, sizeof(linalg_c2_mul_f16_bf16_dxil), bf16_opts);
	check("c2-mul-f16-bf16: succeeds", f16_bf16.res == DXIL_SPV_SUCCESS);
	auto f_masks = muladd_operand_masks(f16_bf16.spirv);
	check("c2-mul-f16-bf16: emits F16+BF16 MulAdd with mask 0 and BFloat16CooperativeMatrixKHR",
	      f_masks.size() == 2 && f_masks[0] == 0u && f_masks[1] == 0u &&
	      has_capability(f16_bf16.spirv, spv::CapabilityBFloat16CooperativeMatrixKHR));
	check("c2-mul-f16-bf16: spirv-val passes", validate_spirv("c2_mul_f16_bf16", f16_bf16.spirv));
}

static void test_c2_copy_convert_fast_and_fallback()
{
	CompileOptions fast_opts;
	fast_opts.bfloat16 = true;
	fast_opts.coopmat_conversions = true;
	auto fast = compile_fixture_ex(linalg_c2_convert_fast_dxil, sizeof(linalg_c2_convert_fast_dxil), fast_opts);
	check("c2-convert [coopmat1.conversions=true]: succeeds", fast.res == DXIL_SPV_SUCCESS);
	check("c2-convert [coopmat1.conversions=true]: uses register ConvertUseEXT + TransposeEXT without LDS",
	      has_capability(fast.spirv, spv::CapabilityCooperativeMatrixConversionsEXT) &&
	      count_opcode(fast.spirv, spv::OpCooperativeMatrixConvertUseEXT) >= 4 &&
	      count_decoration(fast.spirv, spv::DecorationCooperativeMatrixTransposeEXT) == 2 &&
	      count_opcode(fast.spirv, spv::OpFConvert) >= 3 &&
	      count_opcode(fast.spirv, spv::OpConvertSToF) >= 2 &&
	      count_opcode(fast.spirv, spv::OpUConvert) >= 1 &&
	      count_opcode(fast.spirv, spv::OpBitcast) >= 1 &&
	      count_opcode(fast.spirv, spv::OpControlBarrier) == 0);
	check("c2-convert [coopmat1.conversions=true]: spirv-val passes", validate_spirv("c2_conv_fast", fast.spirv));

	CompileOptions lds_opts;
	lds_opts.bfloat16 = true;
	lds_opts.coopmat_conversions = false;
	auto lds = compile_fixture_ex(linalg_c2_convert_fast_dxil, sizeof(linalg_c2_convert_fast_dxil), lds_opts);
	check("c2-convert [coopmat1.conversions=false]: succeeds via LDS fallback", lds.res == DXIL_SPV_SUCCESS);
	check("c2-convert [coopmat1.conversions=false]: emits LDS barriers and zero ConvertUseEXT/TransposeEXT",
	      !has_capability(lds.spirv, spv::CapabilityCooperativeMatrixConversionsEXT) &&
	      count_opcode(lds.spirv, spv::OpCooperativeMatrixConvertUseEXT) == 0 &&
	      count_decoration(lds.spirv, spv::DecorationCooperativeMatrixTransposeEXT) == 0 &&
	      count_opcode(lds.spirv, spv::OpControlBarrier) >= 16);
	check("c2-convert [coopmat1.conversions=false]: spirv-val passes", validate_spirv("c2_conv_lds_fb", lds.spirv));
}

static void test_c2_copy_convert_lds_transpose()
{
	CompileOptions opts;
	opts.coopmat_conversions = true;
	auto r = compile_fixture_ex(linalg_c2_convert_lds_transpose_dxil, sizeof(linalg_c2_convert_lds_transpose_dxil), opts);
	check("c2-convert-lds-transpose: succeeds for Wave A->B, Wave Acc[I8]->Acc[F32], and TG A->B",
	      r.res == DXIL_SPV_SUCCESS);
	check("c2-convert-lds-transpose: emits LDS barriers, loads/stores, and I8->F32 OpConvertSToF",
	      count_opcode(r.spirv, spv::OpControlBarrier) == 6 &&
	      count_opcode(r.spirv, spv::OpCooperativeMatrixLoadKHR) == 3 &&
	      count_opcode(r.spirv, spv::OpCooperativeMatrixStoreKHR) == 6 &&
	      count_opcode(r.spirv, spv::OpConvertSToF) >= 1 &&
	      count_decoration(r.spirv, spv::DecorationCooperativeMatrixTransposeEXT) == 0);
	check("c2-convert-lds-transpose: spirv-val passes", validate_spirv("c2_conv_lds_t", r.spirv));
}

static void test_c2_accumulate()
{
	CompileOptions fast_opts;
	fast_opts.bfloat16 = true;
	fast_opts.coopmat_conversions = true;
	auto fast = compile_fixture_ex(linalg_c2_accumulate_dxil, sizeof(linalg_c2_accumulate_dxil), fast_opts);
	check("c2-accumulate [conversions=true]: succeeds for float, int, mixed, and BF16", fast.res == DXIL_SPV_SUCCESS);
	check("c2-accumulate [conversions=true]: emits OpFAdd, OpIAdd, and zero LDS barriers",
	      count_opcode(fast.spirv, spv::OpFAdd) == 3 &&
	      count_opcode(fast.spirv, spv::OpIAdd) == 2 &&
	      count_opcode(fast.spirv, spv::OpControlBarrier) == 0);
	check("c2-accumulate [conversions=true]: spirv-val passes", validate_spirv("c2_acc_fast", fast.spirv));

	CompileOptions lds_opts;
	lds_opts.bfloat16 = true;
	lds_opts.coopmat_conversions = false;
	auto lds = compile_fixture_ex(linalg_c2_accumulate_dxil, sizeof(linalg_c2_accumulate_dxil), lds_opts);
	check("c2-accumulate [conversions=false]: succeeds via LDS fallback", lds.res == DXIL_SPV_SUCCESS);
	check("c2-accumulate [conversions=false]: emits OpFAdd, OpIAdd, and LDS barriers",
	      count_opcode(lds.spirv, spv::OpFAdd) == 3 &&
	      count_opcode(lds.spirv, spv::OpIAdd) == 2 &&
	      count_opcode(lds.spirv, spv::OpControlBarrier) >= 10);
	check("c2-accumulate [conversions=false]: spirv-val passes", validate_spirv("c2_acc_lds", lds.spirv));
}

static void test_c2_negative_rules()
{
	CompileOptions opts;

	auto acc2 = compile_fixture_ex(linalg_neg_c2_acc_plus_acc_dxil, sizeof(linalg_neg_c2_acc_plus_acc_dxil), opts);
	check("BD-549 335 MatrixAccumulate with rhs.use == Acc: refused",
	      acc2.res != DXIL_SPV_SUCCESS && says(acc2.errors, "use 2 is not legal"));

	auto kmis = compile_fixture_ex(linalg_neg_c2_mul_k_mismatch_dxil, sizeof(linalg_neg_c2_mul_k_mismatch_dxil), opts);
	check("BD-549 334 MatrixMultiply A.cols != B.rows: refused",
	      kmis.res != DXIL_SPV_SUCCESS && says(kmis.errors, "inner dimension mismatch"));

	auto smis = compile_fixture_ex(linalg_neg_c2_scope_mismatch_dxil, sizeof(linalg_neg_c2_scope_mismatch_dxil), opts);
	check("BD-549 322 MatrixMultiplyAccumulate Wave vs ThreadGroup scope mismatch: refused",
	      smis.res != DXIL_SPV_SUCCESS && says(smis.errors, "mismatched matrix scopes"));

	auto tdim = compile_fixture_ex(linalg_neg_c2_convert_transpose_dim_dxil, sizeof(linalg_neg_c2_convert_transpose_dim_dxil), opts);
	check("BD-549 324 CopyConvertMatrix transpose dim mismatch: refused",
	      tdim.res != DXIL_SPV_SUCCESS && says(tdim.errors, "transposed destination shape"));
}

/* --- Commit 3 positive and negative tests (325[Thread], 336..342) --- */

static void test_vector_ops_fixture()
{
	CompileOptions ssbo_opts;
	auto ssbo = compile_fixture_ex(linalg_vector_ops_dxil, sizeof(linalg_vector_ops_dxil), ssbo_opts);
	check("vector-ops [SSBO]: succeeds end-to-end (325[Thread]/336/337/341/340/338[Thread]/342)",
	      ssbo.res == DXIL_SPV_SUCCESS);
	check("vector-ops [SSBO]: zero OpTypeCooperativeMatrixKHR (no ScopeInvocation) + OpAtomicFAddEXT",
	      count_opcode(ssbo.spirv, spv::OpTypeCooperativeMatrixKHR) == 0 &&
	      has_capability(ssbo.spirv, spv::CapabilityAtomicFloat32AddEXT) &&
	      count_opcode(ssbo.spirv, spv::OpAtomicFAddEXT) == 20 &&
	      count_opcode(ssbo.spirv, spv::OpConvertFToS) == 4);
	check("vector-ops [SSBO]: spirv-val passes", validate_spirv("vec_ssbo", ssbo.spirv));

	CompileOptions bda_opts;
	bda_opts.use_bda = true;
	auto bda = compile_fixture_ex(linalg_vector_ops_dxil, sizeof(linalg_vector_ops_dxil), bda_opts);
	check("vector-ops [BDA]: succeeds end-to-end", bda.res == DXIL_SPV_SUCCESS);
	check("vector-ops [BDA]: zero OpTypeCooperativeMatrixKHR + PhysicalStorageBufferAddresses",
	      count_opcode(bda.spirv, spv::OpTypeCooperativeMatrixKHR) == 0 &&
	      has_capability(bda.spirv, spv::CapabilityPhysicalStorageBufferAddresses) &&
	      count_opcode(bda.spirv, spv::OpAtomicFAddEXT) == 20);
	check("vector-ops [BDA]: spirv-val passes", validate_spirv("vec_bda", bda.spirv));
}

static void test_c3_pixel_thread_ops()
{
	CompileOptions ssbo_opts;
	auto ssbo = compile_fixture_ex(linalg_c3_pixel_thread_ops_dxil, sizeof(linalg_c3_pixel_thread_ops_dxil), ssbo_opts);
	check("c3-pixel-thread-ops [SSBO]: Pixel Shader thread-scope ops succeed", ssbo.res == DXIL_SPV_SUCCESS);
	check("c3-pixel-thread-ops [SSBO]: zero coopmat + OpAtomicFAddEXT + OpAtomicIAdd",
	      count_opcode(ssbo.spirv, spv::OpTypeCooperativeMatrixKHR) == 0 &&
	      count_opcode(ssbo.spirv, spv::OpAtomicFAddEXT) == 16 &&
	      count_opcode(ssbo.spirv, spv::OpAtomicIAdd) == 4);
	check("c3-pixel-thread-ops [SSBO]: spirv-val passes", validate_spirv("c3_ps_ssbo", ssbo.spirv));

	CompileOptions bda_opts;
	bda_opts.use_bda = true;
	auto bda = compile_fixture_ex(linalg_c3_pixel_thread_ops_dxil, sizeof(linalg_c3_pixel_thread_ops_dxil), bda_opts);
	check("c3-pixel-thread-ops [BDA]: Pixel Shader thread-scope ops succeed", bda.res == DXIL_SPV_SUCCESS);
	check("c3-pixel-thread-ops [BDA]: spirv-val passes", validate_spirv("c3_ps_bda", bda.spirv));
}

static void test_c3_packed_convert_and_longvec()
{
	CompileOptions bf_opts;
	bf_opts.bfloat16 = true;
	auto ssbo = compile_fixture_ex(linalg_c3_packed_convert_and_matvec_dxil,
	                               sizeof(linalg_c3_packed_convert_and_matvec_dxil), bf_opts);
	check("c3-packed-longvec [SSBO, bf16=true]: succeeds", ssbo.res == DXIL_SPV_SUCCESS);
	check("c3-packed-longvec [SSBO]: emits LongVectorEXT, BFloat16TypeKHR, 2D LoopMerge (10x8), OpAtomicFAddEXT, OpAtomicIAdd",
	      has_capability(ssbo.spirv, spv::CapabilityLongVectorEXT) &&
	      has_capability(ssbo.spirv, spv::CapabilityBFloat16TypeKHR) &&
	      count_opcode(ssbo.spirv, spv::OpLoopMerge) == 2 &&
	      count_opcode(ssbo.spirv, spv::OpAtomicFAddEXT) == 1 &&
	      count_opcode(ssbo.spirv, spv::OpAtomicIAdd) == 8);
	check("c3-packed-longvec [SSBO]: spirv-val passes", validate_spirv("c3_pack_ssbo", ssbo.spirv));

	bf_opts.use_bda = true;
	auto bda = compile_fixture_ex(linalg_c3_packed_convert_and_matvec_dxil,
	                              sizeof(linalg_c3_packed_convert_and_matvec_dxil), bf_opts);
	check("c3-packed-longvec [BDA, bf16=true]: succeeds", bda.res == DXIL_SPV_SUCCESS);
	check("c3-packed-longvec [BDA]: spirv-val passes", validate_spirv("c3_pack_bda", bda.spirv));

	CompileOptions no_bf_opts;
	no_bf_opts.bfloat16 = false;
	auto nobf = compile_fixture_ex(linalg_c3_packed_convert_and_matvec_dxil,
	                               sizeof(linalg_c3_packed_convert_and_matvec_dxil), no_bf_opts);
	check("c3-packed-longvec [bf16=false]: 341 BFloat16 refused cleanly",
	      nobf.res != DXIL_SPV_SUCCESS && says(nobf.errors, "BFLOAT16"));
}

static void test_c3_wave_atomic_raw_u32()
{
	CompileOptions opts;
	auto r = compile_fixture_ex(linalg_c3_wave_atomic_raw_u32_dxil,
	                            sizeof(linalg_c3_wave_atomic_raw_u32_dxil), opts);
	check("c3-wave-atomic-raw-u32: succeeds (339 F32 CAS on group_shared_raw_u32 + 338 I32 OpAtomicIAdd)",
	      r.res == DXIL_SPV_SUCCESS);
	check("c3-wave-atomic-raw-u32: emits OpAtomicCompareExchange + OpAtomicIAdd",
	      count_opcode(r.spirv, spv::OpAtomicCompareExchange) == 1 &&
	      count_opcode(r.spirv, spv::OpAtomicIAdd) >= 2);
	check("c3-wave-atomic-raw-u32: spirv-val passes", validate_spirv("c3_wave_raw32", r.spirv));
}

static void test_c3_f16_matvec()
{
	CompileOptions n16;
	n16.min_precision_native_16bit = true;
	auto r1 = compile_fixture_ex(linalg_c3_f16_matvec_dxil, sizeof(linalg_c3_f16_matvec_dxil), n16);
	check("c3-f16-matvec [native16=true]: succeeds", r1.res == DXIL_SPV_SUCCESS);
	check("c3-f16-matvec [native16=true]: spirv-val passes", validate_spirv("c3_f16_n16", r1.spirv));

	CompileOptions e16;
	e16.min_precision_native_16bit = false;
	auto r2 = compile_fixture_ex(linalg_c3_f16_matvec_dxil, sizeof(linalg_c3_f16_matvec_dxil), e16);
	check("c3-f16-matvec [native16=false]: succeeds", r2.res == DXIL_SPV_SUCCESS);
	check("c3-f16-matvec [native16=false]: spirv-val passes", validate_spirv("c3_f16_e16", r2.spirv));
}

static void test_c3_negative_rules()
{
	CompileOptions opts;

	auto s = compile_fixture_ex(linalg_neg_c3_thread_338_stride_dxil, sizeof(linalg_neg_c3_thread_338_stride_dxil), opts);
	check("BD-549 338[Thread] non-zero byteStride: refused",
	      s.res != DXIL_SPV_SUCCESS && says(s.errors, "byteStride == 0"));

	auto l = compile_fixture_ex(linalg_neg_c3_thread_338_layout_dxil, sizeof(linalg_neg_c3_thread_338_layout_dxil), opts);
	check("BD-549 338[Thread] RowMajor layout (must be OuterProductOptimal): refused",
	      l.res != DXIL_SPV_SUCCESS && says(l.errors, "layout 0 is not legal"));

	auto uav = compile_fixture_ex(linalg_neg_c3_thread_325_uav_dxil, sizeof(linalg_neg_c3_thread_325_uav_dxil), opts);
	check("BD-549 325[Thread] writable UAV (must be SRV): refused",
	      uav.res != DXIL_SPV_SUCCESS && says(uav.errors, "read-only SRV"));

	auto ub = compile_fixture_ex(linalg_neg_c3_thread_325_use_b_dxil, sizeof(linalg_neg_c3_thread_325_use_b_dxil), opts);
	check("BD-549 325[Thread] use == B (must be A): refused",
	      ub.res != DXIL_SPV_SUCCESS && says(ub.errors, "requires use A"));

	auto i8 = compile_fixture_ex(linalg_neg_c3_wave_338_i8_dxil, sizeof(linalg_neg_c3_wave_338_i8_dxil), opts);
	check("BD-549 338[Wave] unsupported atomic component I8: refused",
	      i8.res != DXIL_SPV_SUCCESS && says(i8.errors, "does not support atomic accumulate"));

	auto cl = compile_fixture_ex(linalg_neg_c3_convert_len_dxil, sizeof(linalg_neg_c3_convert_len_dxil), opts);
	check("BD-549 341 Convert logical element count mismatch: refused",
	      cl.res != DXIL_SPV_SUCCESS && says(cl.errors, "incompatible vector types or logical counts"));

	auto ol = compile_fixture_ex(linalg_neg_c3_thread_325_outer_layout_dxil,
	                             sizeof(linalg_neg_c3_thread_325_outer_layout_dxil), opts);
	check("BD-549 325[Thread] OuterProductOptimal layout (4): refused",
	      ol.res != DXIL_SPV_SUCCESS && says(ol.errors, "layout 4 is not legal"));

	auto vs = compile_fixture_ex(linalg_neg_c3_vs_wave_338_dxil, sizeof(linalg_neg_c3_vs_wave_338_dxil), opts);
	check("BD-549 Vertex Shader Wave-scope operation: refused",
	      vs.res != DXIL_SPV_SUCCESS && says(vs.errors, "only legal in compute shaders"));

	auto r4 = compile_fixture_ex(linalg_neg_c3_raw_u32_vec4_tgsm_dxil,
	                             sizeof(linalg_neg_c3_raw_u32_vec4_tgsm_dxil), opts);
	check("BD-549 339 raw-u32 groupshared float4 (non-scalar u32): refused",
	      r4.res != DXIL_SPV_SUCCESS && says(r4.errors, "scalar u32"));
}

static void test_c3_indexed_ssbo_338()
{
	CompileOptions opts;
	auto r = compile_fixture_ex(linalg_c3_indexed_ssbo_338_dxil, sizeof(linalg_c3_indexed_ssbo_338_dxil), opts);
	check("c3-indexed-ssbo-338 [SSBO]: Wave + Thread 10x8 338 on indexed SSBO succeeds",
	      r.res == DXIL_SPV_SUCCESS);
	check("c3-indexed-ssbo-338 [SSBO]: uses VariablePointersStorageBuffer with zero OpPtrAccessChain",
	      has_capability(r.spirv, spv::CapabilityVariablePointersStorageBuffer) &&
	      count_opcode(r.spirv, spv::OpPtrAccessChain) == 0 &&
	      count_opcode(r.spirv, spv::OpAtomicFAddEXT) == 2);
	check("c3-indexed-ssbo-338 [SSBO]: spirv-val passes", validate_spirv("c3_idx_ssbo_338", r.spirv));
}

static void test_c3_large_matvec_loop()
{
	CompileOptions ssbo_opts;
	auto ssbo = compile_fixture_ex(linalg_c3_large_matvec_16x16_dxil,
	                               sizeof(linalg_c3_large_matvec_16x16_dxil), ssbo_opts);
	check("c3-large-matvec-16x16 [SSBO]: 336/337 loop helper succeeds", ssbo.res == DXIL_SPV_SUCCESS);
	check("c3-large-matvec-16x16 [SSBO]: emits 2D structured loops (>=4 OpLoopMerge) and LongVectorEXT",
	      has_capability(ssbo.spirv, spv::CapabilityLongVectorEXT) &&
	      count_opcode(ssbo.spirv, spv::OpLoopMerge) >= 4 &&
	      count_opcode(ssbo.spirv, spv::OpPtrAccessChain) == 0);
	check("c3-large-matvec-16x16 [SSBO]: spirv-val passes", validate_spirv("c3_mv16_ssbo", ssbo.spirv));

	CompileOptions bda_opts;
	bda_opts.use_bda = true;
	auto bda = compile_fixture_ex(linalg_c3_large_matvec_16x16_dxil,
	                              sizeof(linalg_c3_large_matvec_16x16_dxil), bda_opts);
	check("c3-large-matvec-16x16 [BDA]: 336/337 loop helper succeeds", bda.res == DXIL_SPV_SUCCESS);
	check("c3-large-matvec-16x16 [BDA]: emits 2D structured loops (>=4 OpLoopMerge) and PhysicalStorageBufferAddresses",
	      has_capability(bda.spirv, spv::CapabilityPhysicalStorageBufferAddresses) &&
	      count_opcode(bda.spirv, spv::OpLoopMerge) >= 4);
	check("c3-large-matvec-16x16 [BDA]: spirv-val passes", validate_spirv("c3_mv16_bda", bda.spirv));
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
	test_matrix_memory_fixture();
	test_bd549_negative_rules();

	test_matrix_multiply_fixture();
	test_c2_mul_signed_unsigned_and_float();
	test_c2_copy_convert_fast_and_fallback();
	test_c2_copy_convert_lds_transpose();
	test_c2_accumulate();
	test_c2_negative_rules();

	test_vector_ops_fixture();
	test_c3_pixel_thread_ops();
	test_c3_packed_convert_and_longvec();
	test_c3_wave_atomic_raw_u32();
	test_c3_f16_matvec();
	test_c3_indexed_ssbo_338();
	test_c3_large_matvec_loop();
	test_c3_negative_rules();

	dxil_spv_end_thread_allocator_context();

	printf("Total checks: %d, failures: %d (%s)\n", g_checks, g_fails,
	       (g_spirv_val && g_spirv_val[0]) ? "with spirv-val" : "no spirv-val");
	return g_fails == 0 ? 0 : 1;
}
