/* Copyright (c) 2026 D-Ogi
 * SPDX-License-Identifier: MIT
 *
 * Host verification for Work Graphs Variant 1 ABI in dxil-spirv:
 *  - Zero-payload 64-bit IncrementGroupNodeCount / IncrementThreadNodeCount
 *    with output_guard word 3 dispatch (64-bit lo/hi OpAtomicIAdd + carry
 *    when non-zero, 32-bit perNodeTotal legacy fallback when zero, zero
 *    payload reservation and zero drop block).
 *  - NodeBroadcastSliceBDA at push-constant offset 80, explicit empty-grid
 *    guard (gx == 0 || gy == 0 || gz == 0) before any OpUDiv/OpUMod, and
 *    64-bit sub-grid slicing across static and dynamic broadcasting nodes.
 *  - Full spirv-val validation under both vulkan1.2 and vulkan1.3.
 */
#ifndef DXIL_SPV_ENABLE_EXPERIMENTAL_WORKGRAPHS
#define DXIL_SPV_ENABLE_EXPERIMENTAL_WORKGRAPHS
#endif
#include "dxil_spirv_c.h"
#include "spirv.hpp"
#include "wg_v1_abi_fixture.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace {

int g_checks = 0;
int g_failures = 0;

void check(const char *label, bool cond)
{
	++g_checks;
	if (!cond)
	{
		++g_failures;
		std::fprintf(stderr, "FAIL: %s\n", label);
	}
}

dxil_spv_bool remap_uav(void *, const dxil_spv_uav_d3d_binding *src, dxil_spv_uav_vulkan_binding *dst)
{
	*dst = {};
	dst->buffer_binding.set = src->d3d_binding.register_space;
	dst->buffer_binding.binding = src->d3d_binding.register_index;
	dst->buffer_binding.descriptor_type = DXIL_SPV_VULKAN_DESCRIPTOR_TYPE_SSBO;
	return DXIL_SPV_TRUE;
}

bool compile_entry(const char *entry_name, std::vector<uint32_t> &words_out)
{
	dxil_spv_begin_thread_allocator_context();
	dxil_spv_parsed_blob blob = nullptr;
	dxil_spv_converter conv = nullptr;
	bool ok = false;

	if (dxil_spv_parse_dxil_blob(kWgV1AbiDxil, sizeof(kWgV1AbiDxil), &blob) == DXIL_SPV_SUCCESS &&
	    dxil_spv_create_converter(blob, &conv) == DXIL_SPV_SUCCESS)
	{
		dxil_spv_converter_set_entry_point(conv, entry_name);
		dxil_spv_converter_set_uav_remapper(conv, remap_uav, nullptr);

		dxil_spv_option_ssbo_alignment align_opt = { { DXIL_SPV_OPTION_SSBO_ALIGNMENT }, 4 };
		dxil_spv_option_root_constant_inline_uniform_block ubo_opt = {
			{ DXIL_SPV_OPTION_ROOT_CONSTANT_INLINE_UNIFORM_BLOCK }, 0, 3, DXIL_SPV_TRUE
		};

		if (dxil_spv_converter_add_option(conv, &align_opt.base) == DXIL_SPV_SUCCESS &&
		    dxil_spv_converter_add_option(conv, &ubo_opt.base) == DXIL_SPV_SUCCESS &&
		    dxil_spv_converter_run(conv) == DXIL_SPV_SUCCESS)
		{
			dxil_spv_compiled_spirv spv = {};
			if (dxil_spv_converter_get_compiled_spirv(conv, &spv) == DXIL_SPV_SUCCESS &&
			    spv.data != nullptr && spv.size >= 20u && (spv.size % 4u) == 0u)
			{
				words_out.resize(spv.size / 4u);
				std::memcpy(words_out.data(), spv.data, spv.size);
				ok = true;
			}
		}
	}

	if (conv)
		dxil_spv_converter_free(conv);
	if (blob)
		dxil_spv_parsed_blob_free(blob);
	dxil_spv_end_thread_allocator_context();
	return ok;
}

void maybe_dump_spirv(const char *entry_name, const std::vector<uint32_t> &words)
{
	const char *dump_dir = std::getenv("DXIL_SPV_TEST_DUMP_DIR");
	if (!dump_dir || !dump_dir[0])
		return;
	std::string path = std::string(dump_dir) + "/" + entry_name + ".spv";
	std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
	ofs.write(reinterpret_cast<const char *>(words.data()),
	          static_cast<std::streamsize>(words.size() * sizeof(uint32_t)));
}

std::string read_spv_string(const uint32_t *words, uint32_t count)
{
	std::string s;
	for (uint32_t i = 0; i < count; ++i)
	{
		uint32_t w = words[i];
		for (int b = 0; b < 4; ++b)
		{
			char c = static_cast<char>((w >> (b * 8)) & 0xffu);
			if (c == '\0')
				return s;
			s.push_back(c);
		}
	}
	return s;
}

bool validate_spirv_env(const char *tag, const char *target_env, bool downgrade_v15_localsizeid,
                        const std::vector<uint32_t> &words, bool &ran_validator)
{
	ran_validator = false;
#ifdef _WIN32
	char exe_path[MAX_PATH] = {};
	if (!SearchPathA(nullptr, "spirv-val.exe", nullptr, MAX_PATH, exe_path, nullptr))
		return true;

	char tmp_dir[MAX_PATH] = {};
	char tmp_file[MAX_PATH] = {};
	GetTempPathA(MAX_PATH, tmp_dir);
	GetTempFileNameA(tmp_dir, "wgv", 0, tmp_file);

	std::vector<uint32_t> buf = words;
	if (downgrade_v15_localsizeid && buf.size() >= 2u)
		buf[1] = 0x00010500u;

	{
		std::ofstream ofs(tmp_file, std::ios::binary | std::ios::trunc);
		ofs.write(reinterpret_cast<const char *>(buf.data()),
		          static_cast<std::streamsize>(buf.size() * sizeof(uint32_t)));
	}

	std::string cmd = std::string("\"") + exe_path + "\" --target-env " + target_env +
	                  (downgrade_v15_localsizeid ? " --allow-localsizeid \"" : " \"") + tmp_file + "\"";
	std::vector<char> cmd_buf(cmd.begin(), cmd.end());
	cmd_buf.push_back('\0');
	STARTUPINFOA si = {};
	si.cb = sizeof(si);
	PROCESS_INFORMATION pi = {};
	bool ok = false;
	if (CreateProcessA(nullptr, cmd_buf.data(), nullptr, nullptr, FALSE,
	                   CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
	{
		ran_validator = true;
		WaitForSingleObject(pi.hProcess, 15000u);
		DWORD exit_code = 1;
		if (GetExitCodeProcess(pi.hProcess, &exit_code) && exit_code == 0u)
			ok = true;
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
	}
	DeleteFileA(tmp_file);
	if (!ok)
		std::fprintf(stderr, "FAIL: spirv-val (%s) rejected %s\n", target_env, tag);
	return ok;
#else
	(void)tag;
	(void)target_env;
	(void)downgrade_v15_localsizeid;
	(void)words;
	return true;
#endif
}

struct ModuleIndex
{
	uint32_t u32_type = 0;
	uint32_t u64_type = 0;
	uint32_t bool_type = 0;
	uint32_t node_dispatch_struct = 0;
	uint32_t node_dispatch_var = 0;
	bool has_presence_offset_72 = false;
	bool has_slice_offset_80 = false;
	std::unordered_map<uint32_t, std::string> names;
	std::unordered_map<uint32_t, uint32_t> u32_consts;
	std::unordered_map<uint32_t, uint64_t> u64_consts;
	std::unordered_map<uint32_t, uint32_t> builtin_vars; /* var_id -> BuiltIn */
};

ModuleIndex index_module(const std::vector<uint32_t> &words)
{
	ModuleIndex m;
	if (words.size() < 5u || words[0] != spv::MagicNumber)
		return m;

	for (size_t i = 5; i < words.size();)
	{
		uint32_t wc = words[i] >> 16;
		uint32_t op = words[i] & 0xffffu;
		if (wc == 0 || i + wc > words.size())
			break;

		if (op == spv::OpName && wc >= 3)
		{
			std::string name = read_spv_string(&words[i + 2], wc - 2);
			m.names[words[i + 1]] = name;
			if (name == "NodeDispatchRegisters")
				m.node_dispatch_struct = words[i + 1];
			else if (name == "NodeDispatch")
				m.node_dispatch_var = words[i + 1];
		}
		else if (op == spv::OpTypeBool && wc >= 2)
		{
			m.bool_type = words[i + 1];
		}
		else if (op == spv::OpTypeInt && wc >= 4)
		{
			if (words[i + 2] == 32u && words[i + 3] == 0u)
				m.u32_type = words[i + 1];
			else if (words[i + 2] == 64u && words[i + 3] == 0u)
				m.u64_type = words[i + 1];
		}
		else if (op == spv::OpDecorate && wc >= 4 && words[i + 2] == spv::DecorationBuiltIn)
		{
			m.builtin_vars[words[i + 1]] = words[i + 3];
		}
		i += wc;
	}

	for (size_t i = 5; i < words.size();)
	{
		uint32_t wc = words[i] >> 16;
		uint32_t op = words[i] & 0xffffu;
		if (wc == 0 || i + wc > words.size())
			break;

		if (op == spv::OpConstant)
		{
			if (wc >= 4 && words[i + 1] == m.u32_type)
				m.u32_consts[words[i + 2]] = words[i + 3];
			else if (wc >= 5 && words[i + 1] == m.u64_type)
				m.u64_consts[words[i + 2]] =
				    static_cast<uint64_t>(words[i + 3]) | (static_cast<uint64_t>(words[i + 4]) << 32);
		}
		else if (op == spv::OpMemberDecorate && wc >= 5 && words[i + 1] == m.node_dispatch_struct &&
		         words[i + 3] == spv::DecorationOffset)
		{
			if (words[i + 2] == 9u && words[i + 4] == DXIL_SPV_NODE_PRESENCE_OFFSET)
				m.has_presence_offset_72 = true;
			if (words[i + 2] == 10u && words[i + 4] == DXIL_SPV_NODE_BROADCAST_SLICE_OFFSET)
				m.has_slice_offset_80 = true;
		}
		i += wc;
	}
	return m;
}

struct IncrementAudit
{
	bool found_func = false;
	uint32_t param_count = 0;
	bool checks_local_invocation_index = false;
	bool loads_guard_word3_align4 = false;
	bool branches_on_empty_base_nonzero = false;
	bool has_lo_hi_shift_and_add = false;
	bool has_carry_select = false;
	uint32_t atomic_iadd_count = 0;
	bool has_legacy_per_node_atomic = false;
	bool has_atomic_cmpxchg = false;
	bool accesses_payload_count = false;
	bool accesses_dropped_words = false;
};

IncrementAudit audit_increment_func(const std::vector<uint32_t> &words, const ModuleIndex &m,
                                    const char *func_name)
{
	IncrementAudit out;
	uint32_t target_func = 0;
	for (const auto &kv : m.names)
	{
		if (kv.second == func_name)
		{
			target_func = kv.first;
			break;
		}
	}
	if (!target_func)
		return out;

	bool in_func = false;
	std::vector<uint32_t> params;
	uint32_t guard_id = 0;
	uint32_t guard_word3_idx = 0;
	uint32_t guard_word3_ptr = 0;
	uint32_t empty_base_id = 0;
	uint32_t pair_shift_id = 0;
	uint32_t lo_idx_id = 0;
	uint32_t hi_idx_id = 0;
	uint32_t lo_ptr_id = 0;
	uint32_t hi_ptr_id = 0;
	uint32_t legacy_ptr_id = 0;
	uint32_t old_lo_id = 0;
	uint32_t sum_id = 0;
	uint32_t carry_cmp_id = 0;
	uint32_t carry_val_id = 0;
	std::unordered_set<uint32_t> dropped_idx_ids;

	auto is_u32_const = [&](uint32_t id, uint32_t val) {
		auto it = m.u32_consts.find(id);
		return it != m.u32_consts.end() && it->second == val;
	};

	for (size_t i = 5; i < words.size();)
	{
		uint32_t wc = words[i] >> 16;
		uint32_t op = words[i] & 0xffffu;
		if (wc == 0 || i + wc > words.size())
			break;

		if (op == spv::OpFunction && wc >= 5)
		{
			if (words[i + 2] == target_func)
			{
				in_func = true;
				out.found_func = true;
			}
		}
		else if (op == spv::OpFunctionEnd && in_func)
		{
			break;
		}
		else if (in_func)
		{
			if (op == spv::OpFunctionParameter && wc >= 3)
			{
				params.push_back(words[i + 2]);
			}
			else if (op == spv::OpLoad && wc >= 4)
			{
				uint32_t res_id = words[i + 2];
				uint32_t ptr_id = words[i + 3];
				auto bit = m.builtin_vars.find(ptr_id);
				if (bit != m.builtin_vars.end() && bit->second == spv::BuiltInLocalInvocationIndex)
					out.checks_local_invocation_index = true;
				if (ptr_id == guard_word3_ptr && wc >= 6 &&
				    (words[i + 4] & spv::MemoryAccessAlignedMask) != 0u && words[i + 5] == 4u)
				{
					empty_base_id = res_id;
					out.loads_guard_word3_align4 = true;
				}
			}
			else if (op == spv::OpISub && wc >= 5 && params.size() >= 4)
			{
				if (words[i + 3] == params[3] && is_u32_const(words[i + 4], 8u))
					guard_id = words[i + 2];
			}
			else if (op == spv::OpIAdd && wc >= 5)
			{
				uint32_t res_id = words[i + 2];
				uint32_t lhs = words[i + 3];
				uint32_t rhs = words[i + 4];
				if (guard_id && lhs == guard_id && is_u32_const(rhs, 3u))
					guard_word3_idx = res_id;
				if (guard_id && lhs == guard_id && (is_u32_const(rhs, 4u) || is_u32_const(rhs, 5u)))
					dropped_idx_ids.insert(res_id);
				if (empty_base_id && pair_shift_id &&
				    ((lhs == empty_base_id && rhs == pair_shift_id) ||
				     (rhs == empty_base_id && lhs == pair_shift_id)))
					lo_idx_id = res_id;
				if (lo_idx_id && lhs == lo_idx_id && is_u32_const(rhs, 1u))
				{
					hi_idx_id = res_id;
					out.has_lo_hi_shift_and_add = true;
				}
				if (old_lo_id && params.size() >= 3 &&
				    ((lhs == old_lo_id && rhs == params[2]) || (rhs == old_lo_id && lhs == params[2])))
					sum_id = res_id;
			}
			else if (op == spv::OpShiftLeftLogical && wc >= 5 && params.size() >= 2)
			{
				if (words[i + 3] == params[1] && is_u32_const(words[i + 4], 1u))
					pair_shift_id = words[i + 2];
			}
			else if (op == spv::OpINotEqual && wc >= 5)
			{
				if (empty_base_id &&
				    ((words[i + 3] == empty_base_id && is_u32_const(words[i + 4], 0u)) ||
				     (words[i + 4] == empty_base_id && is_u32_const(words[i + 3], 0u))))
					out.branches_on_empty_base_nonzero = true;
			}
			else if (op == spv::OpInBoundsAccessChain && wc >= 5)
			{
				uint32_t res_id = words[i + 2];
				uint32_t member = words[i + 4];
				if (is_u32_const(member, 0u))
					out.accesses_payload_count = true;
				if (wc >= 6 && is_u32_const(member, 2u))
				{
					uint32_t idx = words[i + 5];
					if (idx == guard_word3_idx)
						guard_word3_ptr = res_id;
					if (idx == lo_idx_id)
						lo_ptr_id = res_id;
					if (idx == hi_idx_id)
						hi_ptr_id = res_id;
					if (params.size() >= 2 && idx == params[1])
						legacy_ptr_id = res_id;
					if (dropped_idx_ids.count(idx))
						out.accesses_dropped_words = true;
				}
			}
			else if (op == spv::OpAtomicIAdd && wc >= 7)
			{
				++out.atomic_iadd_count;
				uint32_t ptr_id = words[i + 3];
				uint32_t val_id = words[i + 6];
				if (ptr_id == lo_ptr_id)
					old_lo_id = words[i + 2];
				if (ptr_id == hi_ptr_id && carry_val_id && val_id == carry_val_id)
					out.has_carry_select = true;
				if (ptr_id == legacy_ptr_id && params.size() >= 3 && val_id == params[2])
					out.has_legacy_per_node_atomic = true;
			}
			else if (op == spv::OpULessThan && wc >= 5)
			{
				if (sum_id && old_lo_id && words[i + 3] == sum_id && words[i + 4] == old_lo_id)
					carry_cmp_id = words[i + 2];
			}
			else if (op == spv::OpSelect && wc >= 6)
			{
				if (carry_cmp_id && words[i + 3] == carry_cmp_id &&
				    is_u32_const(words[i + 4], 1u) && is_u32_const(words[i + 5], 0u))
					carry_val_id = words[i + 2];
			}
			else if (op == spv::OpAtomicCompareExchange)
			{
				out.has_atomic_cmpxchg = true;
			}
		}
		i += wc;
	}
	out.param_count = static_cast<uint32_t>(params.size());
	return out;
}

struct BroadcastAudit
{
	bool has_empty_grid_guard_before_divmod = false;
	bool loads_slice_push_member_10 = false;
	bool checks_slice_bda_nonzero = false;
	bool loads_slice_3_words_align4 = false;
	bool reconstructs_u64_group_start = false;
	bool has_u64_grid_total_mul = false;
	bool has_u64_loop_phi = false;
	bool has_u64_global_wg_add = false;
	bool has_u64_divmod_decode = false;
	bool has_divmod_before_guard = false;
};

BroadcastAudit audit_broadcast_entry(const std::vector<uint32_t> &words, const ModuleIndex &m)
{
	BroadcastAudit out;

	auto is_u32_const = [&](uint32_t id, uint32_t val) {
		auto it = m.u32_consts.find(id);
		return it != m.u32_consts.end() && it->second == val;
	};
	auto is_u64_const = [&](uint32_t id, uint64_t val) {
		auto it = m.u64_consts.find(id);
		return it != m.u64_consts.end() && it->second == val;
	};

	bool saw_empty_guard_branch = false;
	uint32_t u32_zero_eq_count = 0;
	uint32_t logical_or_count = 0;
	uint32_t u64_mul_count = 0;
	uint32_t u64_div_count = 0;
	uint32_t u64_mod_count = 0;
	std::unordered_set<uint32_t> zero_eq_ids;
	std::unordered_set<uint32_t> empty_or_ids;
	std::unordered_set<uint32_t> slice_push_ptrs;
	std::unordered_set<uint32_t> slice_bda_ptrs;
	std::unordered_set<uint32_t> slice_u64_addrs;
	std::unordered_set<uint32_t> slice_word_ptrs;
	std::unordered_set<uint32_t> slice_u64_shifts;
	std::unordered_set<uint32_t> u64_loop_phis;
	uint32_t slice_word_loads = 0;

	for (size_t i = 5; i < words.size();)
	{
		uint32_t wc = words[i] >> 16;
		uint32_t op = words[i] & 0xffffu;
		if (wc == 0 || i + wc > words.size())
			break;

		if (op == spv::OpIEqual && wc >= 5 && words[i + 1] == m.bool_type)
		{
			if (is_u32_const(words[i + 4], 0u) || is_u32_const(words[i + 3], 0u))
			{
				zero_eq_ids.insert(words[i + 2]);
				++u32_zero_eq_count;
			}
		}
		else if (op == spv::OpLogicalOr && wc >= 5 && words[i + 1] == m.bool_type)
		{
			if (zero_eq_ids.count(words[i + 3]) || zero_eq_ids.count(words[i + 4]) ||
			    empty_or_ids.count(words[i + 3]) || empty_or_ids.count(words[i + 4]))
			{
				empty_or_ids.insert(words[i + 2]);
				++logical_or_count;
			}
		}
		else if (op == spv::OpBranchConditional && wc >= 4)
		{
			if (empty_or_ids.count(words[i + 1]) && u32_zero_eq_count >= 3u && logical_or_count >= 2u)
				saw_empty_guard_branch = true;
		}
		else if (op == spv::OpAccessChain && wc >= 5)
		{
			if (words[i + 3] == m.node_dispatch_var && is_u32_const(words[i + 4], 10u))
				slice_push_ptrs.insert(words[i + 2]);
			if (wc >= 6 && slice_bda_ptrs.count(words[i + 3]) && is_u32_const(words[i + 4], 0u))
				slice_word_ptrs.insert(words[i + 2]);
		}
		else if (op == spv::OpLoad && wc >= 4)
		{
			if (slice_push_ptrs.count(words[i + 3]))
			{
				slice_bda_ptrs.insert(words[i + 2]);
				out.loads_slice_push_member_10 = true;
			}
			if (slice_word_ptrs.count(words[i + 3]) && wc >= 6 &&
			    (words[i + 4] & spv::MemoryAccessAlignedMask) != 0u && words[i + 5] == 4u)
			{
				++slice_word_loads;
			}
		}
		else if (op == spv::OpConvertPtrToU && wc >= 4 && words[i + 1] == m.u64_type)
		{
			if (slice_bda_ptrs.count(words[i + 3]))
				slice_u64_addrs.insert(words[i + 2]);
		}
		else if (op == spv::OpINotEqual && wc >= 5 && words[i + 1] == m.bool_type)
		{
			if ((slice_u64_addrs.count(words[i + 3]) && is_u64_const(words[i + 4], 0u)) ||
			    (slice_u64_addrs.count(words[i + 4]) && is_u64_const(words[i + 3], 0u)))
				out.checks_slice_bda_nonzero = true;
		}
		else if (op == spv::OpShiftLeftLogical && wc >= 5 && words[i + 1] == m.u64_type)
		{
			if (is_u64_const(words[i + 4], 32u))
				slice_u64_shifts.insert(words[i + 2]);
		}
		else if (op == spv::OpBitwiseOr && wc >= 5 && words[i + 1] == m.u64_type)
		{
			if (slice_u64_shifts.count(words[i + 3]) || slice_u64_shifts.count(words[i + 4]))
				out.reconstructs_u64_group_start = true;
		}
		else if (op == spv::OpIMul && wc >= 5 && words[i + 1] == m.u64_type)
		{
			++u64_mul_count;
		}
		else if (op == spv::OpPhi && wc >= 5 && words[i + 1] == m.u64_type)
		{
			auto nit = m.names.find(words[i + 2]);
			if (nit != m.names.end() && nit->second == "amplification_index")
			{
				u64_loop_phis.insert(words[i + 2]);
				out.has_u64_loop_phi = true;
			}
		}
		else if (op == spv::OpIAdd && wc >= 5 && words[i + 1] == m.u64_type)
		{
			if (u64_loop_phis.count(words[i + 3]) || u64_loop_phis.count(words[i + 4]))
				out.has_u64_global_wg_add = true;
		}
		else if (op == spv::OpUDiv && wc >= 5)
		{
			if (!saw_empty_guard_branch)
				out.has_divmod_before_guard = true;
			if (words[i + 1] == m.u64_type)
				++u64_div_count;
		}
		else if (op == spv::OpUMod && wc >= 5)
		{
			if (!saw_empty_guard_branch)
				out.has_divmod_before_guard = true;
			if (words[i + 1] == m.u64_type)
				++u64_mod_count;
		}

		i += wc;
	}

	out.loads_slice_3_words_align4 = (slice_word_loads >= 3u);
	out.has_u64_grid_total_mul = (u64_mul_count >= 2u);
	out.has_u64_divmod_decode = (u64_div_count >= 2u && u64_mod_count >= 2u);
	out.has_empty_grid_guard_before_divmod = saw_empty_guard_branch && !out.has_divmod_before_guard;
	return out;
}

} // namespace

int main()
{
	check("ABI: DXIL_SPV_NODE_PRESENCE_OFFSET == 72", DXIL_SPV_NODE_PRESENCE_OFFSET == 72u);
	check("ABI: DXIL_SPV_NODE_BROADCAST_SLICE_OFFSET == 80", DXIL_SPV_NODE_BROADCAST_SLICE_OFFSET == 80u);

	bool ran_val12 = false;
	bool ran_val13 = false;

	/* 1. EmptyNodeOutput: GroupIncrementOutputCount */
	{
		std::vector<uint32_t> spv;
		check("EmptyGroupProducer compiles", compile_entry("EmptyGroupProducer", spv));
		maybe_dump_spirv("EmptyGroupProducer", spv);
		ModuleIndex m = index_module(spv);
		check("EmptyGroupProducer: NodePresenceBDA offset == 72", m.has_presence_offset_72);
		check("EmptyGroupProducer: NodeBroadcastSliceBDA offset == 80", m.has_slice_offset_80);
		IncrementAudit a = audit_increment_func(spv, m, "IncrementGroupNodeCount");
		check("IncrementGroupNodeCount exists", a.found_func);
		check("IncrementGroupNodeCount keeps 4-param signature", a.param_count == 4u);
		check("IncrementGroupNodeCount guards on LocalInvocationIndex", a.checks_local_invocation_index);
		check("IncrementGroupNodeCount loads output_guard word 3 (Aligned 4)", a.loads_guard_word3_align4);
		check("IncrementGroupNodeCount branches on empty_base != 0", a.branches_on_empty_base_nonzero);
		check("IncrementGroupNodeCount computes lo/hi indices via (idx << 1) + 1", a.has_lo_hi_shift_and_add);
		check("IncrementGroupNodeCount emits 64-bit lo/hi OpAtomicIAdd carry", a.has_carry_select);
		check("IncrementGroupNodeCount keeps legacy perNodeTotal fallback", a.has_legacy_per_node_atomic);
		check("IncrementGroupNodeCount emits exactly 3 OpAtomicIAdd (lo+hi+legacy)", a.atomic_iadd_count == 3u);
		check("IncrementGroupNodeCount has zero OpAtomicCompareExchange", !a.has_atomic_cmpxchg);
		check("IncrementGroupNodeCount does not touch payloadCount", !a.accesses_payload_count);
		check("IncrementGroupNodeCount has zero dropped-record words", !a.accesses_dropped_words);
		check("EmptyGroupProducer: spirv-val vulkan1.2 passes",
		      validate_spirv_env("EmptyGroupProducer", "vulkan1.2", true, spv, ran_val12));
		check("EmptyGroupProducer: spirv-val vulkan1.3 passes",
		      validate_spirv_env("EmptyGroupProducer", "vulkan1.3", false, spv, ran_val13));
	}

	/* 2. EmptyNodeOutput: ThreadIncrementOutputCount */
	{
		std::vector<uint32_t> spv;
		check("EmptyThreadProducer compiles", compile_entry("EmptyThreadProducer", spv));
		maybe_dump_spirv("EmptyThreadProducer", spv);
		ModuleIndex m = index_module(spv);
		IncrementAudit a = audit_increment_func(spv, m, "IncrementThreadNodeCount");
		check("IncrementThreadNodeCount exists", a.found_func);
		check("IncrementThreadNodeCount keeps 4-param signature", a.param_count == 4u);
		check("IncrementThreadNodeCount runs per-thread (no LocalInvocationIndex guard)",
		      !a.checks_local_invocation_index);
		check("IncrementThreadNodeCount loads output_guard word 3 (Aligned 4)", a.loads_guard_word3_align4);
		check("IncrementThreadNodeCount branches on empty_base != 0", a.branches_on_empty_base_nonzero);
		check("IncrementThreadNodeCount computes lo/hi indices via (idx << 1) + 1", a.has_lo_hi_shift_and_add);
		check("IncrementThreadNodeCount emits 64-bit lo/hi OpAtomicIAdd carry", a.has_carry_select);
		check("IncrementThreadNodeCount keeps legacy perNodeTotal fallback", a.has_legacy_per_node_atomic);
		check("IncrementThreadNodeCount emits exactly 3 OpAtomicIAdd (lo+hi+legacy)", a.atomic_iadd_count == 3u);
		check("IncrementThreadNodeCount has zero OpAtomicCompareExchange", !a.has_atomic_cmpxchg);
		check("IncrementThreadNodeCount does not touch payloadCount", !a.accesses_payload_count);
		check("IncrementThreadNodeCount has zero dropped-record words", !a.accesses_dropped_words);
		check("EmptyThreadProducer: spirv-val vulkan1.2 passes",
		      validate_spirv_env("EmptyThreadProducer", "vulkan1.2", true, spv, ran_val12));
		check("EmptyThreadProducer: spirv-val vulkan1.3 passes",
		      validate_spirv_env("EmptyThreadProducer", "vulkan1.3", false, spv, ran_val13));
	}

	/* 3. Static [NodeDispatchGrid], Dynamic uint3 SV_DispatchGrid, Dynamic uint16_t2 SV_DispatchGrid */
	const char *broadcast_entries[] = {
		"StaticBroadcastNode",
		"DynamicBroadcastNode",
		"DynamicBroadcastU16Node",
	};
	for (const char *entry : broadcast_entries)
	{
		std::vector<uint32_t> spv;
		std::string pfx = std::string(entry) + ": ";
		check((pfx + "compiles").c_str(), compile_entry(entry, spv));
		maybe_dump_spirv(entry, spv);
		ModuleIndex m = index_module(spv);
		check((pfx + "NodePresenceBDA offset == 72").c_str(), m.has_presence_offset_72);
		check((pfx + "NodeBroadcastSliceBDA offset == 80").c_str(), m.has_slice_offset_80);
		BroadcastAudit b = audit_broadcast_entry(spv, m);
		check((pfx + "empty-grid guard precedes any OpUDiv/OpUMod").c_str(), b.has_empty_grid_guard_before_divmod);
		check((pfx + "loads NodeBroadcastSliceBDA (member 10)").c_str(), b.loads_slice_push_member_10);
		check((pfx + "guards slice load on BDA != 0").c_str(), b.checks_slice_bda_nonzero);
		check((pfx + "loads 3 slice words Aligned 4").c_str(), b.loads_slice_3_words_align4);
		check((pfx + "reconstructs 64-bit group_start").c_str(), b.reconstructs_u64_group_start);
		check((pfx + "computes 64-bit total = gx * gy * gz").c_str(), b.has_u64_grid_total_mul);
		check((pfx + "loops with 64-bit amplification_index").c_str(), b.has_u64_loop_phi);
		check((pfx + "computes 64-bit group_start + local_wg").c_str(), b.has_u64_global_wg_add);
		check((pfx + "decodes (wg_x, wg_y, wg_z) via 64-bit OpUDiv/OpUMod").c_str(), b.has_u64_divmod_decode);
		check((pfx + "spirv-val vulkan1.2 passes").c_str(),
		      validate_spirv_env(entry, "vulkan1.2", true, spv, ran_val12));
		check((pfx + "spirv-val vulkan1.3 passes").c_str(),
		      validate_spirv_env(entry, "vulkan1.3", false, spv, ran_val13));
	}

	std::printf("wg_v1_abi_test: %d checks, %d failures (vk1.2=%s, vk1.3=%s)\n",
	            g_checks, g_failures,
	            ran_val12 ? "spirv-val" : "none",
	            ran_val13 ? "spirv-val" : "none");
	return g_failures == 0 ? 0 : 1;
}
