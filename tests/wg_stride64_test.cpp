/* Copyright (c) 2026 D-Ogi
 * SPDX-License-Identifier: MIT
 *
 * Host verification that work graph entry record offset lowering uses full
 * 64-bit unsigned arithmetic for Records.StrideInBytes across broadcasting
 * and coalescing entry nodes, while keeping NodeDispatchRegisters ABI offsets
 * intact (NodePayloadStrideOrOffsetsBDA at 24, NodePresenceBDA at 72).
 */
#define DXIL_SPV_ENABLE_EXPERIMENTAL_WORKGRAPHS
#include "dxil_spirv_c.h"
#include "spirv.hpp"
#include "wg_stride64_fixture.h"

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

	if (dxil_spv_parse_dxil_blob(kWgStride64Dxil, sizeof(kWgStride64Dxil), &blob) == DXIL_SPV_SUCCESS &&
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

bool validate_spirv(const char *tag, const std::vector<uint32_t> &words, bool &ran_validator)
{
	ran_validator = false;
#ifdef _WIN32
	char exe_path[MAX_PATH] = {};
	if (!SearchPathA(nullptr, "spirv-val.exe", nullptr, MAX_PATH, exe_path, nullptr))
		return true;

	char tmp_dir[MAX_PATH] = {};
	char tmp_file[MAX_PATH] = {};
	GetTempPathA(MAX_PATH, tmp_dir);
	GetTempFileNameA(tmp_dir, "wg6", 0, tmp_file);

	{
		std::ofstream ofs(tmp_file, std::ios::binary | std::ios::trunc);
		ofs.write(reinterpret_cast<const char *>(words.data()),
		          static_cast<std::streamsize>(words.size() * sizeof(uint32_t)));
	}

	std::string cmd = std::string("\"") + exe_path + "\" --target-env vulkan1.3 \"" + tmp_file + "\"";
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
		std::fprintf(stderr, "FAIL: spirv-val rejected %s\n", tag);
	return ok;
#else
	(void)tag;
	(void)words;
	return true;
#endif
}

struct SpirvAudit
{
	bool has_stride_offset_24 = false;
	bool has_presence_offset_72 = false;
	bool stride_var_is_u64 = false;
	bool indirect_stride_load_u64_align8 = false;
	bool has_u64_stride_mul_with_uconvert = false;
	bool has_u64_add_after_mul = false;
	bool has_u32_stride_mul = false;
};

SpirvAudit audit_spirv(const std::vector<uint32_t> &words)
{
	SpirvAudit out;
	if (words.size() < 5u || words[0] != spv::MagicNumber)
		return out;

	uint32_t u32_type = 0;
	uint32_t u64_type = 0;
	uint32_t node_dispatch_struct = 0;
	uint32_t stride_var_id = 0;
	std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> ptr_types; /* id -> (storage, pointee) */
	std::unordered_map<uint32_t, uint32_t> var_types;                      /* id -> ptr_type */
	std::unordered_map<uint32_t, uint32_t> uconvert_src_type;
	std::unordered_set<uint32_t> u64_stride_loads;
	std::unordered_set<uint32_t> u32_stride_loads;
	std::unordered_set<uint32_t> u64_stride_muls;
	std::unordered_set<uint32_t> u64_uconverts;

	/* Pass 1: names, types, variables, member offsets */
	for (size_t i = 5; i < words.size();)
	{
		uint32_t wc = words[i] >> 16;
		uint32_t op = words[i] & 0xffffu;
		if (wc == 0 || i + wc > words.size())
			break;

		if (op == spv::OpName && wc >= 3)
		{
			std::string name = read_spv_string(&words[i + 2], wc - 2);
			if (name == "NodeDispatchRegisters")
				node_dispatch_struct = words[i + 1];
			else if (name == "NodeInputStride")
				stride_var_id = words[i + 1];
		}
		else if (op == spv::OpTypeInt && wc >= 4)
		{
			if (words[i + 2] == 32u && words[i + 3] == 0u)
				u32_type = words[i + 1];
			else if (words[i + 2] == 64u && words[i + 3] == 0u)
				u64_type = words[i + 1];
		}
		else if (op == spv::OpTypePointer && wc >= 4)
		{
			ptr_types[words[i + 1]] = { words[i + 2], words[i + 3] };
		}
		else if (op == spv::OpVariable && wc >= 4)
		{
			var_types[words[i + 2]] = words[i + 1];
		}
		i += wc;
	}

	if (stride_var_id && u64_type)
	{
		auto vt = var_types.find(stride_var_id);
		if (vt != var_types.end())
		{
			auto pt = ptr_types.find(vt->second);
			if (pt != ptr_types.end() &&
			    pt->second.first == spv::StorageClassPrivate &&
			    pt->second.second == u64_type)
			{
				out.stride_var_is_u64 = true;
			}
		}
	}

	/* Pass 2: decorations, loads, uconverts, multiplies, adds */
	for (size_t i = 5; i < words.size();)
	{
		uint32_t wc = words[i] >> 16;
		uint32_t op = words[i] & 0xffffu;
		if (wc == 0 || i + wc > words.size())
			break;

		if (op == spv::OpMemberDecorate && wc >= 5 && words[i + 1] == node_dispatch_struct &&
		    words[i + 3] == spv::DecorationOffset)
		{
			if (words[i + 2] == 3u && words[i + 4] == 24u)
				out.has_stride_offset_24 = true;
			if (words[i + 2] == 9u && words[i + 4] == 72u)
				out.has_presence_offset_72 = true;
		}
		else if (op == spv::OpLoad && wc >= 4)
		{
			uint32_t res_type = words[i + 1];
			uint32_t res_id = words[i + 2];
			uint32_t ptr_id = words[i + 3];
			if (ptr_id == stride_var_id)
			{
				if (res_type == u64_type)
					u64_stride_loads.insert(res_id);
				else if (res_type == u32_type)
					u32_stride_loads.insert(res_id);
			}
			if (res_type == u64_type && wc >= 6 &&
			    (words[i + 4] & spv::MemoryAccessAlignedMask) != 0u && words[i + 5] == 8u)
			{
				/* Check if this aligned-8 u64 load is stored into NodeInputStride later. */
				uconvert_src_type[res_id] = 8u;
			}
		}
		else if (op == spv::OpStore && wc >= 3)
		{
			if (words[i + 1] == stride_var_id && uconvert_src_type.count(words[i + 2]))
				out.indirect_stride_load_u64_align8 = true;
		}
		else if (op == spv::OpUConvert && wc >= 4)
		{
			if (words[i + 1] == u64_type)
				u64_uconverts.insert(words[i + 2]);
		}
		else if (op == spv::OpIMul && wc >= 5)
		{
			uint32_t res_type = words[i + 1];
			uint32_t res_id = words[i + 2];
			uint32_t lhs = words[i + 3];
			uint32_t rhs = words[i + 4];
			if (res_type == u64_type &&
			    ((u64_stride_loads.count(lhs) && u64_uconverts.count(rhs)) ||
			     (u64_stride_loads.count(rhs) && u64_uconverts.count(lhs))))
			{
				out.has_u64_stride_mul_with_uconvert = true;
				u64_stride_muls.insert(res_id);
			}
			if (res_type == u32_type && (u32_stride_loads.count(lhs) || u32_stride_loads.count(rhs)))
				out.has_u32_stride_mul = true;
		}
		else if (op == spv::OpIAdd && wc >= 5)
		{
			if (words[i + 1] == u64_type &&
			    (u64_stride_muls.count(words[i + 3]) || u64_stride_muls.count(words[i + 4])))
			{
				out.has_u64_add_after_mul = true;
			}
		}
		i += wc;
	}

	return out;
}

} // namespace

int main()
{
	bool ran_val = false;

	/* 1. Broadcasting entry node */
	{
		std::vector<uint32_t> spv;
		check("BroadcastEntry compiles", compile_entry("BroadcastEntry", spv));
		SpirvAudit a = audit_spirv(spv);
		check("BroadcastEntry: NodePayloadStrideOrOffsetsBDA offset == 24", a.has_stride_offset_24);
		check("BroadcastEntry: NodePresenceBDA offset == 72", a.has_presence_offset_72);
		check("BroadcastEntry: NodeInputStride is uint64", a.stride_var_is_u64);
		check("BroadcastEntry: indirect stride loads uint64 Aligned 8", a.indirect_stride_load_u64_align8);
		check("BroadcastEntry: OpUConvert + 64-bit OpIMul on stride", a.has_u64_stride_mul_with_uconvert);
		check("BroadcastEntry: 64-bit OpIAdd adds offset to base BDA", a.has_u64_add_after_mul);
		check("BroadcastEntry: no 32-bit OpIMul on stride", !a.has_u32_stride_mul);
		check("BroadcastEntry: spirv-val passes", validate_spirv("BroadcastEntry", spv, ran_val));
	}

	/* 2. Coalescing entry node */
	{
		std::vector<uint32_t> spv;
		check("CoalesceEntry compiles", compile_entry("CoalesceEntry", spv));
		SpirvAudit a = audit_spirv(spv);
		check("CoalesceEntry: NodePayloadStrideOrOffsetsBDA offset == 24", a.has_stride_offset_24);
		check("CoalesceEntry: NodePresenceBDA offset == 72", a.has_presence_offset_72);
		check("CoalesceEntry: NodeInputStride is uint64", a.stride_var_is_u64);
		check("CoalesceEntry: indirect stride loads uint64 Aligned 8", a.indirect_stride_load_u64_align8);
		check("CoalesceEntry: OpUConvert + 64-bit OpIMul on stride", a.has_u64_stride_mul_with_uconvert);
		check("CoalesceEntry: no 32-bit OpIMul on stride", !a.has_u32_stride_mul);
		check("CoalesceEntry: spirv-val passes", validate_spirv("CoalesceEntry", spv, ran_val));
	}

	std::printf("wg_stride64_test: %d checks, %d failures (%s)\n",
	            g_checks, g_failures, ran_val ? "with spirv-val" : "no spirv-val");
	return g_failures == 0 ? 0 : 1;
}
