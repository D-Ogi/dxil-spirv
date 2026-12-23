/* Copyright (c) 2026 the amdgpu-wddm fork of dxil-spirv
// Copyright (c) 2026 D-Ogi
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * Host regression tests for Phase 2 Milestone 2A (DXIL 1.10 / SM 6.10 baseline):
 * 1. GetGroupWaveIndex (312) -> BuiltInSubgroupId, GetGroupWaveCount (313) -> BuiltInNumSubgroups.
 * 2. DebugBreak (343) & IsDebuggingEnabled (344), OptionDebugBreakBehavior (Default/AlwaysBreak/ForceNop + invalid).
 * 3. Variable GroupShared Memory (ShaderPropertyTag::GroupSharedLimit = 24, > 32 KiB workgroup array,
 *    get_group_shared_limit_bytes getter, plus negative malformed-metadata tests).
 * 4. TriangleObjectPosition (318) -> BuiltInHitTriangleVertexPositionsKHR (<9 x float> exact (v,c) order) & ClusterID (314).
 * 5. RayQuery Candidate/Committed TriangleObjectPosition (319/320, intersection 0 & 1) & ClusterID (315/316).
 * 6. HitObject TriangleObjectPosition (321, OpHitObjectIsHitEXT + zero <9 x float> select) & ClusterID (317),
 *    covering TraceRay, FromRayQuery, MakeMiss, and MakeNop.
 * 7. Negative refusal on unimplemented Milestone 2B LinAlgMatrixMultiplyAccumulate (322).
 */
#define _CRT_SECURE_NO_WARNINGS
#include "NonSemanticDebugBreak.h"
#include "dxil.hpp"
#include "dxil_spirv_c.h"
#include "sm610_baseline_fixture.h"
#include "spirv.hpp"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <process.h>
static int test_getpid() { return _getpid(); }
#else
#include <unistd.h>
static int test_getpid() { return static_cast<int>(getpid()); }
#endif

static_assert(unsigned(DXIL::Op::GetGroupWaveIndex) == 312, "GetGroupWaveIndex opcode mismatch");
static_assert(unsigned(DXIL::Op::GetGroupWaveCount) == 313, "GetGroupWaveCount opcode mismatch");
static_assert(unsigned(DXIL::Op::ClusterID) == 314, "ClusterID opcode mismatch");
static_assert(unsigned(DXIL::Op::RayQuery_CandidateClusterID) == 315, "RayQuery_CandidateClusterID opcode mismatch");
static_assert(unsigned(DXIL::Op::RayQuery_CommittedClusterID) == 316, "RayQuery_CommittedClusterID opcode mismatch");
static_assert(unsigned(DXIL::Op::HitObject_ClusterID) == 317, "HitObject_ClusterID opcode mismatch");
static_assert(unsigned(DXIL::Op::TriangleObjectPosition) == 318, "TriangleObjectPosition opcode mismatch");
static_assert(unsigned(DXIL::Op::RayQuery_CandidateTriangleObjectPosition) == 319,
              "RayQuery_CandidateTriangleObjectPosition opcode mismatch");
static_assert(unsigned(DXIL::Op::RayQuery_CommittedTriangleObjectPosition) == 320,
              "RayQuery_CommittedTriangleObjectPosition opcode mismatch");
static_assert(unsigned(DXIL::Op::HitObject_TriangleObjectPosition) == 321,
              "HitObject_TriangleObjectPosition opcode mismatch");
static_assert(unsigned(DXIL::Op::LinAlgMatrixMultiplyAccumulate) == 322,
              "LinAlgMatrixMultiplyAccumulate opcode mismatch");
static_assert(unsigned(DXIL::Op::LinAlgVectorAccumulateToDescriptor) == 342,
              "LinAlgVectorAccumulateToDescriptor opcode mismatch");
static_assert(unsigned(DXIL::Op::DebugBreak) == 343, "DebugBreak opcode mismatch");
static_assert(unsigned(DXIL::Op::IsDebuggingEnabled) == 344, "IsDebuggingEnabled opcode mismatch");
static_assert(unsigned(DXIL::Op::DxilOpCount) == 345, "DxilOpCount mismatch");
static_assert(unsigned(DXIL::ShaderPropertyTag::GroupSharedLimit) == 24, "GroupSharedLimit tag mismatch");
static_assert(DXIL::ShaderFeatureInfo_LinearAlgebra == 0x200000000ULL, "ShaderFeatureInfo_LinearAlgebra mismatch");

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
	snprintf(path, sizeof(path), "sm610_baseline_%d_%02d_%s.spv", test_getpid(), ++g_spv_counter, tag);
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

static std::string decode_spv_string(const uint32_t *words, uint32_t count)
{
	std::string out;
	out.reserve(count * 4);
	for (uint32_t i = 0; i < count; i++)
	{
		uint32_t w = words[i];
		for (int b = 0; b < 4; b++)
		{
			char c = static_cast<char>((w >> (8 * b)) & 0xffu);
			if (c == '\0')
				return out;
			out.push_back(c);
		}
	}
	return out;
}

struct SpirvScan
{
	std::unordered_set<uint32_t> capabilities;
	std::unordered_set<std::string> extensions;
	std::unordered_set<std::string> ext_inst_imports;
	std::unordered_set<uint32_t> input_builtins;
	bool has_constant_false = false;
	bool has_u32_all_ones = false;
	bool has_vec9_float = false;
	bool has_workgroup_array_16384 = false;
	bool rq_tri_pos_has_candidate = false;
	bool rq_tri_pos_has_committed = false;
	unsigned debug_break_ext_inst_count = 0;
	unsigned rq_tri_pos_count = 0;
	unsigned ho_tri_pos_count = 0;
	unsigned valid_vec9_tri_pos_constructs = 0;
	unsigned ho_guarded_tri_pos_selects = 0;
};

static SpirvScan scan_spirv(const void *data, size_t size)
{
	SpirvScan s = {};
	if (!data || size < 20 || (size % 4) != 0)
		return s;

	const uint32_t *w = static_cast<const uint32_t *>(data);
	size_t n = size / 4;

	std::unordered_set<uint32_t> void_types;
	std::unordered_set<uint32_t> f32_types;
	std::unordered_set<uint32_t> u32_types;
	std::unordered_set<uint32_t> vec9_float_types;
	std::unordered_set<uint32_t> vec9_null_constants;
	std::unordered_set<uint32_t> debug_break_ext_ids;
	std::unordered_map<uint32_t, uint32_t> u32_constants;
	std::unordered_map<uint32_t, uint32_t> array_len_id;
	std::unordered_map<uint32_t, uint32_t> ptr_pointee;
	std::unordered_map<uint32_t, uint32_t> var_storage;
	std::unordered_map<uint32_t, uint32_t> var_type;
	std::unordered_map<uint32_t, uint32_t> var_builtin;
	std::unordered_set<uint32_t> tri_pos_array_ids;
	std::unordered_map<uint32_t, uint32_t> extract_src_array;
	std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> extract_vc;
	std::unordered_set<uint32_t> vec9_tri_pos_ids;
	std::unordered_set<uint32_t> hit_object_is_hit_ids;

	size_t i = 5;
	while (i < n)
	{
		uint32_t wc = w[i] >> 16;
		uint32_t op = w[i] & 0xffffu;
		if (wc == 0 || i + wc > n)
			break;

		switch (op)
		{
		case spv::OpCapability:
			if (wc >= 2)
				s.capabilities.insert(w[i + 1]);
			break;
		case spv::OpExtension:
			if (wc >= 2)
				s.extensions.insert(decode_spv_string(&w[i + 1], wc - 1));
			break;
		case spv::OpExtInstImport:
			if (wc >= 3)
			{
				std::string name = decode_spv_string(&w[i + 2], wc - 2);
				s.ext_inst_imports.insert(name);
				if (name == "NonSemantic.DebugBreak")
					debug_break_ext_ids.insert(w[i + 1]);
			}
			break;
		case spv::OpTypeVoid:
			if (wc >= 2)
				void_types.insert(w[i + 1]);
			break;
		case spv::OpTypeFloat:
			if (wc >= 3 && w[i + 2] == 32)
				f32_types.insert(w[i + 1]);
			break;
		case spv::OpTypeInt:
			if (wc >= 4 && w[i + 2] == 32)
				u32_types.insert(w[i + 1]);
			break;
		case spv::OpTypeVector:
			if (wc >= 4 && f32_types.count(w[i + 2]) && w[i + 3] == 9)
			{
				s.has_vec9_float = true;
				vec9_float_types.insert(w[i + 1]);
			}
			break;
		case spv::OpTypeArray:
			if (wc >= 4)
				array_len_id[w[i + 1]] = w[i + 3];
			break;
		case spv::OpTypePointer:
			if (wc >= 4)
				ptr_pointee[w[i + 1]] = w[i + 3];
			break;
		case spv::OpConstantFalse:
			s.has_constant_false = true;
			break;
		case spv::OpConstantNull:
			if (wc >= 3 && vec9_float_types.count(w[i + 1]))
				vec9_null_constants.insert(w[i + 2]);
			break;
		case spv::OpConstant:
			if (wc >= 4 && u32_types.count(w[i + 1]))
			{
				u32_constants[w[i + 2]] = w[i + 3];
				if (w[i + 3] == 0xffffffffu)
					s.has_u32_all_ones = true;
			}
			break;
		case spv::OpVariable:
			if (wc >= 4)
			{
				var_type[w[i + 2]] = w[i + 1];
				var_storage[w[i + 2]] = w[i + 3];
			}
			break;
		case spv::OpDecorate:
			if (wc >= 4 && w[i + 2] == spv::DecorationBuiltIn)
				var_builtin[w[i + 1]] = w[i + 3];
			break;
		case spv::OpExtInst:
			if (wc == 5 && void_types.count(w[i + 1]) && debug_break_ext_ids.count(w[i + 3]) &&
			    w[i + 4] == uint32_t(NonSemanticDebugBreakDebugBreak))
			{
				s.debug_break_ext_inst_count++;
			}
			break;
		case spv::OpLoad:
			if (wc >= 4)
			{
				auto bi = var_builtin.find(w[i + 3]);
				if (bi != var_builtin.end() && bi->second == spv::BuiltInHitTriangleVertexPositionsKHR)
					tri_pos_array_ids.insert(w[i + 2]);
			}
			break;
		case spv::OpRayQueryGetIntersectionTriangleVertexPositionsKHR:
			s.rq_tri_pos_count++;
			if (wc >= 5)
			{
				tri_pos_array_ids.insert(w[i + 2]);
				auto cit = u32_constants.find(w[i + 4]);
				if (cit != u32_constants.end())
				{
					if (cit->second == spv::RayQueryIntersectionRayQueryCandidateIntersectionKHR)
						s.rq_tri_pos_has_candidate = true;
					else if (cit->second == spv::RayQueryIntersectionRayQueryCommittedIntersectionKHR)
						s.rq_tri_pos_has_committed = true;
				}
			}
			break;
		case spv::OpHitObjectGetIntersectionTriangleVertexPositionsEXT:
			s.ho_tri_pos_count++;
			if (wc >= 4)
				tri_pos_array_ids.insert(w[i + 2]);
			break;
		case spv::OpHitObjectIsHitEXT:
			if (wc >= 4)
				hit_object_is_hit_ids.insert(w[i + 2]);
			break;
		case spv::OpCompositeExtract:
			if (wc == 6 && tri_pos_array_ids.count(w[i + 3]))
			{
				extract_src_array[w[i + 2]] = w[i + 3];
				extract_vc[w[i + 2]] = std::make_pair(w[i + 4], w[i + 5]);
			}
			break;
		case spv::OpCompositeConstruct:
			if (wc == 12 && vec9_float_types.count(w[i + 1]))
			{
				uint32_t expected_src = 0;
				bool ordered = true;
				for (uint32_t k = 0; k < 9; k++)
				{
					uint32_t comp_id = w[i + 3 + k];
					auto src_it = extract_src_array.find(comp_id);
					auto vc_it = extract_vc.find(comp_id);
					if (src_it == extract_src_array.end() || vc_it == extract_vc.end())
					{
						ordered = false;
						break;
					}
					if (k == 0)
						expected_src = src_it->second;
					else if (src_it->second != expected_src)
					{
						ordered = false;
						break;
					}
					if (vc_it->second.first != (k / 3) || vc_it->second.second != (k % 3))
					{
						ordered = false;
						break;
					}
				}
				if (ordered)
				{
					s.valid_vec9_tri_pos_constructs++;
					vec9_tri_pos_ids.insert(w[i + 2]);
				}
			}
			break;
		case spv::OpSelect:
			if (wc == 6 && vec9_float_types.count(w[i + 1]) &&
			    hit_object_is_hit_ids.count(w[i + 3]) &&
			    vec9_tri_pos_ids.count(w[i + 4]) &&
			    vec9_null_constants.count(w[i + 5]))
			{
				s.ho_guarded_tri_pos_selects++;
			}
			break;
		default:
			break;
		}

		i += wc;
	}

	for (const auto &kv : var_storage)
	{
		uint32_t vid = kv.first;
		uint32_t sc = kv.second;
		if (sc == spv::StorageClassInput)
		{
			auto bi = var_builtin.find(vid);
			if (bi != var_builtin.end())
				s.input_builtins.insert(bi->second);
		}
		else if (sc == spv::StorageClassWorkgroup)
		{
			auto pt = var_type.find(vid);
			if (pt != var_type.end())
			{
				auto pointee = ptr_pointee.find(pt->second);
				if (pointee != ptr_pointee.end())
				{
					auto len_it = array_len_id.find(pointee->second);
					if (len_it != array_len_id.end())
					{
						auto c_it = u32_constants.find(len_it->second);
						if (c_it != u32_constants.end() && c_it->second == 16384u)
							s.has_workgroup_array_16384 = true;
					}
				}
			}
		}
	}

	return s;
}

static dxil_spv_bool remap_srv_cb(void *, const dxil_spv_d3d_binding *d3d, dxil_spv_srv_vulkan_binding *vk)
{
	memset(vk, 0, sizeof(*vk));
	vk->buffer_binding.set = d3d->register_space;
	vk->buffer_binding.binding = d3d->register_index;
	vk->buffer_binding.descriptor_type = DXIL_SPV_VULKAN_DESCRIPTOR_TYPE_IDENTITY;
	return DXIL_SPV_TRUE;
}

static dxil_spv_bool remap_uav_cb(void *, const dxil_spv_uav_d3d_binding *d3d, dxil_spv_uav_vulkan_binding *vk)
{
	memset(vk, 0, sizeof(*vk));
	vk->buffer_binding.set = d3d->d3d_binding.register_space;
	vk->buffer_binding.binding = d3d->d3d_binding.register_index + 10;
	vk->buffer_binding.descriptor_type = DXIL_SPV_VULKAN_DESCRIPTOR_TYPE_SSBO;
	return DXIL_SPV_TRUE;
}

struct CompileResult
{
	dxil_spv_result res = DXIL_SPV_ERROR_GENERIC;
	std::vector<uint8_t> spv;
	std::string errors;
	unsigned group_shared_limit_bytes = 0;
};

static void capture_log_cb(void *userdata, dxil_spv_log_level level, const char *msg)
{
	if (level == DXIL_SPV_LOG_LEVEL_ERROR && userdata && msg)
	{
		auto *errors = static_cast<std::string *>(userdata);
		errors->append(msg);
	}
}

static CompileResult compile_dxil(const uint8_t *blob_data, size_t blob_size, const char *entry,
                                  const dxil_spv_option_base *extra_opt = nullptr)
{
	CompileResult out = {};
	dxil_spv_set_thread_log_callback(capture_log_cb, &out.errors);

	dxil_spv_parsed_blob blob = nullptr;
	out.res = dxil_spv_parse_dxil_blob(blob_data, blob_size, &blob);
	if (out.res != DXIL_SPV_SUCCESS || !blob)
	{
		dxil_spv_set_thread_log_callback(nullptr, nullptr);
		return out;
	}

	dxil_spv_converter conv = nullptr;
	out.res = dxil_spv_create_converter(blob, &conv);
	if (out.res != DXIL_SPV_SUCCESS || !conv)
	{
		dxil_spv_parsed_blob_free(blob);
		dxil_spv_set_thread_log_callback(nullptr, nullptr);
		return out;
	}

	if (entry)
		dxil_spv_converter_set_entry_point(conv, entry);

	dxil_spv_converter_set_srv_remapper(conv, remap_srv_cb, nullptr);
	dxil_spv_converter_set_uav_remapper(conv, remap_uav_cb, nullptr);

	if (extra_opt)
	{
		out.res = dxil_spv_converter_add_option(conv, extra_opt);
		if (out.res != DXIL_SPV_SUCCESS)
		{
			dxil_spv_converter_free(conv);
			dxil_spv_parsed_blob_free(blob);
			dxil_spv_set_thread_log_callback(nullptr, nullptr);
			return out;
		}
	}

	out.res = dxil_spv_converter_run(conv);
	if (out.res == DXIL_SPV_SUCCESS)
	{
		dxil_spv_compiled_spirv spv = {};
		if (dxil_spv_converter_get_compiled_spirv(conv, &spv) == DXIL_SPV_SUCCESS && spv.data && spv.size)
		{
			const uint8_t *bytes = static_cast<const uint8_t *>(spv.data);
			out.spv.assign(bytes, bytes + spv.size);
		}
		dxil_spv_converter_get_group_shared_limit_bytes(conv, &out.group_shared_limit_bytes);
	}

	dxil_spv_converter_free(conv);
	dxil_spv_parsed_blob_free(blob);
	dxil_spv_set_thread_log_callback(nullptr, nullptr);
	return out;
}

static void test_group_wave_index()
{
	auto r = compile_dxil(cs_group_wave_index_dxil, sizeof(cs_group_wave_index_dxil), nullptr);
	check("group_wave_index: convert succeeds", r.res == DXIL_SPV_SUCCESS && !r.spv.empty());
	if (r.spv.empty())
		return;

	auto scan = scan_spirv(r.spv.data(), r.spv.size());
	check("group_wave_index: CapabilityGroupNonUniform emitted",
	      scan.capabilities.count(spv::CapabilityGroupNonUniform) != 0);
	check("group_wave_index: BuiltInSubgroupId emitted",
	      scan.input_builtins.count(spv::BuiltInSubgroupId) != 0);
	check("group_wave_index: BuiltInNumSubgroups emitted",
	      scan.input_builtins.count(spv::BuiltInNumSubgroups) != 0);
	check("group_wave_index: omitted GroupSharedLimit reports 0", r.group_shared_limit_bytes == 0u);
	check("group_wave_index: spirv-val passes", validate_spirv("group_wave_index", r.spv.data(), r.spv.size()));
}

static void test_debug_break()
{
	check("debug_break: option supported",
	      dxil_spv_converter_supports_option(DXIL_SPV_OPTION_DEBUG_BREAK_BEHAVIOR) == DXIL_SPV_TRUE);

	{
		dxil_spv_option_debug_break_behavior bad_opt = {};
		bad_opt.base.type = DXIL_SPV_OPTION_DEBUG_BREAK_BEHAVIOR;
		bad_opt.behavior = static_cast<dxil_spv_debug_break_behavior>(99);
		auto r = compile_dxil(cs_debug_break_dxil, sizeof(cs_debug_break_dxil), nullptr, &bad_opt.base);
		check("debug_break: invalid behavior rejected", r.res == DXIL_SPV_ERROR_INVALID_ARGUMENT);
	}

	const dxil_spv_debug_break_behavior behaviors[3] = {
		DXIL_SPV_DEBUG_BREAK_BEHAVIOR_DEFAULT,
		DXIL_SPV_DEBUG_BREAK_BEHAVIOR_ALWAYS_BREAK,
		DXIL_SPV_DEBUG_BREAK_BEHAVIOR_FORCE_NOP,
	};
	const char *names[3] = { "default", "always_break", "force_nop" };

	for (int i = 0; i < 3; i++)
	{
		dxil_spv_option_debug_break_behavior opt = {};
		opt.base.type = DXIL_SPV_OPTION_DEBUG_BREAK_BEHAVIOR;
		opt.behavior = behaviors[i];

		auto r = compile_dxil(cs_debug_break_dxil, sizeof(cs_debug_break_dxil), nullptr, &opt.base);
		std::string prefix = std::string("debug_break[") + names[i] + "]: ";
		check((prefix + "convert succeeds").c_str(), r.res == DXIL_SPV_SUCCESS && !r.spv.empty());
		if (r.spv.empty())
			continue;

		auto scan = scan_spirv(r.spv.data(), r.spv.size());
		check((prefix + "IsDebuggingEnabled lowers to false").c_str(), scan.has_constant_false);
		if (behaviors[i] == DXIL_SPV_DEBUG_BREAK_BEHAVIOR_ALWAYS_BREAK)
		{
			check((prefix + "AlwaysBreak emits SPV_KHR_non_semantic_info + NonSemantic.DebugBreak").c_str(),
			      scan.extensions.count("SPV_KHR_non_semantic_info") != 0 &&
			      scan.ext_inst_imports.count("NonSemantic.DebugBreak") != 0 &&
			      scan.debug_break_ext_inst_count == 1);
		}
		else
		{
			check((prefix + "DebugBreak lowers to NOP (no NonSemantic.DebugBreak)").c_str(),
			      scan.ext_inst_imports.count("NonSemantic.DebugBreak") == 0 &&
			      scan.debug_break_ext_inst_count == 0);
		}
		check((prefix + "spirv-val passes").c_str(),
		      validate_spirv((std::string("debug_break_") + names[i]).c_str(), r.spv.data(), r.spv.size()));
	}
}

static void test_variable_groupshared()
{
	check("var_groupshared: null getter arguments rejected",
	      dxil_spv_converter_get_group_shared_limit_bytes(nullptr, nullptr) == DXIL_SPV_ERROR_INVALID_ARGUMENT);

	auto r = compile_dxil(cs_var_groupshared_dxil, sizeof(cs_var_groupshared_dxil), nullptr);
	check("var_groupshared: convert succeeds with GroupSharedLimit=24 and 64 KiB LDS",
	      r.res == DXIL_SPV_SUCCESS && !r.spv.empty());
	if (!r.spv.empty())
	{
		check("var_groupshared: get_group_shared_limit_bytes reports 65536",
		      r.group_shared_limit_bytes == 65536u);
		auto scan = scan_spirv(r.spv.data(), r.spv.size());
		check("var_groupshared: 64 KiB StorageClassWorkgroup array emitted", scan.has_workgroup_array_16384);
		check("var_groupshared: spirv-val passes", validate_spirv("var_groupshared", r.spv.data(), r.spv.size()));
	}

	auto r_misaligned = compile_dxil(cs_var_groupshared_misaligned_dxil, sizeof(cs_var_groupshared_misaligned_dxil), nullptr);
	check("var_groupshared: misaligned GroupSharedLimit (65538) rejected",
	      r_misaligned.res != DXIL_SPV_SUCCESS &&
	      r_misaligned.errors.find("GroupSharedLimit") != std::string::npos);

	auto r_bad_type = compile_dxil(cs_var_groupshared_bad_type_dxil, sizeof(cs_var_groupshared_bad_type_dxil), nullptr);
	check("var_groupshared: non-integer GroupSharedLimit metadata rejected",
	      r_bad_type.res != DXIL_SPV_SUCCESS &&
	      r_bad_type.errors.find("GroupSharedLimit") != std::string::npos);

	auto r_overflow = compile_dxil(cs_var_groupshared_overflow_dxil, sizeof(cs_var_groupshared_overflow_dxil), nullptr);
	check("var_groupshared: >UINT32_MAX GroupSharedLimit rejected",
	      r_overflow.res != DXIL_SPV_SUCCESS &&
	      r_overflow.errors.find("GroupSharedLimit") != std::string::npos);
}

static void test_rt_hit_pos_and_cluster_id()
{
	const char *entries[2] = { "ClosestHitMain", "AnyHitMain" };
	for (int i = 0; i < 2; i++)
	{
		auto r = compile_dxil(lib_rt_hit_pos_cluster_dxil, sizeof(lib_rt_hit_pos_cluster_dxil), entries[i]);
		std::string prefix = std::string("rt_hit[") + entries[i] + "]: ";
		check((prefix + "convert succeeds").c_str(), r.res == DXIL_SPV_SUCCESS && !r.spv.empty());
		if (r.spv.empty())
			continue;

		auto scan = scan_spirv(r.spv.data(), r.spv.size());
		check((prefix + "SPV_KHR_ray_tracing_position_fetch extension").c_str(),
		      scan.extensions.count("SPV_KHR_ray_tracing_position_fetch") != 0);
		check((prefix + "CapabilityRayTracingPositionFetchKHR").c_str(),
		      scan.capabilities.count(spv::CapabilityRayTracingPositionFetchKHR) != 0);
		check((prefix + "SPV_EXT_long_vector extension").c_str(),
		      scan.extensions.count("SPV_EXT_long_vector") != 0);
		check((prefix + "CapabilityLongVectorEXT").c_str(),
		      scan.capabilities.count(spv::CapabilityLongVectorEXT) != 0);
		check((prefix + "BuiltInHitTriangleVertexPositionsKHR").c_str(),
		      scan.input_builtins.count(spv::BuiltInHitTriangleVertexPositionsKHR) != 0);
		check((prefix + "<9 x float> vertex-major (0,0)..(2,2) extract order").c_str(),
		      scan.has_vec9_float && scan.valid_vec9_tri_pos_constructs == 1);
		check((prefix + "ClusterID lowers to 0xFFFFFFFF").c_str(),
		      scan.has_u32_all_ones && scan.input_builtins.count(spv::BuiltInClusterIDNV) == 0);
		check((prefix + "spirv-val passes").c_str(),
		      validate_spirv(entries[i], r.spv.data(), r.spv.size()));
	}
}

static void test_rayquery_pos_and_cluster_id()
{
	auto r = compile_dxil(cs_rayquery_pos_cluster_dxil, sizeof(cs_rayquery_pos_cluster_dxil), nullptr);
	check("rayquery: convert succeeds", r.res == DXIL_SPV_SUCCESS && !r.spv.empty());
	if (r.spv.empty())
		return;

	auto scan = scan_spirv(r.spv.data(), r.spv.size());
	check("rayquery: SPV_KHR_ray_tracing_position_fetch extension",
	      scan.extensions.count("SPV_KHR_ray_tracing_position_fetch") != 0);
	check("rayquery: CapabilityRayQueryPositionFetchKHR",
	      scan.capabilities.count(spv::CapabilityRayQueryPositionFetchKHR) != 0);
	check("rayquery: SPV_EXT_long_vector extension",
	      scan.extensions.count("SPV_EXT_long_vector") != 0);
	check("rayquery: CapabilityLongVectorEXT",
	      scan.capabilities.count(spv::CapabilityLongVectorEXT) != 0);
	check("rayquery: candidate (0) and committed (1) triangle vertex position ops emitted",
	      scan.rq_tri_pos_count == 2 && scan.rq_tri_pos_has_candidate && scan.rq_tri_pos_has_committed);
	check("rayquery: both <9 x float> constructs preserve vertex-major (0,0)..(2,2) order",
	      scan.has_vec9_float && scan.valid_vec9_tri_pos_constructs == 2);
	check("rayquery: candidate/committed ClusterID lowers to 0xFFFFFFFF", scan.has_u32_all_ones);
	check("rayquery: spirv-val passes", validate_spirv("rayquery_pos_cluster", r.spv.data(), r.spv.size()));
}

static void test_hitobject_pos_and_cluster_id()
{
	struct Case
	{
		const char *entry;
		unsigned expected_pos_ops;
	};
	const Case cases[3] = {
		{ "RayGenMain", 1 },
		{ "RayGenFromRayQuery", 1 },
		{ "RayGenMakeMissNop", 2 },
	};

	for (int i = 0; i < 3; i++)
	{
		auto r = compile_dxil(lib_hitobject_pos_cluster_dxil, sizeof(lib_hitobject_pos_cluster_dxil), cases[i].entry);
		std::string prefix = std::string("hitobject[") + cases[i].entry + "]: ";
		if (r.res != DXIL_SPV_SUCCESS)
			fprintf(stderr, "  %scompile failed (res=%d): %s\n", prefix.c_str(), int(r.res), r.errors.c_str());
		check((prefix + "convert succeeds").c_str(), r.res == DXIL_SPV_SUCCESS && !r.spv.empty());
		if (r.spv.empty())
			continue;

		auto scan = scan_spirv(r.spv.data(), r.spv.size());
		check((prefix + "SPV_EXT_shader_invocation_reorder extension").c_str(),
		      scan.extensions.count("SPV_EXT_shader_invocation_reorder") != 0);
		check((prefix + "CapabilityShaderInvocationReorderEXT").c_str(),
		      scan.capabilities.count(spv::CapabilityShaderInvocationReorderEXT) != 0);
		check((prefix + "SPV_KHR_ray_tracing_position_fetch extension").c_str(),
		      scan.extensions.count("SPV_KHR_ray_tracing_position_fetch") != 0);
		check((prefix + "CapabilityRayTracingPositionFetchKHR").c_str(),
		      scan.capabilities.count(spv::CapabilityRayTracingPositionFetchKHR) != 0);
		check((prefix + "SPV_EXT_long_vector extension").c_str(),
		      scan.extensions.count("SPV_EXT_long_vector") != 0);
		check((prefix + "CapabilityLongVectorEXT").c_str(),
		      scan.capabilities.count(spv::CapabilityLongVectorEXT) != 0);
		check((prefix + "OpHitObjectGetIntersectionTriangleVertexPositionsEXT count").c_str(),
		      scan.ho_tri_pos_count == cases[i].expected_pos_ops);
		check((prefix + "<9 x float> vertex-major (0,0)..(2,2) extract order").c_str(),
		      scan.has_vec9_float && scan.valid_vec9_tri_pos_constructs == cases[i].expected_pos_ops);
		check((prefix + "OpHitObjectIsHitEXT guards non-hit with zero <9 x float> OpSelect").c_str(),
		      scan.ho_guarded_tri_pos_selects == cases[i].expected_pos_ops);
		check((prefix + "HitObject_ClusterID lowers to 0xFFFFFFFF").c_str(), scan.has_u32_all_ones);
		check((prefix + "spirv-val passes").c_str(),
		      validate_spirv(cases[i].entry, r.spv.data(), r.spv.size()));
	}
}

static void test_linalg_refused()
{
	auto r = compile_dxil(cs_linalg_refuse_dxil, sizeof(cs_linalg_refuse_dxil), nullptr);
	check("linalg_322: unimplemented LinAlg opcode cleanly refused", r.res != DXIL_SPV_SUCCESS);
	check("linalg_322: clear Linear Algebra error logged",
	      r.errors.find("Linear Algebra") != std::string::npos && r.errors.find("322") != std::string::npos);
}

int main(int argc, char **argv)
{
	g_spirv_val = getenv("DXIL_SPV_SPIRV_VAL");
	if (!g_spirv_val || !g_spirv_val[0])
		g_spirv_val = getenv("SPIRV_VAL");
	for (int i = 1; i < argc; i++)
	{
		if (strcmp(argv[i], "--spirv-val") == 0 && i + 1 < argc)
			g_spirv_val = argv[++i];
	}

	dxil_spv_begin_thread_allocator_context();

	test_group_wave_index();
	test_debug_break();
	test_variable_groupshared();
	test_rt_hit_pos_and_cluster_id();
	test_rayquery_pos_and_cluster_id();
	test_hitobject_pos_and_cluster_id();
	test_linalg_refused();

	dxil_spv_end_thread_allocator_context();

	printf("Total checks: %d, failures: %d%s\n", g_checks, g_fails,
	       (g_spirv_val && g_spirv_val[0]) ? " (with spirv-val)" : " (no spirv-val)");
	return g_fails == 0 ? 0 : 1;
}
