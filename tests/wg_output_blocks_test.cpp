/* Copyright (c) 2026 D-Ogi */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Host verification that work graph node output helper functions
 * (AllocateThreadNodeRecords, AllocateGroupNodeRecords,
 * IncrementThreadNodeCount, IncrementGroupNodeCount) register all
 * basic blocks in their owning spv::Function in valid structured-CFG
 * order and pass spirv-val under Vulkan 1.3.
 */
#ifndef DXIL_SPV_ENABLE_EXPERIMENTAL_WORKGRAPHS
#define DXIL_SPV_ENABLE_EXPERIMENTAL_WORKGRAPHS
#endif
#include "dxil_spirv_c.h"
#include "spirv.hpp"
#include "wg_output_blocks_fixture.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <unordered_map>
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

	if (dxil_spv_parse_dxil_blob(kWgOutputBlocksDxil, sizeof(kWgOutputBlocksDxil), &blob) == DXIL_SPV_SUCCESS &&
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

struct FunctionCfgAudit
{
	bool found_function = false;
	uint32_t block_count = 0;
	uint32_t missing_block_refs = 0;
	uint32_t misordered_selection_merges = 0;
};

FunctionCfgAudit audit_helper_cfg(const std::vector<uint32_t> &words, const char *func_name)
{
	FunctionCfgAudit out;
	if (words.size() < 5u || words[0] != spv::MagicNumber)
		return out;

	uint32_t target_func_id = 0;
	for (size_t i = 5; i < words.size();)
	{
		uint32_t wc = words[i] >> 16;
		uint32_t op = words[i] & 0xffffu;
		if (wc == 0 || i + wc > words.size())
			return out;
		if (op == spv::OpName && wc >= 3)
		{
			std::string name = read_spv_string(&words[i + 2], wc - 2);
			if (name == func_name)
				target_func_id = words[i + 1];
		}
		i += wc;
	}

	if (target_func_id == 0)
		return out;

	bool in_target = false;
	uint32_t cur_block_idx = 0;
	std::unordered_map<uint32_t, uint32_t> label_order;
	std::vector<uint32_t> referenced_blocks;
	std::vector<std::pair<uint32_t, uint32_t>> selection_merges;
	std::vector<std::pair<uint32_t, uint32_t>> branch_edges;

	for (size_t i = 5; i < words.size();)
	{
		uint32_t wc = words[i] >> 16;
		uint32_t op = words[i] & 0xffffu;
		if (wc == 0 || i + wc > words.size())
			break;

		if (op == spv::OpFunction && wc >= 5)
		{
			in_target = (words[i + 2] == target_func_id);
			if (in_target)
				out.found_function = true;
		}
		else if (op == spv::OpFunctionEnd)
		{
			in_target = false;
		}
		else if (in_target)
		{
			if (op == spv::OpLabel && wc >= 2)
			{
				cur_block_idx = out.block_count++;
				label_order[words[i + 1]] = cur_block_idx;
			}
			else if (op == spv::OpSelectionMerge && wc >= 3)
			{
				referenced_blocks.push_back(words[i + 1]);
				selection_merges.push_back({ cur_block_idx, words[i + 1] });
			}
			else if (op == spv::OpLoopMerge && wc >= 4)
			{
				referenced_blocks.push_back(words[i + 1]);
				referenced_blocks.push_back(words[i + 2]);
			}
			else if (op == spv::OpBranch && wc >= 2)
			{
				referenced_blocks.push_back(words[i + 1]);
				branch_edges.push_back({ cur_block_idx, words[i + 1] });
			}
			else if (op == spv::OpBranchConditional && wc >= 4)
			{
				referenced_blocks.push_back(words[i + 2]);
				referenced_blocks.push_back(words[i + 3]);
				branch_edges.push_back({ cur_block_idx, words[i + 2] });
				branch_edges.push_back({ cur_block_idx, words[i + 3] });
			}
			else if (op == spv::OpPhi && wc >= 5)
			{
				for (uint32_t k = 3; k + 1 < wc; k += 2)
					referenced_blocks.push_back(words[i + k + 1]);
			}
		}

		i += wc;
	}

	for (uint32_t id : referenced_blocks)
	{
		if (!label_order.count(id))
			++out.missing_block_refs;
	}

	for (const auto &sm : selection_merges)
	{
		auto it = label_order.find(sm.second);
		if (it == label_order.end())
			continue;
		uint32_t merge_idx = it->second;
		if (merge_idx <= sm.first)
			++out.misordered_selection_merges;
		for (const auto &edge : branch_edges)
		{
			if (edge.second == sm.second && edge.first >= merge_idx)
				++out.misordered_selection_merges;
		}
	}

	return out;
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
	GetTempFileNameA(tmp_dir, "wgb", 0, tmp_file);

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

struct CaseSpec
{
	const char *entry_name;
	const char *helper_name;
	uint32_t min_blocks;
};

} // namespace

int main()
{
	static const CaseSpec kCases[] = {
		{ "EmitThreadRecord", "AllocateThreadNodeRecords", 13u },
		{ "EmitGroupRecord", "AllocateGroupNodeRecords", 13u },
		{ "EmitThreadEmpty", "IncrementThreadNodeCount", 9u },
		{ "EmitGroupEmpty", "IncrementGroupNodeCount", 11u },
	};

	bool ran_val_any = false;
	for (const CaseSpec &tc : kCases)
	{
		std::vector<uint32_t> spv;
		std::string prefix = std::string(tc.entry_name) + " (" + tc.helper_name + "): ";
		check((prefix + "compiles").c_str(), compile_entry(tc.entry_name, spv));

		FunctionCfgAudit a = audit_helper_cfg(spv, tc.helper_name);
		check((prefix + "helper emitted").c_str(), a.found_function);
		check((prefix + "all helper blocks registered").c_str(), a.block_count >= tc.min_blocks);
		check((prefix + "zero undefined block refs").c_str(), a.missing_block_refs == 0u);
		check((prefix + "selection merges ordered after predecessors").c_str(),
		      a.misordered_selection_merges == 0u);

		bool ran_val = false;
		check((prefix + "spirv-val vulkan1.3 passes").c_str(),
		      validate_spirv(tc.entry_name, spv, ran_val));
		ran_val_any = ran_val_any || ran_val;
	}

	std::printf("wg_output_blocks_test: %d checks, %d failures (%s)\n",
	            g_checks, g_failures, ran_val_any ? "with spirv-val" : "no spirv-val");
	return g_failures == 0 ? 0 : 1;
}
