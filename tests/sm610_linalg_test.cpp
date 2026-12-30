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
#include "sm610_linalg_dot_fp8_fixture.h"
#include "sm610_linalg_conformance_fixture.h"
#include "GLSL.std.450.h"
#include "spirv.hpp"

#include "cast.hpp"
#include "cfg_structurizer.hpp"
#include "context.hpp"
#include "dxil_converter.hpp"
#include "dxil_parser.hpp"
#include "function.hpp"
#include "instruction.hpp"
#include "llvm_bitcode_parser.hpp"
#include "module.hpp"
#include "node_pool.hpp"
#include "spirv_module.hpp"
#include "type.hpp"
#include "value.hpp"

#include <chrono>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <unordered_map>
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
	bool shader_i8_dot = false;
	bool mixed_dot_fp16_fp32 = false;
	bool mixed_dot_fp16_fp16 = false;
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
	if (d3d->register_space == UINT32_MAX && d3d->register_index == UINT32_MAX)
	{
		vk->buffer_binding.set = 1;
		vk->buffer_binding.binding = 0;
		vk->buffer_binding.bindless.use_heap = DXIL_SPV_TRUE;
		vk->buffer_binding.bindless.heap_root_offset = 0;
		vk->buffer_binding.descriptor_type = DXIL_SPV_VULKAN_DESCRIPTOR_TYPE_SSBO;
		return DXIL_SPV_TRUE;
	}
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

			if (opts.shader_i8_dot)
			{
				dxil_spv_option_shader_i8_dot option = {
					{ DXIL_SPV_OPTION_SHADER_I8_DOT }, DXIL_SPV_TRUE
				};
				dxil_spv_converter_add_option(converter, &option.base);
			}

			if (opts.mixed_dot_fp16_fp32 || opts.mixed_dot_fp16_fp16)
			{
				dxil_spv_option_mixed_float_dot_product option = {
					{ DXIL_SPV_OPTION_MIXED_FLOAT_DOT_PRODUCT },
					opts.mixed_dot_fp16_fp32 ? DXIL_SPV_TRUE : DXIL_SPV_FALSE,
					opts.mixed_dot_fp16_fp16 ? DXIL_SPV_TRUE : DXIL_SPV_FALSE,
					{ DXIL_SPV_FALSE, DXIL_SPV_FALSE, DXIL_SPV_FALSE }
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

static unsigned count_glsl_ext_inst(const std::vector<uint32_t> &words, uint32_t ext_op)
{
	uint32_t glsl_id = 0;
	for (size_t i = 5; i < words.size(); )
	{
		uint32_t word_count = words[i] >> 16;
		uint32_t opcode = words[i] & 0xffffu;
		if (word_count == 0 || i + word_count > words.size())
			break;
		if (opcode == uint32_t(spv::OpExtInstImport) && word_count >= 3)
		{
			const char *name = reinterpret_cast<const char *>(&words[i + 2]);
			if (strcmp(name, "GLSL.std.450") == 0)
				glsl_id = words[i + 1];
		}
		i += word_count;
	}
	if (!glsl_id)
		return 0;

	unsigned count = 0;
	for (size_t i = 5; i < words.size(); )
	{
		uint32_t word_count = words[i] >> 16;
		uint32_t opcode = words[i] & 0xffffu;
		if (word_count == 0 || i + word_count > words.size())
			break;
		if (opcode == uint32_t(spv::OpExtInst) && word_count >= 5 &&
		    words[i + 3] == glsl_id && words[i + 4] == ext_op)
		{
			++count;
		}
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

static bool has_float8_type(const std::vector<uint32_t> &words)
{
	for (size_t i = 5; i < words.size(); )
	{
		uint32_t word_count = words[i] >> 16;
		uint32_t opcode = words[i] & 0xffffu;
		if (word_count == 0 || i + word_count > words.size())
			break;
		if (opcode == uint32_t(spv::OpTypeFloat) && word_count >= 3 && words[i + 2] == 8u)
			return true;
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
	      count_opcode(ssbo.spirv, spv::OpCooperativeMatrixLengthKHR) == 3 &&
	      count_opcode(ssbo.spirv, spv::OpCooperativeMatrixGetCoordinateEXT) == 1 &&
	      count_opcode(ssbo.spirv, spv::OpULessThan) == 2 &&
	      count_opcode(ssbo.spirv, spv::OpSelect) == 4 &&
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
	      count_opcode(ssbo.spirv, spv::OpCooperativeMatrixLengthKHR) >= 1 &&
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

/* --- Hardware dot-product MatVec and ALU FP8 unit tests --- */

static uint32_t alu_find_umsb_u32(uint32_t x)
{
	if (x == 0)
		return 0xffffffffu;
	uint32_t bit = 31;
	while ((x & (1u << bit)) == 0)
		bit--;
	return bit;
}

static uint16_t alu_fp8_e4m3fn_to_f16(uint8_t byte_val)
{
	uint32_t v = byte_val;
	uint32_t sign_h = (v & 0x80u) << 8;
	uint32_t abs8 = v & 0x7fu;
	uint32_t exp8 = abs8 >> 3;
	uint32_t mant8 = abs8 & 7u;
	uint32_t norm_body = ((exp8 + 8u) << 10) | (mant8 << 7);
	uint32_t lead = alu_find_umsb_u32(mant8);
	uint32_t sub_nz = ((lead + 6u) << 10) | ((mant8 << (10u - lead)) & 0x3ffu);
	uint32_t sub_body = (mant8 == 0u) ? 0u : sub_nz;
	uint32_t fin_body = (exp8 == 0u) ? sub_body : norm_body;
	uint32_t body = (abs8 == 0x7fu) ? 0x7e00u : fin_body;
	return uint16_t(sign_h | body);
}

static uint16_t alu_fp8_e5m2_to_f16(uint8_t byte_val)
{
	return uint16_t(uint32_t(byte_val) << 8);
}

static uint8_t alu_f16_to_fp8_e5m2(uint16_t bits16)
{
	uint32_t bits = bits16;
	uint32_t sign = (bits >> 8) & 0x80u;
	uint32_t abs16 = bits & 0x7fffu;
	uint32_t q = abs16 >> 8;
	uint32_t rounded = (abs16 + 0x7fu + (q & 1u)) >> 8;
	uint32_t mag = (abs16 > 0x7c00u) ? 0x7eu : ((abs16 == 0x7c00u) ? 0x7cu : rounded);
	return uint8_t(sign | mag);
}

static uint8_t alu_f16_to_fp8_e4m3fn(uint16_t bits16)
{
	uint32_t bits = bits16;
	uint32_t sign = (bits >> 8) & 0x80u;
	uint32_t abs16 = bits & 0x7fffu;
	uint32_t exp16 = abs16 >> 10;
	uint32_t mant16 = abs16 & 0x3ffu;
	uint32_t raw = abs16 - 0x2000u;
	uint32_t nq = raw >> 7;
	uint32_t norm_res = (raw + 0x3fu + (nq & 1u)) >> 7;
	uint32_t sig = mant16 | 0x400u;
	uint32_t safe_shift = (exp16 < 5u || exp16 > 8u) ? 11u : (16u - exp16);
	uint32_t sq = sig >> safe_shift;
	uint32_t one_sh = 1u << safe_shift;
	uint32_t rem = sig & (one_sh - 1u);
	uint32_t half = one_sh >> 1;
	bool round_up = (rem > half) || (rem == half && (sq & 1u) != 0u);
	uint32_t sub_nz = sq + (round_up ? 1u : 0u);
	uint32_t sub_res = (abs16 <= 0x1400u) ? 0u : sub_nz;
	uint32_t fin_mag = (abs16 < 0x2400u) ? sub_res : norm_res;
	uint32_t mag = (abs16 > 0x5f40u) ? 0x7fu : fin_mag;
	return uint8_t(sign | mag);
}

static double f16_bits_to_double(uint16_t h)
{
	double sign = (h & 0x8000u) ? -1.0 : 1.0;
	uint32_t exp = (h >> 10) & 0x1fu;
	uint32_t mant = h & 0x3ffu;
	if (exp == 0x1fu)
		return mant == 0 ? sign * INFINITY : NAN;
	if (exp == 0)
		return sign * ldexp(double(mant), -24);
	return sign * ldexp(double(0x400u | mant), int(exp) - 25);
}

static double ref_fp8_to_double(uint8_t b, bool is_e5m2)
{
	double sign = (b & 0x80u) ? -1.0 : 1.0;
	uint32_t exp_bits = is_e5m2 ? 5u : 4u;
	uint32_t mant_bits = is_e5m2 ? 2u : 3u;
	int bias = is_e5m2 ? 15 : 7;
	uint32_t max_exp = (1u << exp_bits) - 1u;
	uint32_t mant_mask = (1u << mant_bits) - 1u;
	uint32_t exp = (b >> mant_bits) & max_exp;
	uint32_t mant = b & mant_mask;
	if (exp == max_exp)
	{
		if (is_e5m2)
			return mant == 0 ? sign * INFINITY : NAN;
		if (mant == mant_mask)
			return NAN;
	}
	if (exp == 0)
		return sign * ldexp(double(mant), 1 - bias - int(mant_bits));
	return sign * ldexp(double((1u << mant_bits) | mant), int(exp) - bias - int(mant_bits));
}

static uint8_t ref_f16_to_fp8_rtne(uint16_t h, bool is_e5m2)
{
	uint8_t sign = uint8_t((h >> 8) & 0x80u);
	double val = fabs(f16_bits_to_double(h));
	if (isnan(val))
		return uint8_t(sign | (is_e5m2 ? 0x7eu : 0x7fu));
	if (isinf(val))
		return uint8_t(sign | (is_e5m2 ? 0x7cu : 0x7fu));
	if (val == 0.0)
		return sign;

	/* Overflow threshold: halfway past max finite value. */
	if (!is_e5m2)
	{
		/* Max finite E4M3FN is 0x7E = 448.0 (even); next step is 480.0 -> midpoint 464.0 ties to 0x7E. */
		if (val > 464.0)
			return uint8_t(sign | 0x7fu);
	}
	else
	{
		/* Max finite E5M2 is 0x7B = 57344.0 (odd); next step is 65536.0 -> midpoint 61440.0 ties to Inf 0x7C. */
		if (val >= 61440.0)
			return uint8_t(sign | 0x7cu);
	}

	uint8_t max_fin = is_e5m2 ? 0x7bu : 0x7eu;
	uint8_t best = 0;
	double best_err = HUGE_VAL;
	for (uint32_t c = 0; c <= max_fin; c++)
	{
		double cv = ref_fp8_to_double(uint8_t(c), is_e5m2);
		double err = fabs(val - cv);
		if (err < best_err || (err == best_err && (best & 1u) != 0u && (c & 1u) == 0u))
		{
			best_err = err;
			best = uint8_t(c);
		}
	}
	return uint8_t(sign | best);
}

static void test_fp8_alu_reference_bit_exact()
{
	unsigned e4_dec_err = 0, e5_dec_err = 0;
	for (uint32_t b = 0; b < 256u; b++)
	{
		uint16_t h4 = alu_fp8_e4m3fn_to_f16(uint8_t(b));
		double got4 = f16_bits_to_double(h4);
		double exp4 = ref_fp8_to_double(uint8_t(b), false);
		bool sign_match4 = ((h4 >> 15) == (b >> 7));
		if (isnan(exp4))
		{
			if (!isnan(got4) || !sign_match4)
				e4_dec_err++;
		}
		else if (!(got4 == exp4 && sign_match4))
		{
			e4_dec_err++;
		}

		uint16_t h5 = alu_fp8_e5m2_to_f16(uint8_t(b));
		double got5 = f16_bits_to_double(h5);
		double exp5 = ref_fp8_to_double(uint8_t(b), true);
		bool sign_match5 = ((h5 >> 15) == (b >> 7));
		if (isnan(exp5))
		{
			if (!isnan(got5) || !sign_match5)
				e5_dec_err++;
		}
		else if (!(got5 == exp5 && sign_match5))
		{
			e5_dec_err++;
		}
	}
	check("fp8-alu: all 256 E4M3FN -> F16 values bit-exact (subnormals, 448.0, no Inf, qNaN)", e4_dec_err == 0);
	check("fp8-alu: all 256 E5M2 -> F16 values bit-exact (subnormals, Inf, NaN)", e5_dec_err == 0);

	unsigned e4_enc_err = 0, e5_enc_err = 0;
	for (uint32_t h = 0; h < 65536u; h++)
	{
		if (alu_f16_to_fp8_e4m3fn(uint16_t(h)) != ref_f16_to_fp8_rtne(uint16_t(h), false))
			e4_enc_err++;
		if (alu_f16_to_fp8_e5m2(uint16_t(h)) != ref_f16_to_fp8_rtne(uint16_t(h), true))
			e5_enc_err++;
	}
	check("fp8-alu: all 65536 F16 -> E4M3FN encodings bit-exact (RTNE, subnormals, 464.0 tie, overflow NaN)",
	      e4_enc_err == 0);
	check("fp8-alu: all 65536 F16 -> E5M2 encodings bit-exact (RTNE, subnormals, 61440.0 overflow Inf)",
	      e5_enc_err == 0);
}

static void test_hw_dot_int8_matvec()
{
	CompileOptions dot_on;
	dot_on.shader_i8_dot = true;

	auto i8_on = compile_fixture_ex(linalg_dot_i8_unrolled_dxil, sizeof(linalg_dot_i8_unrolled_dxil), dot_on);
	check("matvec-dot-i8 [unrolled, dot=on]: succeeds", i8_on.res == DXIL_SPV_SUCCESS);
	check("matvec-dot-i8 [unrolled, dot=on]: emits OpSDotKHR and SPV_KHR_integer_dot_product",
	      has_extension(i8_on.spirv, "SPV_KHR_integer_dot_product") &&
	      has_capability(i8_on.spirv, spv::CapabilityDotProductKHR) &&
	      has_capability(i8_on.spirv, spv::CapabilityDotProductInput4x8BitPackedKHR) &&
	      count_opcode(i8_on.spirv, spv::OpSDotKHR) == 32 &&
	      count_opcode(i8_on.spirv, spv::OpUDotKHR) == 0);
	check("matvec-dot-i8 [unrolled, dot=on]: spirv-val passes", validate_spirv("dot_i8_unr", i8_on.spirv));

	CompileOptions dot_off;
	dot_off.shader_i8_dot = false;
	auto i8_off = compile_fixture_ex(linalg_dot_i8_unrolled_dxil, sizeof(linalg_dot_i8_unrolled_dxil), dot_off);
	check("matvec-dot-i8 [unrolled, dot=off]: scalar fallback emits zero OpSDotKHR",
	      i8_off.res == DXIL_SPV_SUCCESS && count_opcode(i8_off.spirv, spv::OpSDotKHR) == 0);
	check("matvec-dot-i8 [unrolled, dot=off]: spirv-val passes", validate_spirv("dot_i8_off", i8_off.spirv));

	auto u8_on = compile_fixture_ex(linalg_dot_u8_unrolled_dxil, sizeof(linalg_dot_u8_unrolled_dxil), dot_on);
	check("matvec-dot-u8 [unrolled, dot=on]: emits OpUDotKHR with signed output",
	      u8_on.res == DXIL_SPV_SUCCESS &&
	      count_opcode(u8_on.spirv, spv::OpUDotKHR) == 32 &&
	      count_opcode(u8_on.spirv, spv::OpSDotKHR) == 0);
	check("matvec-dot-u8 [unrolled, dot=on]: spirv-val passes", validate_spirv("dot_u8_unr", u8_on.spirv));

	auto su8 = compile_fixture_ex(linalg_dot_su8_mixed_dxil, sizeof(linalg_dot_su8_mixed_dxil), dot_on);
	check("matvec-dot-su8 [mixed I8xU8 and U8xI8]: emits OpSUDotKHR",
	      su8.res == DXIL_SPV_SUCCESS &&
	      count_opcode(su8.spirv, spv::OpSUDotKHR) == 16 &&
	      count_opcode(su8.spirv, spv::OpSDotKHR) == 0 &&
	      count_opcode(su8.spirv, spv::OpUDotKHR) == 0);
	check("matvec-dot-su8 [mixed I8xU8 and U8xI8]: spirv-val passes", validate_spirv("dot_su8", su8.spirv));

	auto odd = compile_fixture_ex(linalg_dot_i8_odd_tail_dxil, sizeof(linalg_dot_i8_odd_tail_dxil), dot_on);
	check("matvec-dot-i8 [odd K=5 unrolled + K=13 loop tail]: emits OpSDotKHR and structured loop",
	      odd.res == DXIL_SPV_SUCCESS &&
	      count_opcode(odd.spirv, spv::OpSDotKHR) == 10 &&
	      count_opcode(odd.spirv, spv::OpLoopMerge) == 2);
	check("matvec-dot-i8 [odd K=5 + K=13]: spirv-val passes", validate_spirv("dot_i8_odd", odd.spirv));

	auto i8_loop = compile_fixture_ex(linalg_dot_i8_loop_16x16_dxil, sizeof(linalg_dot_i8_loop_16x16_dxil), dot_on);
	check("matvec-dot-i8 [16x16 loop SSBO]: emits OpSDotKHR + 2D loop",
	      i8_loop.res == DXIL_SPV_SUCCESS &&
	      count_opcode(i8_loop.spirv, spv::OpSDotKHR) == 1 &&
	      count_opcode(i8_loop.spirv, spv::OpLoopMerge) == 2);
	check("matvec-dot-i8 [16x16 loop SSBO]: spirv-val passes", validate_spirv("dot_i8_16_ssbo", i8_loop.spirv));

	CompileOptions dot_on_bda = dot_on;
	dot_on_bda.use_bda = true;
	auto u8_loop_bda = compile_fixture_ex(linalg_dot_u8_loop_16x16_dxil, sizeof(linalg_dot_u8_loop_16x16_dxil), dot_on_bda);
	check("matvec-dot-u8 [16x16 loop BDA]: emits OpUDotKHR + PhysicalStorageBufferAddresses",
	      u8_loop_bda.res == DXIL_SPV_SUCCESS &&
	      has_capability(u8_loop_bda.spirv, spv::CapabilityPhysicalStorageBufferAddresses) &&
	      count_opcode(u8_loop_bda.spirv, spv::OpUDotKHR) == 1 &&
	      count_opcode(u8_loop_bda.spirv, spv::OpLoopMerge) == 2);
	check("matvec-dot-u8 [16x16 loop BDA]: spirv-val passes", validate_spirv("dot_u8_16_bda", u8_loop_bda.spirv));
}

static void test_hw_dot_f16_matvec()
{
	CompileOptions both_on;
	both_on.mixed_dot_fp16_fp16 = true;
	both_on.mixed_dot_fp16_fp32 = true;

	auto f16_16 = compile_fixture_ex(linalg_dot_f16_f16_dxil, sizeof(linalg_dot_f16_f16_dxil), both_on);
	check("matvec-dot-f16 [F16->F16 unrolled, acc16=on]: emits OpFDot2MixAcc16VALVE",
	      f16_16.res == DXIL_SPV_SUCCESS &&
	      has_extension(f16_16.spirv, "SPV_VALVE_mixed_float_dot_product") &&
	      has_capability(f16_16.spirv, spv::CapabilityDotProductFloat16AccFloat16VALVE) &&
	      count_opcode(f16_16.spirv, spv::OpFDot2MixAcc16VALVE) == 64 &&
	      count_opcode(f16_16.spirv, spv::OpFDot2MixAcc32VALVE) == 0 &&
	      count_opcode(f16_16.spirv, spv::OpFMul) == 0);
	check("matvec-dot-f16 [F16->F16 unrolled, acc16=on]: spirv-val passes", validate_spirv("dot_f16_16", f16_16.spirv));

	CompileOptions only_acc32;
	only_acc32.mixed_dot_fp16_fp32 = true;
	auto f16_fb32 = compile_fixture_ex(linalg_dot_f16_f16_dxil, sizeof(linalg_dot_f16_f16_dxil), only_acc32);
	check("matvec-dot-f16 [F16->F16, acc16=off, acc32=on]: falls back to OpFDot2MixAcc32VALVE",
	      f16_fb32.res == DXIL_SPV_SUCCESS &&
	      has_capability(f16_fb32.spirv, spv::CapabilityDotProductFloat16AccFloat32VALVE) &&
	      count_opcode(f16_fb32.spirv, spv::OpFDot2MixAcc32VALVE) == 64 &&
	      count_opcode(f16_fb32.spirv, spv::OpFDot2MixAcc16VALVE) == 0);
	check("matvec-dot-f16 [F16->F16, acc32=on]: spirv-val passes", validate_spirv("dot_f16_fb32", f16_fb32.spirv));

	CompileOptions dot_off;
	auto f16_off = compile_fixture_ex(linalg_dot_f16_f16_dxil, sizeof(linalg_dot_f16_f16_dxil), dot_off);
	check("matvec-dot-f16 [F16->F16, both off]: scalar fallback emits zero OpFDot2MixAcc*VALVE",
	      f16_off.res == DXIL_SPV_SUCCESS &&
	      count_opcode(f16_off.spirv, spv::OpFDot2MixAcc16VALVE) == 0 &&
	      count_opcode(f16_off.spirv, spv::OpFDot2MixAcc32VALVE) == 0);
	check("matvec-dot-f16 [F16->F16, both off]: spirv-val passes", validate_spirv("dot_f16_off", f16_off.spirv));

	auto f16_loop = compile_fixture_ex(linalg_dot_f16_loop_16x16_dxil, sizeof(linalg_dot_f16_loop_16x16_dxil), both_on);
	check("matvec-dot-f16 [16x16 loop F16->F16 SSBO]: emits OpFDot2MixAcc16VALVE + 2D loop",
	      f16_loop.res == DXIL_SPV_SUCCESS &&
	      count_opcode(f16_loop.spirv, spv::OpFDot2MixAcc16VALVE) == 1 &&
	      count_opcode(f16_loop.spirv, spv::OpLoopMerge) == 2);
	check("matvec-dot-f16 [16x16 loop F16->F16 SSBO]: spirv-val passes", validate_spirv("dot_f16_16l", f16_loop.spirv));

	CompileOptions both_on_bda = both_on;
	both_on_bda.use_bda = true;
	auto f16_loop_bda = compile_fixture_ex(linalg_dot_f16_loop_16x16_dxil, sizeof(linalg_dot_f16_loop_16x16_dxil), both_on_bda);
	check("matvec-dot-f16 [16x16 loop F16->F16 BDA]: spirv-val passes",
	      f16_loop_bda.res == DXIL_SPV_SUCCESS && validate_spirv("dot_f16_16l_bda", f16_loop_bda.spirv));

	auto f32_odd = compile_fixture_ex(linalg_dot_f16_f32_odd_dxil, sizeof(linalg_dot_f16_f32_odd_dxil), both_on);
	check("matvec-dot-f16 [F16->F32 odd K=5 + K=9]: emits OpFDot2MixAcc32VALVE (never Acc16)",
	      f32_odd.res == DXIL_SPV_SUCCESS &&
	      count_opcode(f32_odd.spirv, spv::OpFDot2MixAcc32VALVE) == 14 &&
	      count_opcode(f32_odd.spirv, spv::OpFDot2MixAcc16VALVE) == 0 &&
	      count_opcode(f32_odd.spirv, spv::OpLoopMerge) == 2);
	check("matvec-dot-f16 [F16->F32 odd K=5 + K=9]: spirv-val passes", validate_spirv("dot_f16_f32_odd", f32_odd.spirv));

	auto f32_loop = compile_fixture_ex(linalg_dot_f16_f32_loop_16x16_dxil, sizeof(linalg_dot_f16_f32_loop_16x16_dxil), both_on);
	check("matvec-dot-f16 [16x16 loop F16->F32]: emits OpFDot2MixAcc32VALVE",
	      f32_loop.res == DXIL_SPV_SUCCESS &&
	      count_opcode(f32_loop.spirv, spv::OpFDot2MixAcc32VALVE) == 1 &&
	      count_opcode(f32_loop.spirv, spv::OpFDot2MixAcc16VALVE) == 0);
	check("matvec-dot-f16 [16x16 loop F16->F32]: spirv-val passes", validate_spirv("dot_f16_f32_16l", f32_loop.spirv));

	auto f32_large = compile_fixture_ex(linalg_c3_large_matvec_16x16_dxil, sizeof(linalg_c3_large_matvec_16x16_dxil), dot_off);
	check("matvec-f16-f32-no-int8: pure F16/F32 MatVec and Convert emit zero CapabilityInt8",
	      f32_large.res == DXIL_SPV_SUCCESS &&
	      !has_capability(f16_16.spirv, spv::CapabilityInt8) &&
	      !has_capability(f16_off.spirv, spv::CapabilityInt8) &&
	      !has_capability(f16_loop.spirv, spv::CapabilityInt8) &&
	      !has_capability(f32_loop.spirv, spv::CapabilityInt8) &&
	      !has_capability(f32_large.spirv, spv::CapabilityInt8) &&
	      validate_spirv("f32_large_no_int8", f32_large.spirv));
}

static void test_alu_fp8_convert_and_matvec()
{
	CompileOptions alu_opts;
	alu_opts.mixed_dot_fp16_fp16 = true;
	alu_opts.mixed_dot_fp16_fp32 = true;

	auto conv = compile_fixture_ex(linalg_fp8_convert_dxil, sizeof(linalg_fp8_convert_dxil), alu_opts);
	check("fp8-alu-convert [wmma_fp8=off]: succeeds with zero OpTypeFloat 8 and zero CapabilityFloat8EXT",
	      conv.res == DXIL_SPV_SUCCESS &&
	      !has_float8_type(conv.spirv) &&
	      !has_capability(conv.spirv, spv::CapabilityFloat8EXT));
	check("fp8-alu-convert [wmma_fp8=off]: spirv-val passes", validate_spirv("fp8_conv", conv.spirv));

	auto e4 = compile_fixture_ex(linalg_fp8_matvec_e4m3_dxil, sizeof(linalg_fp8_matvec_e4m3_dxil), alu_opts);
	check("fp8-alu-matvec [E4M3FN unrolled+loop, acc16=on]: emits OpFDot2MixAcc16VALVE with zero Float8",
	      e4.res == DXIL_SPV_SUCCESS &&
	      !has_float8_type(e4.spirv) &&
	      !has_capability(e4.spirv, spv::CapabilityFloat8EXT) &&
	      count_opcode(e4.spirv, spv::OpFDot2MixAcc16VALVE) == 33 &&
	      count_opcode(e4.spirv, spv::OpLoopMerge) == 2);
	check("fp8-alu-matvec [E4M3FN unrolled+loop]: spirv-val passes", validate_spirv("fp8_mv_e4", e4.spirv));

	auto e5 = compile_fixture_ex(linalg_fp8_matvec_e5m2_dxil, sizeof(linalg_fp8_matvec_e5m2_dxil), alu_opts);
	check("fp8-alu-matvec [E5M2 unrolled+loop, acc16=on]: emits OpFDot2MixAcc16VALVE with zero Float8",
	      e5.res == DXIL_SPV_SUCCESS &&
	      !has_float8_type(e5.spirv) &&
	      !has_capability(e5.spirv, spv::CapabilityFloat8EXT) &&
	      count_opcode(e5.spirv, spv::OpFDot2MixAcc16VALVE) == 33 &&
	      count_opcode(e5.spirv, spv::OpLoopMerge) == 2);
	check("fp8-alu-matvec [E5M2 unrolled+loop]: spirv-val passes", validate_spirv("fp8_mv_e5", e5.spirv));

	CompileOptions alu_bda = alu_opts;
	alu_bda.use_bda = true;
	auto e4_bda = compile_fixture_ex(linalg_fp8_matvec_e4m3_dxil, sizeof(linalg_fp8_matvec_e4m3_dxil), alu_bda);
	check("fp8-alu-matvec [E4M3FN BDA]: spirv-val passes with zero Float8",
	      e4_bda.res == DXIL_SPV_SUCCESS && !has_float8_type(e4_bda.spirv) &&
	      validate_spirv("fp8_mv_e4_bda", e4_bda.spirv));

	CompileOptions scalar_opts;
	auto e4_sc = compile_fixture_ex(linalg_fp8_matvec_e4m3_dxil, sizeof(linalg_fp8_matvec_e4m3_dxil), scalar_opts);
	check("fp8-alu-matvec [E4M3FN scalar fallback]: succeeds with zero Float8 and zero OpFDot2MixAcc*VALVE",
	      e4_sc.res == DXIL_SPV_SUCCESS &&
	      !has_float8_type(e4_sc.spirv) &&
	      count_opcode(e4_sc.spirv, spv::OpFDot2MixAcc16VALVE) == 0 &&
	      count_opcode(e4_sc.spirv, spv::OpFDot2MixAcc32VALVE) == 0);
	check("fp8-alu-matvec [E4M3FN scalar fallback]: spirv-val passes", validate_spirv("fp8_mv_e4_sc", e4_sc.spirv));

	auto wave_fp8 = compile_fixture_ex(linalg_neg_wave_fp8_dxil, sizeof(linalg_neg_wave_fp8_dxil), alu_opts);
	check("fp8-wave-refusal [wmma_fp8=off]: Wave-scope FP8 cooperative matrix still refused",
	      wave_fp8.res != DXIL_SPV_SUCCESS && says(wave_fp8.errors, "native FP8 cooperative matrix"));
}

static void test_conf_c1_convert_saturate_and_round()
{
	CompileOptions opts;

	auto i32_i8 = compile_fixture_ex(linalg_conf_conv_i32_to_i8_dxil, sizeof(linalg_conf_conv_i32_to_i8_dxil), opts);
	check("conf-c1 [I32->I8]: emits GLSLstd450SClamp saturation and passes spirv-val",
	      i32_i8.res == DXIL_SPV_SUCCESS &&
	      count_glsl_ext_inst(i32_i8.spirv, GLSLstd450SClamp) == 8 &&
	      validate_spirv("conf_c1_i32_i8", i32_i8.spirv));

	auto i32_u8 = compile_fixture_ex(linalg_conf_conv_i32_to_u8_dxil, sizeof(linalg_conf_conv_i32_to_u8_dxil), opts);
	check("conf-c1 [I32->U8]: emits GLSLstd450SClamp saturation and passes spirv-val",
	      i32_u8.res == DXIL_SPV_SUCCESS &&
	      count_glsl_ext_inst(i32_u8.spirv, GLSLstd450SClamp) == 8 &&
	      validate_spirv("conf_c1_i32_u8", i32_u8.spirv));

	auto u32_i8 = compile_fixture_ex(linalg_conf_conv_u32_to_i8_dxil, sizeof(linalg_conf_conv_u32_to_i8_dxil), opts);
	check("conf-c1 [U32->I8]: emits GLSLstd450UMin saturation and passes spirv-val",
	      u32_i8.res == DXIL_SPV_SUCCESS &&
	      count_glsl_ext_inst(u32_i8.spirv, GLSLstd450UMin) == 8 &&
	      validate_spirv("conf_c1_u32_i8", u32_i8.spirv));

	auto u32_u8 = compile_fixture_ex(linalg_conf_conv_u32_to_u8_dxil, sizeof(linalg_conf_conv_u32_to_u8_dxil), opts);
	check("conf-c1 [U32->U8]: emits GLSLstd450UMin saturation and passes spirv-val",
	      u32_u8.res == DXIL_SPV_SUCCESS &&
	      count_glsl_ext_inst(u32_u8.spirv, GLSLstd450UMin) == 8 &&
	      validate_spirv("conf_c1_u32_u8", u32_u8.spirv));

	auto i16_u8 = compile_fixture_ex(linalg_conf_conv_i16_to_u8_dxil, sizeof(linalg_conf_conv_i16_to_u8_dxil), opts);
	check("conf-c1 [I16->U8]: emits GLSLstd450SClamp saturation and passes spirv-val",
	      i16_u8.res == DXIL_SPV_SUCCESS &&
	      count_glsl_ext_inst(i16_u8.spirv, GLSLstd450SClamp) == 8 &&
	      validate_spirv("conf_c1_i16_u8", i16_u8.spirv));

	auto u16_i8 = compile_fixture_ex(linalg_conf_conv_u16_to_i8_dxil, sizeof(linalg_conf_conv_u16_to_i8_dxil), opts);
	check("conf-c1 [U16->I8]: emits GLSLstd450UMin saturation and passes spirv-val",
	      u16_i8.res == DXIL_SPV_SUCCESS &&
	      count_glsl_ext_inst(u16_i8.spirv, GLSLstd450UMin) == 8 &&
	      validate_spirv("conf_c1_u16_i8", u16_i8.spirv));

	auto i32_i16 = compile_fixture_ex(linalg_conf_conv_i32_to_i16_dxil, sizeof(linalg_conf_conv_i32_to_i16_dxil), opts);
	check("conf-c1 [I32->I16]: emits GLSLstd450SClamp saturation and passes spirv-val",
	      i32_i16.res == DXIL_SPV_SUCCESS &&
	      count_glsl_ext_inst(i32_i16.spirv, GLSLstd450SClamp) == 8 &&
	      validate_spirv("conf_c1_i32_i16", i32_i16.spirv));

	auto f32_i8 = compile_fixture_ex(linalg_conf_conv_f32_to_i8_dxil, sizeof(linalg_conf_conv_f32_to_i8_dxil), opts);
	check("conf-c1 [F32->I8]: emits RoundEven + IsNan + clamp + ConvertFToS and passes spirv-val",
	      f32_i8.res == DXIL_SPV_SUCCESS &&
	      count_glsl_ext_inst(f32_i8.spirv, GLSLstd450RoundEven) == 8 &&
	      count_opcode(f32_i8.spirv, spv::OpIsNan) == 8 &&
	      count_opcode(f32_i8.spirv, spv::OpConvertFToS) == 8 &&
	      validate_spirv("conf_c1_f32_i8", f32_i8.spirv));

	auto f16_u8 = compile_fixture_ex(linalg_conf_conv_f16_to_u8_dxil, sizeof(linalg_conf_conv_f16_to_u8_dxil), opts);
	check("conf-c1 [F16->U8]: emits FConvert(F16->F32) + RoundEven + IsNan + ConvertFToU and passes spirv-val",
	      f16_u8.res == DXIL_SPV_SUCCESS &&
	      count_opcode(f16_u8.spirv, spv::OpFConvert) >= 8 &&
	      count_glsl_ext_inst(f16_u8.spirv, GLSLstd450RoundEven) == 8 &&
	      count_opcode(f16_u8.spirv, spv::OpIsNan) == 8 &&
	      count_opcode(f16_u8.spirv, spv::OpConvertFToU) == 8 &&
	      validate_spirv("conf_c1_f16_u8", f16_u8.spirv));

	auto f32_i16 = compile_fixture_ex(linalg_conf_conv_f32_to_i16_dxil, sizeof(linalg_conf_conv_f32_to_i16_dxil), opts);
	check("conf-c1 [F32->I16]: emits RoundEven + IsNan + clamp + ConvertFToS and passes spirv-val",
	      f32_i16.res == DXIL_SPV_SUCCESS &&
	      count_glsl_ext_inst(f32_i16.spirv, GLSLstd450RoundEven) == 8 &&
	      count_opcode(f32_i16.spirv, spv::OpIsNan) == 8 &&
	      validate_spirv("conf_c1_f32_i16", f32_i16.spirv));

	CompileOptions dot_opts = opts;
	dot_opts.shader_i8_dot = true;
	auto mv_conv = compile_fixture_ex(linalg_conf_matvec_f32_to_i8_dxil, sizeof(linalg_conf_matvec_f32_to_i8_dxil), dot_opts);
	check("conf-c1 [MatVec F32->I8 converted]: emits RoundEven + IsNan + OpSDotKHR and passes spirv-val",
	      mv_conv.res == DXIL_SPV_SUCCESS &&
	      count_glsl_ext_inst(mv_conv.spirv, GLSLstd450RoundEven) == 8 &&
	      count_opcode(mv_conv.spirv, spv::OpIsNan) == 8 &&
	      count_opcode(mv_conv.spirv, spv::OpSDotKHR) >= 4 &&
	      validate_spirv("conf_c1_mv_f32_i8", mv_conv.spirv));
}

static void test_conf_c2_partial_word_convert()
{
	CompileOptions opts;

	auto f32_i8_14 = compile_fixture_ex(linalg_conf_partial_f32_to_i8_n14_dxil,
	                                    sizeof(linalg_conf_partial_f32_to_i8_n14_dxil), opts);
	check("conf-c2 [F32->I8 N=14 partial-word]: succeeds, emits 14 RoundEven + 14 BitFieldInsert, passes spirv-val",
	      f32_i8_14.res == DXIL_SPV_SUCCESS &&
	      count_glsl_ext_inst(f32_i8_14.spirv, GLSLstd450RoundEven) == 14 &&
	      count_opcode(f32_i8_14.spirv, spv::OpBitFieldInsert) == 14 &&
	      validate_spirv("conf_c2_f32_i8_14", f32_i8_14.spirv));

	auto f32_u8_14 = compile_fixture_ex(linalg_conf_partial_f32_to_u8_n14_dxil,
	                                    sizeof(linalg_conf_partial_f32_to_u8_n14_dxil), opts);
	check("conf-c2 [F32->U8 N=14 partial-word]: succeeds, emits 14 RoundEven + 14 BitFieldInsert, passes spirv-val",
	      f32_u8_14.res == DXIL_SPV_SUCCESS &&
	      count_glsl_ext_inst(f32_u8_14.spirv, GLSLstd450RoundEven) == 14 &&
	      count_opcode(f32_u8_14.spirv, spv::OpBitFieldInsert) == 14 &&
	      validate_spirv("conf_c2_f32_u8_14", f32_u8_14.spirv));

	auto f16_i8_14 = compile_fixture_ex(linalg_conf_partial_f16_to_i8_n14_dxil,
	                                    sizeof(linalg_conf_partial_f16_to_i8_n14_dxil), opts);
	check("conf-c2 [F16->I8 N=14 partial-word]: succeeds, emits 14 RoundEven + 14 BitFieldInsert, passes spirv-val",
	      f16_i8_14.res == DXIL_SPV_SUCCESS &&
	      count_glsl_ext_inst(f16_i8_14.spirv, GLSLstd450RoundEven) == 14 &&
	      count_opcode(f16_i8_14.spirv, spv::OpBitFieldInsert) == 14 &&
	      validate_spirv("conf_c2_f16_i8_14", f16_i8_14.spirv));

	auto f16_u8_14 = compile_fixture_ex(linalg_conf_partial_f16_to_u8_n14_dxil,
	                                    sizeof(linalg_conf_partial_f16_to_u8_n14_dxil), opts);
	check("conf-c2 [F16->U8 N=14 partial-word]: succeeds, emits 14 RoundEven + 14 BitFieldInsert, passes spirv-val",
	      f16_u8_14.res == DXIL_SPV_SUCCESS &&
	      count_glsl_ext_inst(f16_u8_14.spirv, GLSLstd450RoundEven) == 14 &&
	      count_opcode(f16_u8_14.spirv, spv::OpBitFieldInsert) == 14 &&
	      validate_spirv("conf_c2_f16_u8_14", f16_u8_14.spirv));

	auto i32_i8_6 = compile_fixture_ex(linalg_conf_partial_i32_to_i8_n6_dxil,
	                                   sizeof(linalg_conf_partial_i32_to_i8_n6_dxil), opts);
	check("conf-c2 [I32->I8 N=6 partial-word]: succeeds, emits 6 SClamp + 6 BitFieldInsert, passes spirv-val",
	      i32_i8_6.res == DXIL_SPV_SUCCESS &&
	      count_glsl_ext_inst(i32_i8_6.spirv, GLSLstd450SClamp) == 6 &&
	      count_opcode(i32_i8_6.spirv, spv::OpBitFieldInsert) == 6 &&
	      validate_spirv("conf_c2_i32_i8_6", i32_i8_6.spirv));

	auto i32_u8_5 = compile_fixture_ex(linalg_conf_partial_i32_to_u8_n5_dxil,
	                                   sizeof(linalg_conf_partial_i32_to_u8_n5_dxil), opts);
	check("conf-c2 [I32->U8 N=5 partial-word]: succeeds, emits 5 SClamp + 5 BitFieldInsert, passes spirv-val",
	      i32_u8_5.res == DXIL_SPV_SUCCESS &&
	      count_glsl_ext_inst(i32_u8_5.spirv, GLSLstd450SClamp) == 5 &&
	      count_opcode(i32_u8_5.spirv, spv::OpBitFieldInsert) == 5 &&
	      validate_spirv("conf_c2_i32_u8_5", i32_u8_5.spirv));
}

static void test_conf_c3_element_bounds_check()
{
	CompileOptions opts;

	auto get_f16 = compile_fixture_ex(linalg_conf_oob_get_f16_dxil, sizeof(linalg_conf_oob_get_f16_dxil), opts);
	check("conf-c3 [ElementGetOOB 16x16 F16]: emits LengthKHR + ULessThan + Select(zero) and passes spirv-val",
	      get_f16.res == DXIL_SPV_SUCCESS &&
	      count_opcode(get_f16.spirv, spv::OpCooperativeMatrixLengthKHR) >= 3 &&
	      count_opcode(get_f16.spirv, spv::OpULessThan) >= 2 &&
	      count_opcode(get_f16.spirv, spv::OpSelect) >= 4 &&
	      validate_spirv("conf_c3_oob_get_f16", get_f16.spirv));

	auto get_f32 = compile_fixture_ex(linalg_conf_oob_get_f32_dxil, sizeof(linalg_conf_oob_get_f32_dxil), opts);
	check("conf-c3 [ElementGetOOB 16x16 F32]: emits LengthKHR + ULessThan + Select(zero) and passes spirv-val",
	      get_f32.res == DXIL_SPV_SUCCESS &&
	      count_opcode(get_f32.spirv, spv::OpCooperativeMatrixLengthKHR) >= 3 &&
	      count_opcode(get_f32.spirv, spv::OpULessThan) >= 2 &&
	      count_opcode(get_f32.spirv, spv::OpSelect) >= 4 &&
	      validate_spirv("conf_c3_oob_get_f32", get_f32.spirv));

	auto set_f32 = compile_fixture_ex(linalg_conf_oob_set_f32_dxil, sizeof(linalg_conf_oob_set_f32_dxil), opts);
	check("conf-c3 [ElementSetOOB 16x16 F32 dyn+const]: bounds-checks both dynamic and constant indices, passes spirv-val",
	      set_f32.res == DXIL_SPV_SUCCESS &&
	      count_opcode(set_f32.spirv, spv::OpCooperativeMatrixLengthKHR) >= 3 &&
	      count_opcode(set_f32.spirv, spv::OpULessThan) >= 2 &&
	      count_opcode(set_f32.spirv, spv::OpSelect) >= 4 &&
	      count_opcode(set_f32.spirv, spv::OpCompositeInsert) == 0 &&
	      validate_spirv("conf_c3_oob_set_f32", set_f32.spirv));
}

struct TgsmCmatMemOp
{
	bool is_store = false;
	uint32_t index = UINT32_MAX;
	uint32_t stride = UINT32_MAX;
};

static std::vector<TgsmCmatMemOp> collect_tgsm_cmat_mem_ops(const std::vector<uint32_t> &words)
{
	std::vector<std::pair<uint32_t, uint32_t>> const_u32;
	std::vector<uint32_t> wg_ptr_types;
	std::vector<std::pair<uint32_t, uint32_t>> wg_chain_last_idx;
	auto find_u32 = [&](uint32_t id) -> uint32_t {
		for (const auto &kv : const_u32)
			if (kv.first == id)
				return kv.second;
		return UINT32_MAX;
	};
	auto is_wg_ptr_type = [&](uint32_t tid) -> bool {
		for (uint32_t t : wg_ptr_types)
			if (t == tid)
				return true;
		return false;
	};

	std::vector<TgsmCmatMemOp> out;
	for (size_t i = 5; i < words.size(); )
	{
		uint32_t wc = words[i] >> 16;
		uint32_t op = words[i] & 0xffffu;
		if (wc == 0 || i + wc > words.size())
			break;
		if (op == uint32_t(spv::OpTypePointer) && wc >= 4 && words[i + 2] == uint32_t(spv::StorageClassWorkgroup))
			wg_ptr_types.push_back(words[i + 1]);
		else if (op == uint32_t(spv::OpConstant) && wc == 4)
			const_u32.push_back({ words[i + 2], words[i + 3] });
		else if ((op == uint32_t(spv::OpInBoundsAccessChain) || op == uint32_t(spv::OpAccessChain)) &&
		         wc >= 5 && is_wg_ptr_type(words[i + 1]))
			wg_chain_last_idx.push_back({ words[i + 2], words[i + wc - 1] });
		else if (op == uint32_t(spv::OpCooperativeMatrixLoadKHR) && wc >= 6)
		{
			uint32_t ptr = words[i + 3];
			for (const auto &ch : wg_chain_last_idx)
			{
				if (ch.first == ptr)
				{
					out.push_back({ false, find_u32(ch.second), find_u32(words[i + 5]) });
					break;
				}
			}
		}
		else if (op == uint32_t(spv::OpCooperativeMatrixStoreKHR) && wc >= 5)
		{
			uint32_t ptr = words[i + 1];
			for (const auto &ch : wg_chain_last_idx)
			{
				if (ch.first == ptr)
				{
					out.push_back({ true, find_u32(ch.second), find_u32(words[i + 4]) });
					break;
				}
			}
		}
		i += wc;
	}
	return out;
}

static void test_conf_c4_tgsm_element_scaling()
{
	CompileOptions opts;

	auto i8_tgsm = compile_fixture_ex(linalg_conf_tgsm_i8_offset_padded_dxil,
	                                  sizeof(linalg_conf_tgsm_i8_offset_padded_dxil), opts);
	auto i8_ops = collect_tgsm_cmat_mem_ops(i8_tgsm.spirv);
	check("conf-c4 [TGSM int + I8 offset=512 stride=128/192]: scales to word offset=128 and strides=32/48, passes spirv-val",
	      i8_tgsm.res == DXIL_SPV_SUCCESS &&
	      i8_ops.size() == 2 &&
	      !i8_ops[0].is_store && i8_ops[0].index == 128 && i8_ops[0].stride == 32 &&
	      !i8_ops[1].is_store && i8_ops[1].index == 128 && i8_ops[1].stride == 48 &&
	      validate_spirv("conf_c4_tgsm_i8", i8_tgsm.spirv));

	auto f16_tgsm = compile_fixture_ex(linalg_conf_tgsm_f16_in_u32_dxil,
	                                   sizeof(linalg_conf_tgsm_f16_in_u32_dxil), opts);
	auto f16_ops = collect_tgsm_cmat_mem_ops(f16_tgsm.spirv);
	check("conf-c4 [TGSM uint + F16 offset=32/64 stride=16]: scales to word offset=16/32 and stride=8, passes spirv-val",
	      f16_tgsm.res == DXIL_SPV_SUCCESS &&
	      f16_ops.size() == 2 &&
	      !f16_ops[0].is_store && f16_ops[0].index == 16 && f16_ops[0].stride == 8 &&
	      f16_ops[1].is_store && f16_ops[1].index == 32 && f16_ops[1].stride == 8 &&
	      validate_spirv("conf_c4_tgsm_f16", f16_tgsm.spirv));
}

static void test_conf_c5_thread_matrix_views()
{
	CompileOptions opts;
	opts.mixed_dot_fp16_fp16 = true;
	opts.mixed_dot_fp16_fp32 = true;

	auto sel = compile_fixture_ex(linalg_conf_matvec_select_dxil, sizeof(linalg_conf_matvec_select_dxil), opts);
	check("conf-c5 [MatVec MatrixSelect SSBO]: succeeds, emits OpSelect + OpFDot2MixAcc16VALVE, passes spirv-val",
	      sel.res == DXIL_SPV_SUCCESS &&
	      count_opcode(sel.spirv, spv::OpSelect) >= 1 &&
	      count_opcode(sel.spirv, spv::OpFDot2MixAcc16VALVE) >= 4 &&
	      validate_spirv("conf_c5_select_ssbo", sel.spirv));

	auto phi = compile_fixture_ex(linalg_conf_matvec_phi_dxil, sizeof(linalg_conf_matvec_phi_dxil), opts);
	check("conf-c5 [MatVec MatrixPhi SSBO]: succeeds, emits OpPhi + OpFDot2MixAcc16VALVE, passes spirv-val",
	      phi.res == DXIL_SPV_SUCCESS &&
	      count_opcode(phi.spirv, spv::OpPhi) >= 1 &&
	      count_opcode(phi.spirv, spv::OpFDot2MixAcc16VALVE) >= 4 &&
	      validate_spirv("conf_c5_phi_ssbo", phi.spirv));

	auto arr = compile_fixture_ex(linalg_conf_matvec_array_dxil, sizeof(linalg_conf_matvec_array_dxil), opts);
	check("conf-c5 [MatVec MatrixArray Alloca SSBO]: succeeds, emits OpFDot2MixAcc16VALVE, passes spirv-val",
	      arr.res == DXIL_SPV_SUCCESS &&
	      count_opcode(arr.spirv, spv::OpFDot2MixAcc16VALVE) >= 4 &&
	      validate_spirv("conf_c5_array_ssbo", arr.spirv));

	CompileOptions bda_opts = opts;
	bda_opts.use_bda = true;
	auto sel_bda = compile_fixture_ex(linalg_conf_matvec_select_dxil, sizeof(linalg_conf_matvec_select_dxil), bda_opts);
	auto phi_bda = compile_fixture_ex(linalg_conf_matvec_phi_dxil, sizeof(linalg_conf_matvec_phi_dxil), bda_opts);
	auto arr_bda = compile_fixture_ex(linalg_conf_matvec_array_dxil, sizeof(linalg_conf_matvec_array_dxil), bda_opts);
	check("conf-c5 [MatVec Select/Phi/Array BDA]: all 3 succeed and pass spirv-val",
	      sel_bda.res == DXIL_SPV_SUCCESS && validate_spirv("conf_c5_select_bda", sel_bda.spirv) &&
	      phi_bda.res == DXIL_SPV_SUCCESS && validate_spirv("conf_c5_phi_bda", phi_bda.spirv) &&
	      arr_bda.res == DXIL_SPV_SUCCESS && validate_spirv("conf_c5_array_bda", arr_bda.spirv));

	auto diff_srv = compile_fixture_ex(linalg_conf_matvec_select_diff_srv_dxil,
	                                   sizeof(linalg_conf_matvec_select_diff_srv_dxil), opts);
	auto diff_srv_bda = compile_fixture_ex(linalg_conf_matvec_select_diff_srv_dxil,
	                                       sizeof(linalg_conf_matvec_select_diff_srv_dxil), bda_opts);
	check("conf-c5 [MatVec Select across different SRVs SSBO+BDA]: both fail closed cleanly",
	      diff_srv.res != DXIL_SPV_SUCCESS &&
	      says(diff_srv.errors, "LinAlgMatrixLoadFromDescriptor") &&
	      diff_srv_bda.res != DXIL_SPV_SUCCESS &&
	      says(diff_srv_bda.errors, "LinAlgMatrixLoadFromDescriptor"));

	/* [H1] SSBO descriptor array (bufs[0] vs bufs[1]) and ResourceDescriptorHeap[0] vs [1]
	 * share the same base OpVariable var_id but have distinct OpAccessChain SPIR-V IDs.
	 * Both MUST fail closed rather than silently reading leaves[0]'s buffer. */
	auto ssbo_arr = compile_fixture_ex(linalg_conf_matvec_select_ssbo_array_dxil,
	                                   sizeof(linalg_conf_matvec_select_ssbo_array_dxil), opts);
	check("conf-c5 [H1 MatVec Select SSBO descriptor array bufs[0] vs bufs[1]]: fails closed cleanly",
	      ssbo_arr.res != DXIL_SPV_SUCCESS &&
	      says(ssbo_arr.errors, "LinAlgMatrixLoadFromDescriptor"));

	auto heap_arr = compile_fixture_ex(linalg_conf_matvec_select_heap_dxil,
	                                   sizeof(linalg_conf_matvec_select_heap_dxil), opts);
	check("conf-c5 [H1 MatVec Select ResourceDescriptorHeap[0] vs [1]]: fails closed cleanly",
	      heap_arr.res != DXIL_SPV_SUCCESS &&
	      says(heap_arr.errors, "LinAlgMatrixLoadFromDescriptor"));

	/* [H2] Non-dominating per-branch handles:
	 * (a) BDA annotateHandle inside %then vs %else merged by PHI in %merge.
	 * (b) 1-leaf Alloca storing arrayed SSBO bufs[idx] inside %then, loaded in %merge.
	 * Both MUST fail closed rather than emitting non-dominating SPIR-V. */
	auto phi_branch_bda = compile_fixture_ex(linalg_conf_matvec_phi_branch_handle_dxil,
	                                         sizeof(linalg_conf_matvec_phi_branch_handle_dxil), bda_opts);
	check("conf-c5 [H2a MatVec PHI per-branch BDA handles]: fails closed (no non-dominating SPIR-V)",
	      phi_branch_bda.res != DXIL_SPV_SUCCESS &&
	      says(phi_branch_bda.errors, "LinAlgMatrixLoadFromDescriptor"));

	auto alloca_branch_ssbo = compile_fixture_ex(linalg_conf_matvec_alloca_branch_handle_dxil,
	                                             sizeof(linalg_conf_matvec_alloca_branch_handle_dxil), opts);
	check("conf-c5 [H2b MatVec 1-leaf Alloca non-dominating arrayed SSBO handle]: fails closed",
	      alloca_branch_ssbo.res != DXIL_SPV_SUCCESS &&
	      says(alloca_branch_ssbo.errors, "LinAlgMatrixLoadFromDescriptor"));

	/* [M1] Positive control: real DXC Alloca array with llvm.lifetime.start/end succeeds. */
	auto life_ssbo = compile_fixture_ex(linalg_conf_matvec_array_lifetime_dxil,
	                                    sizeof(linalg_conf_matvec_array_lifetime_dxil), opts);
	auto life_bda = compile_fixture_ex(linalg_conf_matvec_array_lifetime_dxil,
	                                   sizeof(linalg_conf_matvec_array_lifetime_dxil), bda_opts);
	check("conf-c5 [M1 positive control Alloca + llvm.lifetime.start/end SSBO+BDA]: succeeds and passes spirv-val",
	      life_ssbo.res == DXIL_SPV_SUCCESS && validate_spirv("conf_c5_life_ssbo", life_ssbo.spirv) &&
	      life_bda.res == DXIL_SPV_SUCCESS && validate_spirv("conf_c5_life_bda", life_bda.spirv));

	/* [M1] Adversarial Alloca escape/alias negative controls (SelectInst ptr alias,
	 * PHINode ptr alias, CallInst llvm.memcpy escape, StoreInst ptr-as-value escape). */
	{
		class SsboTestRemapper : public dxil_spv::ResourceRemappingInterface
		{
		public:
			bool remap_srv(const dxil_spv::D3DBinding &d3d, dxil_spv::VulkanSRVBinding &vk) override
			{
				vk = {};
				vk.buffer_binding.descriptor_set = d3d.register_space;
				vk.buffer_binding.binding = d3d.register_index;
				vk.buffer_binding.descriptor_type = dxil_spv::VulkanDescriptorType::SSBO;
				return true;
			}
			bool remap_sampler(const dxil_spv::D3DBinding &, dxil_spv::VulkanBinding &vk) override
			{
				vk = {};
				return true;
			}
			bool remap_uav(const dxil_spv::D3DUAVBinding &d3d, dxil_spv::VulkanUAVBinding &vk) override
			{
				vk = {};
				vk.buffer_binding.descriptor_set = d3d.binding.register_space;
				vk.buffer_binding.binding = d3d.binding.register_index + 10;
				vk.buffer_binding.descriptor_type = dxil_spv::VulkanDescriptorType::SSBO;
				return true;
			}
			bool remap_cbv(const dxil_spv::D3DBinding &d3d, dxil_spv::VulkanCBVBinding &vk) override
			{
				vk = {};
				vk.buffer.descriptor_set = d3d.register_space;
				vk.buffer.binding = d3d.register_index + 20;
				vk.buffer.descriptor_type = dxil_spv::VulkanDescriptorType::UBO;
				return true;
			}
			bool remap_vertex_input(const dxil_spv::D3DStageIO &, dxil_spv::VulkanStageIO &vk) override
			{
				vk = {};
				return true;
			}
			bool remap_stream_output(const dxil_spv::D3DStreamOutput &, dxil_spv::VulkanStreamOutput &vk) override
			{
				vk = {};
				return true;
			}
			bool remap_stage_input(const dxil_spv::D3DStageIO &, dxil_spv::VulkanStageIO &vk) override
			{
				vk = {};
				return true;
			}
			bool remap_stage_output(const dxil_spv::D3DStageIO &, dxil_spv::VulkanStageIO &vk) override
			{
				vk = {};
				return true;
			}
			unsigned get_root_constant_word_count() override { return 0; }
			unsigned get_root_descriptor_count() override { return 0; }
			bool has_nontrivial_stage_input_remapping() override { return false; }
		};

		enum class AllocaEscapeKind
		{
			NoneControl,
			HelperCallEscape,
			MemcpyCallEscape,
			SelectPtrAlias,
			PhiPtrAlias
		};

		auto run_alloca_escape = [&](AllocaEscapeKind kind, std::string &out_errors) -> bool {
			const uint8_t *blob = linalg_conf_matvec_array_two_srv_base_dxil;
			size_t blob_size = sizeof(linalg_conf_matvec_array_two_srv_base_dxil);

			dxil_spv::DXILContainerParser container;
			if (!container.parse_container(blob, blob_size, false))
				return false;
			dxil_spv::LLVMBCParser parser;
			if (!parser.parse(container.get_blob().data(), container.get_blob().size()))
				return false;

			LLVMBC::Module &mod = parser.get_module();
			LLVMBC::LLVMContext &ctx = mod.getContext();
			LLVMBC::Function *main_fn = mod.getFunction(dxil_spv::String("main"));
			if (!main_fn || main_fn->empty())
				return false;

			LLVMBC::BasicBlock *entry_bb = &main_fn->getEntryBlock();
			LLVMBC::AllocaInst *mat_alloca = nullptr;
			LLVMBC::StoreInst *first_store = nullptr;
			LLVMBC::StoreInst *second_store = nullptr;
			for (auto &inst : *entry_bb)
			{
				if (!mat_alloca)
				{
					if (auto *al = LLVMBC::dyn_cast<LLVMBC::AllocaInst>(&inst))
					{
						if (al->getType()->getPointerElementType()->getTypeID() == LLVMBC::Type::TypeID::ArrayTyID)
							mat_alloca = al;
					}
				}
				if (auto *st = LLVMBC::dyn_cast<LLVMBC::StoreInst>(&inst))
				{
					if (st->getOperand(0)->getType()->getTypeID() == LLVMBC::Type::TypeID::StructTyID)
					{
						if (!first_store)
							first_store = st;
						else if (!second_store)
							second_store = st;
					}
				}
			}
			if (!mat_alloca || !first_store || !second_store)
				return false;

			LLVMBC::Value *gep0 = first_store->getOperand(1);
			LLVMBC::Value *gep1 = second_store->getOperand(1);
			LLVMBC::Value *mat1_val = second_store->getOperand(0);
			auto *void_ty = LLVMBC::Type::getVoidTy(ctx);
			auto *i1_ty = LLVMBC::Type::getInt1Ty(ctx);
			auto *i32_ty = LLVMBC::Type::getInt32Ty(ctx);
			auto *i8_ptr_ty = LLVMBC::PointerType::get(LLVMBC::Type::getInt8Ty(ctx), 0);

			dxil_spv::Vector<LLVMBC::BasicBlock *> new_bbs;
			if (kind == AllocaEscapeKind::PhiPtrAlias)
			{
				/* Split single-block main at second_store and form a PHINode aliasing gep1. */
				auto *pre_bb = ctx.construct<LLVMBC::BasicBlock>(ctx);
				auto *post_bb = ctx.construct<LLVMBC::BasicBlock>(ctx);
				bool after = false;
				for (auto &inst : *entry_bb)
				{
					if (&inst == second_store)
					{
						auto *br = ctx.construct<LLVMBC::BranchInst>(post_bb);
						pre_bb->add_instruction(br);
						pre_bb->add_successor(post_bb);

						auto *phi_ptr = ctx.construct<LLVMBC::PHINode>(gep1->getType(), 1);
						phi_ptr->add_incoming(gep1, pre_bb);
						post_bb->add_instruction(phi_ptr);
						after = true;
						continue;
					}
					if (!after)
						pre_bb->add_instruction(&inst);
					else
						post_bb->add_instruction(&inst);
				}
				new_bbs.push_back(pre_bb);
				new_bbs.push_back(post_bb);
			}
			else
			{
				auto *rebuilt = ctx.construct<LLVMBC::BasicBlock>(ctx);
				for (auto &inst : *entry_bb)
				{
					if (&inst == second_store)
					{
						if (kind == AllocaEscapeKind::HelperCallEscape)
						{
							/* Internal helper void clobber_slot(Mat* noalias dst, Mat val) { *dst = val; }
							 * writes mat1_val (from t1) into alloca via CallInst — hidden from naive StoreInst scan! */
							dxil_spv::Vector<LLVMBC::Type *> param_tys = { gep1->getType(), mat1_val->getType() };
							auto *fn_ty = ctx.construct<LLVMBC::FunctionType>(ctx, void_ty, std::move(param_tys));
							uint64_t fid = 0x7fff0002ULL;
							mod.add_value_name(fid, dxil_spv::String("clobber_slot"));
							auto *callee = ctx.construct<LLVMBC::Function>(fn_ty, fid, mod);
							auto *arg_ptr = ctx.construct<LLVMBC::Argument>(gep1->getType(), 0, true);
							auto *arg_val = ctx.construct<LLVMBC::Argument>(mat1_val->getType(), 1, false);
							callee->add_argument(arg_ptr);
							callee->add_argument(arg_val);
							auto *cbb = ctx.construct<LLVMBC::BasicBlock>(ctx);
							cbb->add_instruction(ctx.construct<LLVMBC::StoreInst>(arg_ptr, arg_val));
							cbb->add_instruction(ctx.construct<LLVMBC::ReturnInst>(nullptr));
							callee->set_basic_blocks({ cbb });
							mod.add_function_implementation(callee);

							dxil_spv::Vector<LLVMBC::Value *> args = { gep1, mat1_val };
							auto *call = ctx.construct<LLVMBC::CallInst>(fn_ty, callee, std::move(args));
							rebuilt->add_instruction(call);
						}
						else if (kind == AllocaEscapeKind::MemcpyCallEscape)
						{
							auto *bc = ctx.construct<LLVMBC::CastInst>(i8_ptr_ty, mat_alloca, LLVMBC::Instruction::BitCast);
							dxil_spv::Vector<LLVMBC::Type *> param_tys = { i8_ptr_ty, i8_ptr_ty, i32_ty, i32_ty, i1_ty };
							auto *fn_ty = ctx.construct<LLVMBC::FunctionType>(ctx, void_ty, std::move(param_tys));
							uint64_t fid = 0x7fff0001ULL;
							mod.add_value_name(fid, dxil_spv::String("llvm.memcpy.p0i8.p0i8.i32"));
							auto *memcpy_fn = ctx.construct<LLVMBC::Function>(fn_ty, fid, mod);
							dxil_spv::Vector<LLVMBC::Value *> args = {
								bc, bc,
								LLVMBC::ConstantInt::get(i32_ty, 8),
								LLVMBC::ConstantInt::get(i32_ty, 4),
								LLVMBC::ConstantInt::get(i1_ty, 0)
							};
							auto *call = ctx.construct<LLVMBC::CallInst>(fn_ty, memcpy_fn, std::move(args));
							rebuilt->add_instruction(bc);
							rebuilt->add_instruction(call);
						}
						else if (kind == AllocaEscapeKind::SelectPtrAlias)
						{
							auto *sel_ptr = ctx.construct<LLVMBC::SelectInst>(
							    gep0, gep1, LLVMBC::ConstantInt::get(i1_ty, 1));
							rebuilt->add_instruction(sel_ptr);
						}
						continue;
					}
					rebuilt->add_instruction(&inst);
				}
				new_bbs.push_back(rebuilt);
			}

			main_fn->set_basic_blocks(std::move(new_bbs));

			out_errors.clear();
			dxil_spv_set_thread_log_callback(capture_log_cb, &out_errors);
			dxil_spv::SPIRVModule spv_module;
			dxil_spv::Converter converter(parser, nullptr, spv_module);
			SsboTestRemapper remapper;
			converter.set_resource_remapping_interface(&remapper);
			dxil_spv::OptionLinearAlgebraSupport la_opt;
			la_opt.enabled = true;
			converter.add_option(la_opt);
			dxil_spv::OptionMinPrecisionNative16Bit mp_opt;
			mp_opt.enabled = true;
			converter.add_option(mp_opt);
			dxil_spv::OptionMixedDotProduct dot_opt;
			dot_opt.fp16_fp16_fp32 = true;
			dot_opt.fp16_fp16_fp16 = true;
			converter.add_option(dot_opt);
			if (kind == AllocaEscapeKind::SelectPtrAlias || kind == AllocaEscapeKind::PhiPtrAlias)
			{
				dxil_spv::OptionDeadCodeEliminate dce_opt;
				dce_opt.enabled = true;
				converter.add_option(dce_opt);
			}

			auto converted = converter.convert_entry_point();
			dxil_spv_set_thread_log_callback(nullptr, nullptr);
			return converted.entry.entry != nullptr;
		};

		std::string err;
		bool ctrl_ok = run_alloca_escape(AllocaEscapeKind::NoneControl, err);
		check("conf-c5 [M1 IR mutator control single-SRV Alloca]: succeeds cleanly", ctrl_ok);

		bool helper_ok = run_alloca_escape(AllocaEscapeKind::HelperCallEscape, err);
		check("conf-c5 [M1a Alloca pointer passed to helper CallInst clobbering with t1]: fails closed cleanly",
		      !helper_ok && says(err, "LinAlgMatrixLoadFromDescriptor"));

		bool memcpy_ok = run_alloca_escape(AllocaEscapeKind::MemcpyCallEscape, err);
		check("conf-c5 [M1b Alloca pointer escaped via llvm.memcpy CallInst]: fails closed cleanly",
		      !memcpy_ok && says(err, "LinAlgMatrixLoadFromDescriptor"));

		bool sel_ok = run_alloca_escape(AllocaEscapeKind::SelectPtrAlias, err);
		check("conf-c5 [M1c Alloca pointer aliased via SelectInst]: fails closed cleanly",
		      !sel_ok && says(err, "LinAlgMatrixLoadFromDescriptor"));

		bool phi_ok = run_alloca_escape(AllocaEscapeKind::PhiPtrAlias, err);
		check("conf-c5 [M1d Alloca pointer aliased via PHINode]: fails closed cleanly",
		      !phi_ok && says(err, "LinAlgMatrixLoadFromDescriptor"));
	}

	/* [M2] Bounded iterative worklist (zero unbounded recursion):
	 * (a) 512-deep valid SelectInst chain succeeds cleanly & passes spirv-val.
	 * (b) 4200-deep adversarial SelectInst chain exceeds 4096 step budget & fails closed cleanly. */
	auto chain512 = compile_fixture_ex(linalg_conf_matvec_select_chain_512_dxil,
	                                   sizeof(linalg_conf_matvec_select_chain_512_dxil), opts);
	auto chain512_bda = compile_fixture_ex(linalg_conf_matvec_select_chain_512_dxil,
	                                       sizeof(linalg_conf_matvec_select_chain_512_dxil), bda_opts);
	check("conf-c5 [M2a MatVec 512-deep SelectInst chain SSBO+BDA]: succeeds iteratively and passes spirv-val",
	      chain512.res == DXIL_SPV_SUCCESS &&
	      count_opcode(chain512.spirv, spv::OpSelect) >= 512 &&
	      validate_spirv("conf_c5_chain512_ssbo", chain512.spirv) &&
	      chain512_bda.res == DXIL_SPV_SUCCESS &&
	      validate_spirv("conf_c5_chain512_bda", chain512_bda.spirv));

	auto chain4200 = compile_fixture_ex(linalg_conf_matvec_select_chain_4200_dxil,
	                                    sizeof(linalg_conf_matvec_select_chain_4200_dxil), opts);
	auto chain4200_bda = compile_fixture_ex(linalg_conf_matvec_select_chain_4200_dxil,
	                                        sizeof(linalg_conf_matvec_select_chain_4200_dxil), bda_opts);
	check("conf-c5 [M2b MatVec 4200-deep SelectInst chain > budget SSBO+BDA]: fails closed cleanly",
	      chain4200.res != DXIL_SPV_SUCCESS &&
	      says(chain4200.errors, "step budget") &&
	      chain4200_bda.res != DXIL_SPV_SUCCESS &&
	      says(chain4200_bda.errors, "step budget"));

	/* [L] Conditional store into Alloca (uninitialized else-path): entry-dominating handle H
	 * and M = LoadFromDescriptor(H), then -> store M to A / else no store / merge -> load A -> MatVec.
	 * Reading an uninitialized path is undef in source DXIL; once the dominating handle references
	 * a valid matrix resource, emitting valid SPIR-V against that resource is permitted. */
	auto uninit_ssbo = compile_fixture_ex(linalg_conf_matvec_uninit_alloca_dxil,
	                                      sizeof(linalg_conf_matvec_uninit_alloca_dxil), opts);
	auto uninit_bda = compile_fixture_ex(linalg_conf_matvec_uninit_alloca_dxil,
	                                     sizeof(linalg_conf_matvec_uninit_alloca_dxil), bda_opts);
	check("conf-c5 [L uninitialized-path Alloca SSBO+BDA]: compiles cleanly and passes spirv-val",
	      uninit_ssbo.res == DXIL_SPV_SUCCESS &&
	      validate_spirv("conf_c5_uninit_alloca_ssbo", uninit_ssbo.spirv) &&
	      uninit_bda.res == DXIL_SPV_SUCCESS &&
	      validate_spirv("conf_c5_uninit_alloca_bda", uninit_bda.spirv));

	/* [M] Multi-function shader (fn1 + fn2 called from main): each function uses its own Alloca-backed
	 * MatVec view; per-function pointer-use cache MUST NOT go stale across function boundaries. */
	auto two_fn_ssbo = compile_fixture_ex(linalg_conf_matvec_two_fn_alloca_dxil,
	                                      sizeof(linalg_conf_matvec_two_fn_alloca_dxil), opts);
	auto two_fn_bda = compile_fixture_ex(linalg_conf_matvec_two_fn_alloca_dxil,
	                                     sizeof(linalg_conf_matvec_two_fn_alloca_dxil), bda_opts);
	check("conf-c5 [M multi-function Alloca fn1+fn2 SSBO+BDA]: compiles cleanly with OpFunctionCall and passes spirv-val",
	      two_fn_ssbo.res == DXIL_SPV_SUCCESS &&
	      count_opcode(two_fn_ssbo.spirv, spv::OpFunctionCall) >= 2 &&
	      validate_spirv("conf_c5_two_fn_alloca_ssbo", two_fn_ssbo.spirv) &&
	      two_fn_bda.res == DXIL_SPV_SUCCESS &&
	      count_opcode(two_fn_bda.spirv, spv::OpFunctionCall) >= 2 &&
	      validate_spirv("conf_c5_two_fn_alloca_bda", two_fn_bda.spirv));

	/* [M] Linear scaling test: 1, 256, and 2048 live chained MatVec calls on one Alloca-loaded
	 * view in a single function (both SSBO and BDA). Measures convert_entry_point() wall-clock ms
	 * and validates emitted SPIR-V with spirv-val. */
	{
		class ScalingRemapper : public dxil_spv::ResourceRemappingInterface
		{
		public:
			bool use_bda = false;
			explicit ScalingRemapper(bool bda) : use_bda(bda) {}

			bool remap_srv(const dxil_spv::D3DBinding &d3d, dxil_spv::VulkanSRVBinding &vk) override
			{
				vk = {};
				vk.buffer_binding.descriptor_set = d3d.register_space;
				vk.buffer_binding.binding = d3d.register_index;
				if (use_bda)
				{
					vk.buffer_binding.descriptor_type = dxil_spv::VulkanDescriptorType::BufferDeviceAddress;
					vk.buffer_binding.root_constant_index = 0;
				}
				else
				{
					vk.buffer_binding.descriptor_type = dxil_spv::VulkanDescriptorType::SSBO;
				}
				return true;
			}
			bool remap_sampler(const dxil_spv::D3DBinding &, dxil_spv::VulkanBinding &vk) override
			{
				vk = {};
				return true;
			}
			bool remap_uav(const dxil_spv::D3DUAVBinding &d3d, dxil_spv::VulkanUAVBinding &vk) override
			{
				vk = {};
				vk.buffer_binding.descriptor_set = d3d.binding.register_space;
				vk.buffer_binding.binding = d3d.binding.register_index + 10;
				if (use_bda)
				{
					vk.buffer_binding.descriptor_type = dxil_spv::VulkanDescriptorType::BufferDeviceAddress;
					vk.buffer_binding.root_constant_index = 1;
				}
				else
				{
					vk.buffer_binding.descriptor_type = dxil_spv::VulkanDescriptorType::SSBO;
				}
				return true;
			}
			bool remap_cbv(const dxil_spv::D3DBinding &d3d, dxil_spv::VulkanCBVBinding &vk) override
			{
				vk = {};
				vk.buffer.descriptor_set = d3d.register_space;
				vk.buffer.binding = d3d.register_index + 20;
				vk.buffer.descriptor_type = dxil_spv::VulkanDescriptorType::UBO;
				return true;
			}
			bool remap_vertex_input(const dxil_spv::D3DStageIO &, dxil_spv::VulkanStageIO &vk) override
			{
				vk = {};
				return true;
			}
			bool remap_stream_output(const dxil_spv::D3DStreamOutput &, dxil_spv::VulkanStreamOutput &vk) override
			{
				vk = {};
				return true;
			}
			bool remap_stage_input(const dxil_spv::D3DStageIO &, dxil_spv::VulkanStageIO &vk) override
			{
				vk = {};
				return true;
			}
			bool remap_stage_output(const dxil_spv::D3DStageIO &, dxil_spv::VulkanStageIO &vk) override
			{
				vk = {};
				return true;
			}
			unsigned get_root_constant_word_count() override { return 0; }
			unsigned get_root_descriptor_count() override { return use_bda ? 2 : 0; }
			bool has_nontrivial_stage_input_remapping() override { return false; }
		};

		auto run_scaling_case = [&](unsigned count, bool use_bda, std::vector<uint32_t> &out_spv,
		                            double &out_convert_ms) -> bool {
			out_spv.clear();
			out_convert_ms = 0.0;

			const uint8_t *blob = linalg_conf_matvec_uninit_alloca_dxil;
			size_t blob_size = sizeof(linalg_conf_matvec_uninit_alloca_dxil);

			dxil_spv::DXILContainerParser container;
			if (!container.parse_container(blob, blob_size, false))
				return false;
			dxil_spv::LLVMBCParser parser;
			if (!parser.parse(container.get_blob().data(), container.get_blob().size()))
				return false;

			LLVMBC::Module &mod = parser.get_module();
			LLVMBC::LLVMContext &ctx = mod.getContext();
			LLVMBC::Function *main_fn = mod.getFunction(dxil_spv::String("main"));
			if (!main_fn || main_fn->empty())
				return false;

			/* Locate the basic block containing the LinAlgMatVecMul call (opcode 336)
			 * and replace it with `count` chained live LinAlgMatVecMul calls on the same
			 * Alloca-loaded matrix view. */
			LLVMBC::BasicBlock *target_bb = nullptr;
			LLVMBC::CallInst *orig_mv = nullptr;
			for (auto &bb : *main_fn)
			{
				for (auto &inst : bb)
				{
					auto *call = LLVMBC::dyn_cast<LLVMBC::CallInst>(&inst);
					if (!call || call->getNumOperands() < 5)
						continue;
					auto *op_ci = LLVMBC::dyn_cast<LLVMBC::ConstantInt>(call->getOperand(0));
					if (op_ci && op_ci->getUniqueInteger().getZExtValue() == 336u)
					{
						target_bb = &bb;
						orig_mv = call;
						break;
					}
				}
				if (orig_mv)
					break;
			}
			if (!target_bb || !orig_mv)
				return false;

			LLVMBC::Function *mv_callee = orig_mv->getCalledFunction();
			auto *mv_fn_ty = mv_callee ? mv_callee->getFunctionType() : nullptr;
			if (!mv_callee || !mv_fn_ty)
				return false;

			dxil_spv::Vector<LLVMBC::Instruction *> new_insts;
			LLVMBC::Value *last_mv = nullptr;
			LLVMBC::Value *orig_bc = nullptr;
			LLVMBC::Value *new_bc = nullptr;

			for (auto &inst : *target_bb)
			{
				if (&inst == orig_mv)
				{
					LLVMBC::Value *cur_vec = orig_mv->getOperand(3);
					for (unsigned i = 0; i < count; i++)
					{
						dxil_spv::Vector<LLVMBC::Value *> args;
						args.reserve(orig_mv->getNumOperands());
						for (unsigned a = 0; a < orig_mv->getNumOperands(); a++)
							args.push_back(a == 3 ? cur_vec : orig_mv->getOperand(a));
						auto *cloned = ctx.construct<LLVMBC::CallInst>(mv_fn_ty, mv_callee, std::move(args));
						new_insts.push_back(cloned);
						cur_vec = cloned;
					}
					last_mv = cur_vec;
					continue;
				}
				if (auto *bc = LLVMBC::dyn_cast<LLVMBC::CastInst>(&inst))
				{
					if (bc->getNumOperands() == 1 && bc->getOperand(0) == orig_mv)
					{
						orig_bc = bc;
						new_bc = ctx.construct<LLVMBC::CastInst>(bc->getType(), last_mv, bc->getOpcode());
						new_insts.push_back(LLVMBC::cast<LLVMBC::Instruction>(new_bc));
						continue;
					}
				}
				if (auto *call = LLVMBC::dyn_cast<LLVMBC::CallInst>(&inst))
				{
					bool uses_remapped = false;
					for (unsigned a = 0; a < call->getNumOperands(); a++)
					{
						if (call->getOperand(a) == orig_mv || (orig_bc && call->getOperand(a) == orig_bc))
						{
							uses_remapped = true;
							break;
						}
					}
					if (uses_remapped)
					{
						dxil_spv::Vector<LLVMBC::Value *> args;
						args.reserve(call->getNumOperands());
						for (unsigned a = 0; a < call->getNumOperands(); a++)
						{
							LLVMBC::Value *op = call->getOperand(a);
							if (op == orig_mv)
								op = last_mv;
							else if (orig_bc && op == orig_bc)
								op = new_bc;
							args.push_back(op);
						}
						LLVMBC::Function *callee = call->getCalledFunction();
						auto *rebuilt_call = ctx.construct<LLVMBC::CallInst>(
						    callee->getFunctionType(), callee, std::move(args));
						new_insts.push_back(rebuilt_call);
						continue;
					}
				}
				new_insts.push_back(&inst);
			}

			std::unordered_map<LLVMBC::BasicBlock *, LLVMBC::BasicBlock *> bb_remap;
			dxil_spv::Vector<LLVMBC::BasicBlock *> bbs;
			for (auto &bb : *main_fn)
			{
				auto *nb = ctx.construct<LLVMBC::BasicBlock>(ctx);
				bb_remap[&bb] = nb;
				bbs.push_back(nb);
			}

			for (auto &bb : *main_fn)
			{
				auto *nb = bb_remap[&bb];
				if (&bb == target_bb)
				{
					for (auto *ins : new_insts)
						nb->add_instruction(ins);
					continue;
				}
				auto *term = bb.getTerminator();
				for (auto &ins : bb)
				{
					if (&ins == term)
					{
						if (auto *br = LLVMBC::dyn_cast<LLVMBC::BranchInst>(term))
						{
							if (br->isConditional())
							{
								auto *t_bb = bb_remap[br->getSuccessor(0)];
								auto *f_bb = bb_remap[br->getSuccessor(1)];
								nb->add_instruction(ctx.construct<LLVMBC::BranchInst>(t_bb, f_bb, br->getCondition()));
								nb->add_successor(t_bb);
								nb->add_successor(f_bb);
							}
							else
							{
								auto *d_bb = bb_remap[br->getSuccessor(0)];
								nb->add_instruction(ctx.construct<LLVMBC::BranchInst>(d_bb));
								nb->add_successor(d_bb);
							}
							continue;
						}
					}
					nb->add_instruction(&ins);
				}
			}
			main_fn->set_basic_blocks(std::move(bbs));

			std::string errors;
			dxil_spv_set_thread_log_callback(capture_log_cb, &errors);
			dxil_spv::SPIRVModule spv_module;
			dxil_spv::Converter converter(parser, nullptr, spv_module);
			ScalingRemapper remapper(use_bda);
			converter.set_resource_remapping_interface(&remapper);
			if (use_bda)
			{
				dxil_spv::OptionPhysicalStorageBuffer phys;
				phys.enable = true;
				converter.add_option(phys);
			}
			dxil_spv::OptionLinearAlgebraSupport la_opt;
			la_opt.enabled = true;
			converter.add_option(la_opt);
			dxil_spv::OptionMinPrecisionNative16Bit mp_opt;
			mp_opt.enabled = true;
			converter.add_option(mp_opt);

			auto t0 = std::chrono::steady_clock::now();
			auto converted = converter.convert_entry_point();
			auto t1 = std::chrono::steady_clock::now();
			out_convert_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
			dxil_spv_set_thread_log_callback(nullptr, nullptr);

			if (!converted.entry.entry)
				return false;

			dxil_spv::CFGStructurizer structurizer(converted.entry.entry, *converted.node_pool, spv_module);
			spv_module.set_entry_build_point(converted.entry.func);
			structurizer.run_structurizer();
			spv_module.emit_entry_point_function_body(structurizer);

			dxil_spv::Vector<uint32_t> raw_spv;
			if (!spv_module.finalize_spirv(raw_spv))
				return false;
			out_spv.assign(raw_spv.begin(), raw_spv.end());
			return !out_spv.empty();
		};

		const unsigned counts[3] = { 1u, 256u, 2048u };
		for (int mode = 0; mode < 2; mode++)
		{
			bool use_bda = (mode == 1);
			double ms[3] = { 0.0, 0.0, 0.0 };
			bool all_ok = true;
			for (int ci = 0; ci < 3; ci++)
			{
				std::vector<uint32_t> spv;
				char tag[64];
				snprintf(tag, sizeof(tag), "conf_c5_scale_%u_%s", counts[ci], use_bda ? "bda" : "ssbo");
				bool ok = run_scaling_case(counts[ci], use_bda, spv, ms[ci]);
				if (!ok || !validate_spirv(tag, spv))
					all_ok = false;
			}
			printf("BENCH conf-c5 Alloca MatVec scaling (%s): N=1 %.3f ms, N=256 %.3f ms, N=2048 %.3f ms (2048/256=%.2fx)\n",
			       use_bda ? "BDA" : "SSBO", ms[0], ms[1], ms[2], ms[1] > 0.0 ? (ms[2] / ms[1]) : 0.0);
			check(use_bda
			          ? "conf-c5 [M Alloca MatVec scaling 1/256/2048 BDA]: all compile and pass spirv-val"
			          : "conf-c5 [M Alloca MatVec scaling 1/256/2048 SSBO]: all compile and pass spirv-val",
			      all_ok);
		}
	}
}

static bool write_spv_file(const std::string &path, const std::vector<uint32_t> &words)
{
	FILE *f = fopen(path.c_str(), "wb");
	if (!f)
		return false;
	bool ok = fwrite(words.data(), sizeof(uint32_t), words.size(), f) == words.size();
	fclose(f);
	return ok;
}

static int dump_dot_fp8_spirv(const char *out_dir)
{
	CompileOptions opts;
	opts.shader_i8_dot = true;
	opts.mixed_dot_fp16_fp16 = true;
	opts.mixed_dot_fp16_fp32 = true;

	struct DumpItem
	{
		const char *name;
		const uint8_t *blob;
		size_t size;
	};
	const DumpItem items[] = {
		{ "matvec_i8_dot4_16x16.spv", linalg_dot_i8_loop_16x16_dxil, sizeof(linalg_dot_i8_loop_16x16_dxil) },
		{ "matvec_u8_dot4_16x16.spv", linalg_dot_u8_loop_16x16_dxil, sizeof(linalg_dot_u8_loop_16x16_dxil) },
		{ "matvec_f16_f16_dot2_16x16.spv", linalg_dot_f16_loop_16x16_dxil, sizeof(linalg_dot_f16_loop_16x16_dxil) },
		{ "matvec_f16_f32_dot2_16x16.spv", linalg_dot_f16_f32_loop_16x16_dxil, sizeof(linalg_dot_f16_f32_loop_16x16_dxil) },
		{ "matvec_fp8_e4m3_dot2.spv", linalg_fp8_matvec_e4m3_dxil, sizeof(linalg_fp8_matvec_e4m3_dxil) },
		{ "matvec_fp8_e5m2_dot2.spv", linalg_fp8_matvec_e5m2_dxil, sizeof(linalg_fp8_matvec_e5m2_dxil) },
		{ "convert_fp8_alu.spv", linalg_fp8_convert_dxil, sizeof(linalg_fp8_convert_dxil) },
	};

	for (const auto &it : items)
	{
		auto r = compile_fixture_ex(it.blob, it.size, opts);
		if (r.res != DXIL_SPV_SUCCESS || r.spirv.empty())
		{
			fprintf(stderr, "FAIL dump compile %s: %s\n", it.name, r.errors.c_str());
			return 1;
		}
		std::string full = std::string(out_dir) + "/" + it.name;
		if (!write_spv_file(full, r.spirv))
		{
			fprintf(stderr, "FAIL dump write %s\n", full.c_str());
			return 1;
		}
		printf("DUMPED %s (%zu bytes)\n", full.c_str(), r.spirv.size() * 4);
	}
	return 0;
}

int main(int argc, char **argv)
{
	g_spirv_val = getenv("DXIL_SPV_SPIRV_VAL");
	dxil_spv_begin_thread_allocator_context();

	if (argc >= 3 && strcmp(argv[1], "--dump-spv") == 0)
	{
		int rc = dump_dot_fp8_spirv(argv[2]);
		dxil_spv_end_thread_allocator_context();
		return rc;
	}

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

	test_fp8_alu_reference_bit_exact();
	test_hw_dot_int8_matvec();
	test_hw_dot_f16_matvec();
	test_alu_fp8_convert_and_matvec();
	test_conf_c1_convert_saturate_and_round();
	test_conf_c2_partial_word_convert();
	test_conf_c3_element_bounds_check();
	test_conf_c4_tgsm_element_scaling();
	test_conf_c5_thread_matrix_views();

	dxil_spv_end_thread_allocator_context();

	printf("Total checks: %d, failures: %d (%s)\n", g_checks, g_fails,
	       (g_spirv_val && g_spirv_val[0]) ? "with spirv-val" : "no spirv-val");
	return g_fails == 0 ? 0 : 1;
}
