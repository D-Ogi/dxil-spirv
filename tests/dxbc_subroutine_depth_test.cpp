/* Copyright (c) 2026 the amdgpu-wddm fork of dxil-spirv
// Copyright (c) 2026 D-Ogi
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * Host unit tests for BD-494: D3D11_COMMONSHADER_SUBROUTINE_NESTING_LIMIT (32)
 * dynamic call-stack depth guard for dxilconv-originated DXBC subroutines.
 *
 * Covers:
 *   (a) 32-deep dx.label.0..31 chain: zero overhead (no dxbc_call_depth / guard)
 *   (b) 33-deep dx.label.0..32 chain (with and without !llvm.ident, plus dx.fb.
 *       prefix and SPIR-V 1.4+ OpEntryPoint interface registration)
 *   (c) Diamond DAG calling shared dx.label.shared at depth 1 and depth 33, with
 *       multiple ret paths (retc / conditional early return) and local alloca
 *       (StorageClassFunction variable placement verification)
 *   (d) Native SM 6.0 DXIL 33-deep user functions (and non-void()/structured
 *       functions) remain completely untouched
 *   (e) Hull shader (hs_6_0) with 33-deep and 32-deep calls from
 *       patch_constant_function, including depth reset before patch_main
 */
#define _CRT_SECURE_NO_WARNINGS

#include "dxbc_subroutine_depth_fixture.h"

#include "cfg_structurizer.hpp"
#include "context.hpp"
#include "dxil_converter.hpp"
#include "dxil_parser.hpp"
#include "function.hpp"
#include "instruction.hpp"
#include "llvm_bitcode_parser.hpp"
#include "metadata.hpp"
#include "module.hpp"
#include "node_pool.hpp"
#include "spirv.hpp"
#include "spirv_module.hpp"
#include "thread_local_allocator.hpp"
#include "type.hpp"
#include "value.hpp"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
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

static bool validate_spirv(const char *tag, const uint32_t *words, size_t word_count)
{
	if (!words || word_count < 5 || words[0] != spv::MagicNumber)
		return false;

	if (!g_spirv_val || !g_spirv_val[0])
		return true;

	char path[512];
	const char *tmp = getenv("TEMP");
	if (!tmp || !tmp[0])
		tmp = ".";
	snprintf(path, sizeof(path), "%s/dxbc_subroutine_depth_%02d_%s.spv", tmp, ++g_spv_counter, tag);

	FILE *f = fopen(path, "wb");
	if (!f)
	{
		fprintf(stderr, "  failed to open temp file %s\n", path);
		return false;
	}
	size_t bytes = word_count * sizeof(uint32_t);
	bool wrote = fwrite(words, 1, bytes, f) == bytes;
	fclose(f);
	if (!wrote)
	{
		remove(path);
		return false;
	}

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
		fprintf(stderr, "  spirv-val FAILED (rc=%d) for %s\n", rc, tag);
		return false;
	}
	return true;
}

struct FunctionSpirvStats
{
	uint32_t id = 0;
	std::string name;
	unsigned func_vars = 0;
	bool func_vars_strictly_at_entry = true;
	unsigned loads_of_depth = 0;
	unsigned uge_32_count = 0;
	unsigned iadd_1_count = 0;
	unsigned stores_of_depth = 0;
	unsigned stores_of_old_depth = 0;
	unsigned stores_of_zero_to_depth = 0;
	unsigned returns = 0;
};

struct SpirvAnalysis
{
	uint32_t depth_var_id = 0;
	bool depth_var_is_private = false;
	bool depth_var_init_zero = false;
	bool depth_var_in_entry_interface = false;
	bool all_func_vars_strictly_at_entry = true;
	unsigned total_uge_32 = 0;
	unsigned total_functions = 0;
	std::unordered_map<std::string, FunctionSpirvStats> funcs_by_name;
};

static std::string decode_spv_string(const uint32_t *words, size_t max_words)
{
	std::string out;
	for (size_t i = 0; i < max_words; i++)
	{
		uint32_t w = words[i];
		for (unsigned b = 0; b < 4; b++)
		{
			char c = static_cast<char>((w >> (b * 8)) & 0xffu);
			if (c == '\0')
				return out;
			out.push_back(c);
		}
	}
	return out;
}

static SpirvAnalysis analyze_spirv(const uint32_t *w, size_t n)
{
	SpirvAnalysis a = {};
	if (!w || n < 5 || w[0] != spv::MagicNumber)
		return a;

	std::unordered_map<uint32_t, std::string> names;
	std::unordered_set<uint32_t> uint32_type_ids;
	std::unordered_map<uint32_t, uint32_t> uint32_consts;
	std::unordered_set<uint32_t> entry_interface_ids;

	// Pass 1: names, types, constants, entry point interface, global depth variable.
	for (size_t i = 5; i < n;)
	{
		uint32_t wc = w[i] >> 16;
		uint32_t op = w[i] & 0xffffu;
		if (wc == 0 || i + wc > n)
			break;

		switch (op)
		{
		case spv::OpName:
			if (wc >= 3)
			{
				uint32_t target = w[i + 1];
				std::string nm = decode_spv_string(&w[i + 2], wc - 2);
				names[target] = nm;
				if (nm == "dxbc_call_depth")
					a.depth_var_id = target;
			}
			break;

		case spv::OpTypeInt:
			if (wc >= 4 && w[i + 2] == 32 && w[i + 3] == 0)
				uint32_type_ids.insert(w[i + 1]);
			break;

		case spv::OpConstant:
			if (wc >= 4 && uint32_type_ids.count(w[i + 1]))
				uint32_consts[w[i + 2]] = w[i + 3];
			break;

		case spv::OpEntryPoint:
			if (wc >= 4)
			{
				// ExecutionModel (1), EntryPoint (2), Name string (3..), Interface IDs...
				size_t idx = i + 3;
				while (idx < i + wc)
				{
					uint32_t word = w[idx++];
					if (((word & 0xffu) == 0) || (((word >> 8) & 0xffu) == 0) ||
					    (((word >> 16) & 0xffu) == 0) || (((word >> 24) & 0xffu) == 0))
						break;
				}
				while (idx < i + wc)
					entry_interface_ids.insert(w[idx++]);
			}
			break;

		default:
			break;
		}
		i += wc;
	}

	if (a.depth_var_id != 0)
		a.depth_var_in_entry_interface = entry_interface_ids.count(a.depth_var_id) != 0;

	// Pass 2: global variable properties + per-function instruction analysis.
	bool in_function = false;
	unsigned block_index = 0;
	bool seen_non_var_in_entry = false;
	FunctionSpirvStats cur = {};
	std::unordered_set<uint32_t> cur_loaded_depth_ids;

	for (size_t i = 5; i < n;)
	{
		uint32_t wc = w[i] >> 16;
		uint32_t op = w[i] & 0xffffu;
		if (wc == 0 || i + wc > n)
			break;

		if (!in_function)
		{
			if (op == spv::OpVariable && wc >= 4)
			{
				uint32_t id = w[i + 2];
				uint32_t sc = w[i + 3];
				if (id == a.depth_var_id)
				{
					a.depth_var_is_private = (sc == spv::StorageClassPrivate);
					if (wc >= 5)
					{
						auto cit = uint32_consts.find(w[i + 4]);
						a.depth_var_init_zero = (cit != uint32_consts.end() && cit->second == 0u);
					}
				}
			}
			else if (op == spv::OpFunction && wc >= 5)
			{
				in_function = true;
				block_index = 0;
				seen_non_var_in_entry = false;
				cur = {};
				cur.id = w[i + 2];
				auto nit = names.find(cur.id);
				if (nit != names.end())
					cur.name = nit->second;
				cur_loaded_depth_ids.clear();
				a.total_functions++;
			}
		}
		else
		{
			if (op == spv::OpFunctionEnd)
			{
				if (!cur.func_vars_strictly_at_entry)
					a.all_func_vars_strictly_at_entry = false;
				if (!cur.name.empty())
					a.funcs_by_name[cur.name] = cur;
				in_function = false;
			}
			else if (op == spv::OpLabel)
			{
				block_index++;
			}
			else if (op == spv::OpVariable && wc >= 4)
			{
				if (w[i + 3] == spv::StorageClassFunction)
				{
					cur.func_vars++;
					if (block_index != 1 || seen_non_var_in_entry)
						cur.func_vars_strictly_at_entry = false;
				}
			}
			else
			{
				if (block_index == 1)
					seen_non_var_in_entry = true;

				if (op == spv::OpLoad && wc >= 4 && a.depth_var_id != 0 && w[i + 3] == a.depth_var_id)
				{
					cur.loads_of_depth++;
					cur_loaded_depth_ids.insert(w[i + 2]);
				}
				else if (op == spv::OpUGreaterThanEqual && wc >= 5)
				{
					uint32_t lhs = w[i + 3];
					uint32_t rhs = w[i + 4];
					auto rhs_c = uint32_consts.find(rhs);
					if (cur_loaded_depth_ids.count(lhs) && rhs_c != uint32_consts.end() && rhs_c->second == 32u)
					{
						cur.uge_32_count++;
						a.total_uge_32++;
					}
				}
				else if (op == spv::OpIAdd && wc >= 5)
				{
					uint32_t lhs = w[i + 3];
					uint32_t rhs = w[i + 4];
					auto rhs_c = uint32_consts.find(rhs);
					if (cur_loaded_depth_ids.count(lhs) && rhs_c != uint32_consts.end() && rhs_c->second == 1u)
						cur.iadd_1_count++;
				}
				else if (op == spv::OpStore && wc >= 3 && a.depth_var_id != 0 && w[i + 1] == a.depth_var_id)
				{
					cur.stores_of_depth++;
					uint32_t val_id = w[i + 2];
					if (cur_loaded_depth_ids.count(val_id))
						cur.stores_of_old_depth++;
					auto c = uint32_consts.find(val_id);
					if (c != uint32_consts.end() && c->second == 0u)
						cur.stores_of_zero_to_depth++;
				}
				else if (op == spv::OpReturn)
				{
					cur.returns++;
				}
			}
		}

		i += wc;
	}

	return a;
}

static bool parse_base_dxil(const uint8_t *blob, size_t size, dxil_spv::LLVMBCParser &parser)
{
	dxil_spv::DXILContainerParser container;
	if (!container.parse_container(blob, size, false))
		return false;
	return parser.parse(container.get_blob().data(), container.get_blob().size());
}

static void add_dxilconv_ident(LLVMBC::Module &mod)
{
	auto &ctx = mod.getContext();
	auto *ident_str = ctx.construct<LLVMBC::MDString>(&mod, dxil_spv::String("dxbc2dxil 1.2"));
	dxil_spv::Vector<LLVMBC::MDOperand *> md_ops;
	md_ops.push_back(ident_str);
	auto *md_node = ctx.construct<LLVMBC::MDNode>(&mod, std::move(md_ops));
	dxil_spv::Vector<LLVMBC::MDNode *> named_ops;
	named_ops.push_back(md_node);
	auto *named = ctx.construct<LLVMBC::NamedMDNode>(&mod, dxil_spv::String("llvm.ident"), std::move(named_ops));
	mod.add_named_metadata(dxil_spv::String("llvm.ident"), named);
}

static LLVMBC::GlobalVariable *add_private_i32_global(LLVMBC::Module &mod, uint64_t &next_val_id, const char *name)
{
	auto &ctx = mod.getContext();
	auto *i32_ty = LLVMBC::Type::getInt32Ty(ctx);
	auto *ptr_ty = LLVMBC::PointerType::get(i32_ty, 0);
	auto *gv = ctx.construct<LLVMBC::GlobalVariable>(ptr_ty, LLVMBC::GlobalVariable::InternalLinkage, false);
	gv->set_initializer(LLVMBC::ConstantInt::get(i32_ty, 0));
	mod.add_global_variable(gv);
	mod.add_value_name(next_val_id++, dxil_spv::String(name));
	return gv;
}

static void prepend_calls_to_function(LLVMBC::Module &mod, LLVMBC::Function *fn,
                                      const std::vector<LLVMBC::Function *> &callees_to_call,
                                      LLVMBC::Value *single_i32_arg = nullptr)
{
	auto &ctx = mod.getContext();
	auto *pre_bb = ctx.construct<LLVMBC::BasicBlock>(ctx);

	for (auto *callee : callees_to_call)
	{
		dxil_spv::Vector<LLVMBC::Value *> args;
		if (single_i32_arg && callee->getFunctionType()->getNumParams() == 1)
			args.push_back(single_i32_arg);
		auto *call = ctx.construct<LLVMBC::CallInst>(callee->getFunctionType(), callee, std::move(args));
		pre_bb->add_instruction(call);
	}

	dxil_spv::Vector<LLVMBC::BasicBlock *> bbs;
	bbs.push_back(pre_bb);
	LLVMBC::BasicBlock *orig_entry = nullptr;
	for (auto &bb : *fn)
	{
		if (!orig_entry)
			orig_entry = &bb;
		bbs.push_back(&bb);
	}
	auto *br = ctx.construct<LLVMBC::BranchInst>(orig_entry);
	pre_bb->add_instruction(br);
	pre_bb->add_successor(orig_entry);
	fn->set_basic_blocks(std::move(bbs));
}

static LLVMBC::Function *create_void_subroutine(LLVMBC::Module &mod, uint64_t &next_val_id, const std::string &name,
                                                LLVMBC::GlobalVariable *accum_gv,
                                                LLVMBC::Function *next_callee,
                                                bool structured = false)
{
	auto &ctx = mod.getContext();
	auto *void_ty = LLVMBC::Type::getVoidTy(ctx);
	auto *i32_ty = LLVMBC::Type::getInt32Ty(ctx);
	auto *fn_ty = ctx.construct<LLVMBC::FunctionType>(ctx, void_ty, dxil_spv::Vector<LLVMBC::Type *>{});
	uint64_t val_id = next_val_id++;
	mod.add_value_name(val_id, dxil_spv::String(name.c_str()));
	auto *fn = ctx.construct<LLVMBC::Function>(fn_ty, val_id, mod);
	if (structured)
		fn->set_structured_control_flow();

	auto *bb = ctx.construct<LLVMBC::BasicBlock>(ctx);
	auto *ld = ctx.construct<LLVMBC::LoadInst>(i32_ty, accum_gv);
	auto *add = ctx.construct<LLVMBC::BinaryOperator>(ld, LLVMBC::ConstantInt::get(i32_ty, 1),
	                                                  LLVMBC::Instruction::BinaryOps::Add);
	auto *st = ctx.construct<LLVMBC::StoreInst>(accum_gv, add);
	bb->add_instruction(ld);
	bb->add_instruction(add);
	bb->add_instruction(st);

	if (next_callee)
	{
		auto *call = ctx.construct<LLVMBC::CallInst>(next_callee->getFunctionType(), next_callee,
		                                             dxil_spv::Vector<LLVMBC::Value *>{});
		bb->add_instruction(call);
	}

	auto *ret = ctx.construct<LLVMBC::ReturnInst>(nullptr);
	bb->add_instruction(ret);

	dxil_spv::Vector<LLVMBC::BasicBlock *> bbs;
	bbs.push_back(bb);
	fn->set_basic_blocks(std::move(bbs));
	mod.add_function_implementation(fn);
	return fn;
}

static LLVMBC::Function *create_i32_arg_function(LLVMBC::Module &mod, uint64_t &next_val_id, const std::string &name,
                                                 LLVMBC::GlobalVariable *accum_gv,
                                                 LLVMBC::Function *next_callee)
{
	auto &ctx = mod.getContext();
	auto *void_ty = LLVMBC::Type::getVoidTy(ctx);
	auto *i32_ty = LLVMBC::Type::getInt32Ty(ctx);
	dxil_spv::Vector<LLVMBC::Type *> param_tys;
	param_tys.push_back(i32_ty);
	auto *fn_ty = ctx.construct<LLVMBC::FunctionType>(ctx, void_ty, std::move(param_tys));
	uint64_t val_id = next_val_id++;
	mod.add_value_name(val_id, dxil_spv::String(name.c_str()));
	auto *fn = ctx.construct<LLVMBC::Function>(fn_ty, val_id, mod);
	auto *arg0 = ctx.construct<LLVMBC::Argument>(i32_ty, 0, false);
	fn->add_argument(arg0);

	auto *bb = ctx.construct<LLVMBC::BasicBlock>(ctx);
	auto *ld = ctx.construct<LLVMBC::LoadInst>(i32_ty, accum_gv);
	auto *add = ctx.construct<LLVMBC::BinaryOperator>(ld, arg0, LLVMBC::Instruction::BinaryOps::Add);
	auto *st = ctx.construct<LLVMBC::StoreInst>(accum_gv, add);
	bb->add_instruction(ld);
	bb->add_instruction(add);
	bb->add_instruction(st);

	if (next_callee)
	{
		dxil_spv::Vector<LLVMBC::Value *> args;
		args.push_back(arg0);
		auto *call = ctx.construct<LLVMBC::CallInst>(next_callee->getFunctionType(), next_callee, std::move(args));
		bb->add_instruction(call);
	}

	auto *ret = ctx.construct<LLVMBC::ReturnInst>(nullptr);
	bb->add_instruction(ret);

	dxil_spv::Vector<LLVMBC::BasicBlock *> bbs;
	bbs.push_back(bb);
	fn->set_basic_blocks(std::move(bbs));
	mod.add_function_implementation(fn);
	return fn;
}

// Multi-ret (retc) subroutine with a local AllocaInst (StorageClassFunction).
static LLVMBC::Function *create_multiret_alloca_subroutine(LLVMBC::Module &mod, uint64_t &next_val_id,
                                                           const std::string &name,
                                                           LLVMBC::GlobalVariable *accum_gv)
{
	auto &ctx = mod.getContext();
	auto *void_ty = LLVMBC::Type::getVoidTy(ctx);
	auto *i32_ty = LLVMBC::Type::getInt32Ty(ctx);
	auto *ptr_i32_ty = LLVMBC::PointerType::get(i32_ty, 0);
	auto *fn_ty = ctx.construct<LLVMBC::FunctionType>(ctx, void_ty, dxil_spv::Vector<LLVMBC::Type *>{});
	uint64_t val_id = next_val_id++;
	mod.add_value_name(val_id, dxil_spv::String(name.c_str()));
	auto *fn = ctx.construct<LLVMBC::Function>(fn_ty, val_id, mod);

	auto *entry_bb = ctx.construct<LLVMBC::BasicBlock>(ctx);
	auto *early_bb = ctx.construct<LLVMBC::BasicBlock>(ctx);
	auto *normal_bb = ctx.construct<LLVMBC::BasicBlock>(ctx);

	auto *local_slot = ctx.construct<LLVMBC::AllocaInst>(ptr_i32_ty, i32_ty, LLVMBC::ConstantInt::get(i32_ty, 1));
	auto *ld = ctx.construct<LLVMBC::LoadInst>(i32_ty, accum_gv);
	auto *cond = ctx.construct<LLVMBC::ICmpInst>(LLVMBC::Instruction::Predicate::ICMP_NE, ld,
	                                             LLVMBC::ConstantInt::get(i32_ty, 0));
	auto *br = ctx.construct<LLVMBC::BranchInst>(early_bb, normal_bb, cond);
	entry_bb->add_instruction(local_slot);
	entry_bb->add_instruction(ld);
	entry_bb->add_instruction(cond);
	entry_bb->add_instruction(br);
	entry_bb->add_successor(early_bb);
	entry_bb->add_successor(normal_bb);

	// Early return path (retc): write local alloca, read back, store into accum, return.
	auto *st_local_early = ctx.construct<LLVMBC::StoreInst>(local_slot, LLVMBC::ConstantInt::get(i32_ty, 11));
	auto *ld_local_early = ctx.construct<LLVMBC::LoadInst>(i32_ty, local_slot);
	auto *st_gv_early = ctx.construct<LLVMBC::StoreInst>(accum_gv, ld_local_early);
	auto *ret_early = ctx.construct<LLVMBC::ReturnInst>(nullptr);
	early_bb->add_instruction(st_local_early);
	early_bb->add_instruction(ld_local_early);
	early_bb->add_instruction(st_gv_early);
	early_bb->add_instruction(ret_early);

	// Normal return path: write different value to local alloca, read back, store into accum, return.
	auto *st_local_norm = ctx.construct<LLVMBC::StoreInst>(local_slot, LLVMBC::ConstantInt::get(i32_ty, 22));
	auto *ld_local_norm = ctx.construct<LLVMBC::LoadInst>(i32_ty, local_slot);
	auto *st_gv_norm = ctx.construct<LLVMBC::StoreInst>(accum_gv, ld_local_norm);
	auto *ret_norm = ctx.construct<LLVMBC::ReturnInst>(nullptr);
	normal_bb->add_instruction(st_local_norm);
	normal_bb->add_instruction(ld_local_norm);
	normal_bb->add_instruction(st_gv_norm);
	normal_bb->add_instruction(ret_norm);

	dxil_spv::Vector<LLVMBC::BasicBlock *> bbs;
	bbs.push_back(entry_bb);
	bbs.push_back(early_bb);
	bbs.push_back(normal_bb);
	fn->set_basic_blocks(std::move(bbs));
	mod.add_function_implementation(fn);
	return fn;
}

static bool convert_and_validate(const char *tag, dxil_spv::LLVMBCParser &parser,
                                 uint32_t override_spirv_version, SpirvAnalysis &out_analysis)
{
	dxil_spv::SPIRVModule spv_module;
	if (override_spirv_version != 0)
		spv_module.set_override_spirv_version(override_spirv_version);

	dxil_spv::Converter converter(parser, nullptr, spv_module);
	auto converted = converter.convert_entry_point();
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
		if (!leaf.entry)
			return false;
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

	if (!validate_spirv(tag, spirv.data(), spirv.size()))
		return false;

	out_analysis = analyze_spirv(spirv.data(), spirv.size());
	return true;
}

static LLVMBC::Function *find_function_containing(LLVMBC::Module &mod, const char *needle)
{
	for (auto *f : mod)
	{
		if (f && !f->empty() && strstr(f->getName().c_str(), needle) != nullptr)
			return f;
	}
	return nullptr;
}

static void build_chain_in_module(LLVMBC::Module &mod, LLVMBC::Function *caller_fn,
                                  const char *prefix, unsigned depth,
                                  bool with_ident, bool structured = false)
{
	if (with_ident)
		add_dxilconv_ident(mod);

	uint64_t next_val_id = 1000000;
	auto *accum_gv = add_private_i32_global(mod, next_val_id, "dxbc_accum");

	LLVMBC::Function *callee = nullptr;
	for (int i = static_cast<int>(depth) - 1; i >= 0; --i)
	{
		char nm[64];
		snprintf(nm, sizeof(nm), "%s%d", prefix, i);
		callee = create_void_subroutine(mod, next_val_id, nm, accum_gv, callee, structured);
	}

	prepend_calls_to_function(mod, caller_fn, { callee });
}

static void run_tests()
{
	dxil_spv::begin_thread_allocator_context();

	// (a) 32-deep dx.label.0..31 chain with dxilconv ident: zero overhead, no guard emitted.
	{
		dxil_spv::LLVMBCParser parser;
		check("a_32deep_parse", parse_base_dxil(dxil_base_cs, sizeof(dxil_base_cs), parser));
		auto &mod = parser.get_module();
		auto *main_fn = mod.getFunction(dxil_spv::String("main"));
		check("a_32deep_find_main", main_fn != nullptr);
		build_chain_in_module(mod, main_fn, "dx.label.", 32, true);

		SpirvAnalysis a = {};
		check("a_32deep_convert_and_val", convert_and_validate("a_32deep", parser, 0, a));
		check("a_32deep_no_depth_var", a.depth_var_id == 0);
		check("a_32deep_zero_guards", a.total_uge_32 == 0);
		check("a_32deep_33_functions", a.total_functions == 33);
	}

	// (b1) 33-deep dx.label.0..32 chain WITH !llvm.ident = "dxbc2dxil 1.2".
	{
		dxil_spv::LLVMBCParser parser;
		check("b1_33deep_ident_parse", parse_base_dxil(dxil_base_cs, sizeof(dxil_base_cs), parser));
		auto &mod = parser.get_module();
		auto *main_fn = mod.getFunction(dxil_spv::String("main"));
		build_chain_in_module(mod, main_fn, "dx.label.", 33, true);

		SpirvAnalysis a = {};
		check("b1_33deep_ident_convert_and_val", convert_and_validate("b1_33deep_ident", parser, 0, a));
		check("b1_33deep_ident_has_private_zero_var",
		      a.depth_var_id != 0 && a.depth_var_is_private && a.depth_var_init_zero);
		check("b1_33deep_ident_33_guards", a.total_uge_32 == 33);
		bool all_subroutines_ok = true;
		for (unsigned i = 0; i < 33; i++)
		{
			char nm[64];
			snprintf(nm, sizeof(nm), "dx.label.%u", i);
			auto it = a.funcs_by_name.find(nm);
			if (it == a.funcs_by_name.end() ||
			    it->second.loads_of_depth != 1 ||
			    it->second.uge_32_count != 1 ||
			    it->second.iadd_1_count != 1 ||
			    it->second.stores_of_depth != 2 ||
			    it->second.stores_of_old_depth != 1 ||
			    it->second.returns != 2)
			{
				all_subroutines_ok = false;
				break;
			}
		}
		check("b1_33deep_ident_all_33_guarded_and_restored", all_subroutines_ok);
	}

	// (b2) 33-deep dx.label.0..32 chain WITHOUT !llvm.ident (ConvertInDriverImpl path).
	{
		dxil_spv::LLVMBCParser parser;
		check("b2_33deep_noident_parse", parse_base_dxil(dxil_base_cs, sizeof(dxil_base_cs), parser));
		auto &mod = parser.get_module();
		auto *main_fn = mod.getFunction(dxil_spv::String("main"));
		build_chain_in_module(mod, main_fn, "dx.label.", 33, false);

		SpirvAnalysis a = {};
		check("b2_33deep_noident_convert_and_val", convert_and_validate("b2_33deep_noident", parser, 0, a));
		check("b2_33deep_noident_has_private_zero_var",
		      a.depth_var_id != 0 && a.depth_var_is_private && a.depth_var_init_zero);
		check("b2_33deep_noident_33_guards", a.total_uge_32 == 33);
	}

	// (b3) 33-deep dx.fb.0..32 chain WITHOUT !llvm.ident (function-body prefix).
	{
		dxil_spv::LLVMBCParser parser;
		check("b3_33deep_fb_parse", parse_base_dxil(dxil_base_cs, sizeof(dxil_base_cs), parser));
		auto &mod = parser.get_module();
		auto *main_fn = mod.getFunction(dxil_spv::String("main"));
		build_chain_in_module(mod, main_fn, "dx.fb.", 33, false);

		SpirvAnalysis a = {};
		check("b3_33deep_fb_convert_and_val", convert_and_validate("b3_33deep_fb", parser, 0, a));
		check("b3_33deep_fb_has_private_zero_var",
		      a.depth_var_id != 0 && a.depth_var_is_private && a.depth_var_init_zero);
		check("b3_33deep_fb_33_guards", a.total_uge_32 == 33);
	}

	// (b4) 33-deep with SPIR-V 1.4+ override: verify OpEntryPoint interface registration.
	{
		dxil_spv::LLVMBCParser parser;
		check("b4_33deep_spv14_parse", parse_base_dxil(dxil_base_cs, sizeof(dxil_base_cs), parser));
		auto &mod = parser.get_module();
		auto *main_fn = mod.getFunction(dxil_spv::String("main"));
		build_chain_in_module(mod, main_fn, "dx.label.", 33, true);

		SpirvAnalysis a = {};
		check("b4_33deep_spv14_convert_and_val", convert_and_validate("b4_33deep_spv14", parser, 0x00010400u, a));
		check("b4_33deep_spv14_in_entry_interface", a.depth_var_id != 0 && a.depth_var_in_entry_interface);
	}

	// (c) Diamond DAG (shared called at depth 1 and depth 33) + multi-ret (retc) + local alloca.
	{
		dxil_spv::LLVMBCParser parser;
		check("c_diamond_parse", parse_base_dxil(dxil_base_cs, sizeof(dxil_base_cs), parser));
		auto &mod = parser.get_module();
		add_dxilconv_ident(mod);
		auto *main_fn = mod.getFunction(dxil_spv::String("main"));
		uint64_t next_val_id = 1000000;
		auto *accum_gv = add_private_i32_global(mod, next_val_id, "dxbc_accum");

		auto *shared_fn = create_multiret_alloca_subroutine(mod, next_val_id, "dx.label.shared", accum_gv);
		LLVMBC::Function *callee = shared_fn;
		for (int i = 31; i >= 0; --i)
		{
			char nm[64];
			snprintf(nm, sizeof(nm), "dx.label.%d", i);
			callee = create_void_subroutine(mod, next_val_id, nm, accum_gv, callee);
		}
		// main calls dx.label.shared directly (depth 1) AND dx.label.0..31 -> dx.label.shared (depth 33).
		prepend_calls_to_function(mod, main_fn, { shared_fn, callee });

		SpirvAnalysis a = {};
		check("c_diamond_convert_and_val", convert_and_validate("c_diamond", parser, 0, a));
		check("c_diamond_has_private_zero_var",
		      a.depth_var_id != 0 && a.depth_var_is_private && a.depth_var_init_zero);
		check("c_diamond_33_guards", a.total_uge_32 == 33);
		check("c_diamond_all_func_vars_at_entry", a.all_func_vars_strictly_at_entry);

		auto sit = a.funcs_by_name.find("dx.label.shared");
		check("c_diamond_shared_found", sit != a.funcs_by_name.end());
		if (sit != a.funcs_by_name.end())
		{
			check("c_diamond_shared_has_func_alloca_at_entry",
			      sit->second.func_vars >= 1 && sit->second.func_vars_strictly_at_entry);
			check("c_diamond_shared_guard_and_inc",
			      sit->second.loads_of_depth == 1 && sit->second.uge_32_count == 1 && sit->second.iadd_1_count == 1);
			check("c_diamond_shared_both_rets_restore_old_depth",
			      sit->second.stores_of_depth == 3 && sit->second.stores_of_old_depth == 2 && sit->second.returns == 3);
		}
	}

	// (d1) Native SM 6.0 DXIL with 33-deep user functions (no dxilconv ident, not dx.label./dx.fb.).
	{
		dxil_spv::LLVMBCParser parser;
		check("d1_native_sm6_parse", parse_base_dxil(dxil_base_cs, sizeof(dxil_base_cs), parser));
		auto &mod = parser.get_module();
		auto *main_fn = mod.getFunction(dxil_spv::String("main"));
		build_chain_in_module(mod, main_fn, "user_fn_", 33, false);

		SpirvAnalysis a = {};
		check("d1_native_sm6_convert_and_val", convert_and_validate("d1_native_sm6", parser, 0, a));
		check("d1_native_sm6_untouched", a.depth_var_id == 0 && a.total_uge_32 == 0);
	}

	// (d2) Non-void() functions (void (i32)) remain untouched even with dxilconv ident.
	{
		dxil_spv::LLVMBCParser parser;
		check("d2_nonvoid_parse", parse_base_dxil(dxil_base_cs, sizeof(dxil_base_cs), parser));
		auto &mod = parser.get_module();
		add_dxilconv_ident(mod);
		auto *main_fn = mod.getFunction(dxil_spv::String("main"));
		uint64_t next_val_id = 1000000;
		auto *accum_gv = add_private_i32_global(mod, next_val_id, "dxbc_accum");

		LLVMBC::Function *callee = nullptr;
		for (int i = 32; i >= 0; --i)
		{
			char nm[64];
			snprintf(nm, sizeof(nm), "dx.label.%d", i);
			callee = create_i32_arg_function(mod, next_val_id, nm, accum_gv, callee);
		}
		auto *i32_ty = LLVMBC::Type::getInt32Ty(mod.getContext());
		prepend_calls_to_function(mod, main_fn, { callee }, LLVMBC::ConstantInt::get(i32_ty, 1));

		SpirvAnalysis a = {};
		check("d2_nonvoid_convert_and_val", convert_and_validate("d2_nonvoid", parser, 0, a));
		check("d2_nonvoid_untouched", a.depth_var_id == 0 && a.total_uge_32 == 0);
	}

	// (d3) Structured-CFG functions (dxbc-spirv style) remain untouched even with dxilconv ident.
	{
		dxil_spv::LLVMBCParser parser;
		check("d3_structured_parse", parse_base_dxil(dxil_base_cs, sizeof(dxil_base_cs), parser));
		auto &mod = parser.get_module();
		auto *main_fn = mod.getFunction(dxil_spv::String("main"));
		build_chain_in_module(mod, main_fn, "dx.label.", 33, true, true);

		SpirvAnalysis a = {};
		check("d3_structured_convert_and_val", convert_and_validate("d3_structured", parser, 0, a));
		check("d3_structured_untouched", a.depth_var_id == 0 && a.total_uge_32 == 0);
	}

	// (e1) Hull shader (hs_6_0) with 33-deep calls from patch_constant_function (PatchMain).
	{
		dxil_spv::LLVMBCParser parser;
		check("e1_hs_patch33_parse", parse_base_dxil(dxil_base_hs, sizeof(dxil_base_hs), parser));
		auto &mod = parser.get_module();
		auto *patch_fn = find_function_containing(mod, "PatchMain");
		check("e1_hs_patch33_find_patch", patch_fn != nullptr);
		if (patch_fn)
		{
			build_chain_in_module(mod, patch_fn, "dx.label.", 33, true);

			SpirvAnalysis a = {};
			check("e1_hs_patch33_convert_and_val", convert_and_validate("e1_hs_patch33", parser, 0, a));
			check("e1_hs_patch33_has_private_zero_var",
			      a.depth_var_id != 0 && a.depth_var_is_private && a.depth_var_init_zero);
			check("e1_hs_patch33_33_guards", a.total_uge_32 == 33);
			auto main_it = a.funcs_by_name.find("main");
			check("e1_hs_patch33_entry_resets_depth_before_patch_main",
			      main_it != a.funcs_by_name.end() && main_it->second.stores_of_zero_to_depth >= 1);
		}
	}

	// (e2) Hull shader (hs_6_0) with 32-deep calls from patch_constant_function: zero overhead.
	{
		dxil_spv::LLVMBCParser parser;
		check("e2_hs_patch32_parse", parse_base_dxil(dxil_base_hs, sizeof(dxil_base_hs), parser));
		auto &mod = parser.get_module();
		auto *patch_fn = find_function_containing(mod, "PatchMain");
		check("e2_hs_patch32_find_patch", patch_fn != nullptr);
		if (patch_fn)
		{
			build_chain_in_module(mod, patch_fn, "dx.label.", 32, true);

			SpirvAnalysis a = {};
			check("e2_hs_patch32_convert_and_val", convert_and_validate("e2_hs_patch32", parser, 0, a));
			check("e2_hs_patch32_no_depth_var", a.depth_var_id == 0 && a.total_uge_32 == 0);
		}
	}

	dxil_spv::end_thread_allocator_context();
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
