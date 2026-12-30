/* Copyright (c) 2024 Hans-Kristian Arntzen for Valve Corporation
 *
 * SPDX-License-Identifier: MIT
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
 * CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 * TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */
// Changes for Nagi (amdgpu-wddm), 2026-10-24 to 2026-10-24: Copyright (c) 2026 D-Ogi. GNU LGPL 2.1 or later, see NOTICE.

#include "dxil_workgraph.hpp"
#include "dxil_common.hpp"
#include "dxil_waveops.hpp"
#include "dxil_spirv_c.h"
#include "opcodes/converter_impl.hpp"
#include "spirv_module.hpp"
#include "node.hpp"

#include <algorithm>

namespace dxil_spv
{
uint32_t get_node_io_from_annotate_handle(const llvm::CallInst *inst)
{
	auto *type_operand = llvm::cast<llvm::ConstantAggregate>(inst->getOperand(2));
	uint32_t node_io_flags = llvm::cast<llvm::ConstantInt>(type_operand->getOperand(0))->getUniqueInteger().getZExtValue();
	return node_io_flags;
}

static uint32_t get_node_stride_from_annotate_handle(const llvm::CallInst *inst)
{
	// This is a red herring, since the flags are wrong. Gotta keep digging ... >_<
	if (value_is_dx_op_instrinsic(inst->getOperand(1), DXIL::Op::IndexNodeHandle))
	{
		auto *index_handle = llvm::cast<llvm::CallInst>(inst->getOperand(1));
		inst = llvm::cast<llvm::CallInst>(index_handle->getOperand(1));
	}

	auto *type_operand = llvm::cast<llvm::ConstantAggregate>(inst->getOperand(2));
	uint32_t node_io_flags = llvm::cast<llvm::ConstantInt>(type_operand->getOperand(0))->getUniqueInteger().getZExtValue();
	uint32_t stride = llvm::cast<llvm::ConstantInt>(type_operand->getOperand(1))->getUniqueInteger().getZExtValue();

	if ((node_io_flags & DXIL::NodeIOTrackRWInputSharingBit) != 0)
	{
		stride = (stride + 3u) & ~3u;
		stride += 4;
	}

	return stride;
}

spv::Id emit_load_node_input_push_parameter(
	Converter::Impl &impl, NodeInputParameter param, spv::Id type)
{
	auto *access_offset_point = impl.allocate(spv::OpAccessChain, impl.builder().makePointer(
		spv::StorageClassPushConstant, type));
	access_offset_point->add_id(impl.node_input.node_dispatch_push_id);
	access_offset_point->add_id(impl.builder().makeUintConstant(param));
	impl.add(access_offset_point);

	auto *load_offset_point = impl.allocate(spv::OpLoad, type);
	load_offset_point->add_id(access_offset_point->id);
	impl.add(load_offset_point);

	return load_offset_point->id;
}

static spv::Id emit_load_node_input_push_pointer(
	Converter::Impl &impl, spv::Id ptr_id, spv::Id type_id, uint32_t alignment)
{
	auto *access_chain = impl.allocate(spv::OpAccessChain, impl.builder().makePointer(
		spv::StorageClassPhysicalStorageBuffer, type_id));
	access_chain->add_id(ptr_id);
	access_chain->add_id(impl.builder().makeUintConstant(0));
	impl.add(access_chain);

	auto *load_op = impl.allocate(spv::OpLoad, type_id);
	load_op->add_id(access_chain->id);
	load_op->add_literal(spv::MemoryAccessAlignedMask);
	load_op->add_literal(alignment);
	impl.add(load_op);

	return load_op->id;
}

static spv::Id emit_build_output_payload_offset(
    Converter::Impl &impl, const llvm::Value *base_offset, const llvm::Value *index, uint32_t stride)
{
	auto &builder = impl.builder();

	// The record index is clamped to the most records of one allocation (the limit of build_allocate_node_records), so
	// that a write with an index at or past the count of the allocation, which the application must not do, stays in
	// the payload memory and its sink (VKD3D_WORKGRAPH_PAYLOAD_SINK_SIZE of vkd3d-proton). A valid index is below the
	// count and does not change.
	uint32_t limit = std::min<uint32_t>((64 * 1024 - 15) / std::max<uint32_t>(stride, 1), 256);
	limit = std::max<uint32_t>(limit, 1);
	spv::Id index_id = impl.get_id_for_value(index);
	auto *in_range_op = impl.allocate(spv::OpULessThan, builder.makeBoolType());
	in_range_op->add_id(index_id);
	in_range_op->add_id(builder.makeUintConstant(limit));
	impl.add(in_range_op);

	auto *clamp_op = impl.allocate(spv::OpSelect, builder.makeUintType(32));
	clamp_op->add_id(in_range_op->id);
	clamp_op->add_id(index_id);
	clamp_op->add_id(builder.makeUintConstant(limit - 1));
	impl.add(clamp_op);

	auto *mul_op = impl.allocate(spv::OpIMul, builder.makeUintType(32));
	mul_op->add_id(clamp_op->id);
	mul_op->add_id(builder.makeUintConstant(stride));
	impl.add(mul_op);

	auto *add_op = impl.allocate(spv::OpIAdd, builder.makeUintType(32));
	add_op->add_id(impl.get_id_for_value(base_offset));
	add_op->add_id(mul_op->id);
	impl.add(add_op);

	return add_op->id;
}

static spv::Id emit_build_input_payload_offset(Converter::Impl &impl, const llvm::Value *value)
{
	// There is no extra offset in broadcast / thread. We've already resolved it.
	if (impl.node_input.launch_type != DXIL::NodeLaunchType::Coalescing)
		return 0;

	auto &builder = impl.builder();
	spv::Id u32_type = builder.makeUintType(32);

	// Compute the effective offset.
	auto *load_op = impl.allocate(spv::OpLoad, u32_type);
	load_op->add_id(impl.node_input.private_coalesce_offset_id);
	impl.add(load_op);

	auto *add_op = impl.allocate(spv::OpIAdd, u32_type);
	add_op->add_id(load_op->id);
	add_op->add_id(impl.get_id_for_value(value));
	impl.add(add_op);

	const spv::Id aux_ids[] = {
		impl.node_input.is_entry_point_id,
		impl.node_input.private_stride_var_id,
		impl.node_input.u32_array_ptr_type_id,
	};

	spv::Id call_id = impl.spirv_module.get_helper_call_id(HelperCall::NodeCoalescePayloadOffset,
	                                                       aux_ids, sizeof(aux_ids) / sizeof(aux_ids[0]));

	spv::Id ptr_offset_id =
		emit_load_node_input_push_parameter(impl, NodePayloadStrideOrOffsetsBDA, builder.makeVectorType(u32_type, 2));

	auto *call = impl.allocate(spv::OpFunctionCall, builder.makeUintType(64));
	call->add_id(call_id);
	call->add_id(add_op->id);
	call->add_id(ptr_offset_id);
	impl.add(call);

	return call->id;
}

bool emit_allocate_node_output_records(Converter::Impl &impl, const llvm::CallInst *inst)
{
	auto &builder = impl.builder();
	uint32_t is_per_thread = 0;
	if (!get_constant_operand(inst, 3, &is_per_thread))
		return false;

	if (!value_is_dx_op_instrinsic(inst->getOperand(1), DXIL::Op::AnnotateNodeHandle))
		return false;

	uint32_t stride = get_node_stride_from_annotate_handle(llvm::cast<llvm::CallInst>(inst->getOperand(1)));
	spv::Id node_index = impl.get_id_for_value(inst->getOperand(1));
	spv::Id alloc_count = impl.get_id_for_value(inst->getOperand(2));

	HelperCall required_call;
	if (is_per_thread)
	{
		if (value_is_statically_wave_uniform(impl, inst->getOperand(1)))
			required_call = HelperCall::AllocateThreadNodeRecords;
		else
			required_call = HelperCall::AllocateThreadNodeRecordsWaterfall;
	}
	else
		required_call = HelperCall::AllocateGroupNodeRecords;

	spv::Id call_id = impl.spirv_module.get_helper_call_id(required_call);

	auto *call_op = impl.allocate(spv::OpFunctionCall, inst, builder.makeUintType(32));
	call_op->add_id(call_id);
	spv::Id atomic_addr = emit_load_node_input_push_parameter(impl, NodePayloadOutputAtomicBDA, builder.makeUintType(64));
	call_op->add_id(atomic_addr);
	call_op->add_id(node_index);
	call_op->add_id(alloc_count);
	call_op->add_id(builder.makeUintConstant(stride));
	call_op->add_id(emit_load_node_input_push_parameter(impl, NodePayloadOutputOffset, builder.makeUintType(32)));
	impl.add(call_op);

	return true;
}

bool emit_get_node_record_ptr(Converter::Impl &impl, const llvm::CallInst *inst)
{
	auto &builder = impl.builder();
	if (!value_is_dx_op_instrinsic(inst->getOperand(1), DXIL::Op::AnnotateNodeRecordHandle))
		return false;

	auto *annotation = llvm::cast<llvm::CallInst>(inst->getOperand(1));
	auto *type_operand = llvm::cast<llvm::ConstantAggregate>(annotation->getOperand(2));

	uint32_t node_io_flags =
	    llvm::cast<llvm::ConstantInt>(type_operand->getOperand(0))->getUniqueInteger().getZExtValue();

	Converter::Impl::TypeLayoutFlags flags = Converter::Impl::TYPE_LAYOUT_PHYSICAL_BIT;

	if ((node_io_flags & DXIL::NodeIOReadWriteBit) == 0)
		flags |= Converter::Impl::TYPE_LAYOUT_READ_ONLY_BIT;
	// We might have to promote this to coherent if device-scope barrier is used just like normal UAVs.
	if ((node_io_flags & DXIL::NodeIOGloballyCoherentBit) != 0)
		flags |= Converter::Impl::TYPE_LAYOUT_COHERENT_BIT;

	if (impl.execution_mode_meta.memory_model == spv::MemoryModelGLSL450)
	{
		if ((node_io_flags & DXIL::NodeIOInputBit) != 0 && impl.shader_analysis.require_node_input_group_coherence)
			flags |= Converter::Impl::TYPE_LAYOUT_COHERENT_BIT;
		else if ((node_io_flags & DXIL::NodeIOOutputBit) != 0 && impl.shader_analysis.require_node_output_group_coherence)
			flags |= Converter::Impl::TYPE_LAYOUT_COHERENT_BIT;
	}

	spv::Id physical_block_type_id =
	    impl.get_type_id(inst->getType(), Converter::Impl::TYPE_LAYOUT_BLOCK_BIT | flags);
	spv::Id physical_type_id = impl.get_type_id(inst->getType(), Converter::Impl::TYPE_LAYOUT_PHYSICAL_BIT);

	spv::Id addr;

	if (value_is_dx_op_instrinsic(annotation->getOperand(1), DXIL::Op::AllocateNodeOutputRecords))
	{
		spv::Id base_addr = emit_load_node_input_push_parameter(impl, NodePayloadOutputBDA, builder.makeUintType(64));

		// The NodeIOTracking flags only exist on the annotation for AllocateNodeOutputRecords for some reason ...
		// Probably a DXC bug, but oh well.
		auto *alloc_node_outputs = llvm::cast<llvm::CallInst>(annotation->getOperand(1));
		auto *real_annotation = llvm::cast<llvm::CallInst>(alloc_node_outputs->getOperand(1));

		spv::Id offset_id = emit_build_output_payload_offset(impl, annotation->getOperand(1), inst->getOperand(2),
		                                                     get_node_stride_from_annotate_handle(real_annotation));

		auto *cast_op = impl.allocate(spv::OpUConvert, builder.makeUintType(64));
		cast_op->add_id(offset_id);
		impl.add(cast_op);

		auto *add_op = impl.allocate(spv::OpIAdd, builder.makeUintType(64));
		add_op->add_id(base_addr);
		add_op->add_id(cast_op->id);
		impl.add(add_op);

		addr = add_op->id;
	}
	else
	{
		auto *load_op = impl.allocate(spv::OpLoad, builder.makeUintType(64));
		load_op->add_id(impl.node_input.private_bda_var_id);
		impl.add(load_op);
		addr = load_op->id;

		spv::Id addr_offset_id = emit_build_input_payload_offset(impl, inst->getOperand(2));

		if (addr_offset_id != 0)
		{
			auto *add_op = impl.allocate(spv::OpIAdd, builder.makeUintType(64));
			add_op->add_id(addr);
			add_op->add_id(addr_offset_id);
			impl.add(add_op);
			addr = add_op->id;
		}
	}

	auto *cast_op = impl.allocate(spv::OpConvertUToPtr, physical_block_type_id);
	cast_op->add_id(addr);
	impl.add(cast_op);

	// Start the chain at the first member.
	// This way we get coherency / read-only to propagate properly.
	auto *chain_op = impl.allocate(spv::OpAccessChain, inst, physical_type_id);
	chain_op->add_id(cast_op->id);
	chain_op->add_id(builder.makeUintConstant(0));
	impl.add(chain_op);

	if (impl.execution_mode_meta.memory_model == spv::MemoryModelVulkan &&
	    (flags & Converter::Impl::TYPE_LAYOUT_COHERENT_BIT) != 0)
	{
		// Need to propgate this information down.
		impl.llvm_vkmm_coherent_ptrs.push_back(inst);
	}

	return true;
}

bool emit_increment_output_count(Converter::Impl &impl, const llvm::CallInst *inst)
{
	auto &builder = impl.builder();

	uint32_t is_per_thread = 0;
	if (!get_constant_operand(inst, 3, &is_per_thread))
		return false;

	if (!value_is_dx_op_instrinsic(inst->getOperand(1), DXIL::Op::AnnotateNodeHandle))
		return false;

	spv::Id call_id = impl.spirv_module.get_helper_call_id(
	    is_per_thread ? HelperCall::ThreadIncrementOutputCount : HelperCall::GroupIncrementOutputCount);

	spv::Id atomic_addr = emit_load_node_input_push_parameter(impl, NodePayloadOutputAtomicBDA, builder.makeUintType(64));
	spv::Id node_index = impl.get_id_for_value(inst->getOperand(1));
	spv::Id alloc_count = impl.get_id_for_value(inst->getOperand(2));

	auto *call_op = impl.allocate(spv::OpFunctionCall, builder.makeVoidType());
	call_op->add_id(call_id);
	call_op->add_id(atomic_addr);
	call_op->add_id(node_index);
	call_op->add_id(alloc_count);
	call_op->add_id(emit_load_node_input_push_parameter(impl, NodePayloadOutputOffset, builder.makeUintType(32)));
	impl.add(call_op);

	return true;
}

bool emit_output_complete(Converter::Impl &impl, const llvm::CallInst *inst)
{
	return true;
}

bool emit_get_input_record_count(Converter::Impl &impl, const llvm::CallInst *inst)
{
	spv::Id u32_type = impl.builder().makeUintType(32);
	auto *load_op = impl.allocate(spv::OpLoad, inst, u32_type);
	load_op->add_id(impl.node_input.private_coalesce_count_id);
	impl.add(load_op);
	return true;
}

bool emit_finished_cross_group_sharing(Converter::Impl &impl, const llvm::CallInst *inst)
{
	spv::Id call_id = impl.spirv_module.get_helper_call_id(HelperCall::FinishCrossGroupSharing);

	auto *load_op = impl.allocate(spv::OpLoad, impl.builder().makeUintType(64));
	load_op->add_id(impl.node_input.private_bda_var_id);
	impl.add(load_op);

	auto *add_op = impl.allocate(spv::OpIAdd, impl.builder().makeUintType(64));
	add_op->add_id(load_op->id);
	// Use the last 4 bytes of the node as the u32 cookie.
	// We don't have the node pointer type here, so this is the most convenient approach.
	add_op->add_id(impl.builder().makeUint64Constant(impl.node_input.payload_stride - 4));
	impl.add(add_op);

	auto *call_op = impl.allocate(spv::OpFunctionCall, inst, impl.builder().makeBoolType());
	call_op->add_id(call_id);
	call_op->add_id(add_op->id);
	impl.add(call_op);

	return true;
}

static bool emit_barrier(Converter::Impl &impl, uint32_t memory_flags, uint32_t semantic_flags)
{
	auto &builder = impl.builder();
	bool is_sync = (semantic_flags & DXIL::GroupSyncBit) != 0;
	auto *op = impl.allocate(is_sync ? spv::OpControlBarrier : spv::OpMemoryBarrier);
	if (is_sync)
		op->add_id(builder.makeUintConstant(spv::ScopeWorkgroup));

	// Unless we observe device scoped barrier, keep the scope narrow.
	spv::Scope memory_scope = stage_supports_workgroups(impl) ? spv::ScopeWorkgroup : spv::ScopeInvocation;

	if ((semantic_flags & DXIL::DeviceScopeBit) != 0)
	{
		memory_scope =
				impl.execution_mode_meta.memory_model == spv::MemoryModelVulkan
					? spv::ScopeQueueFamily
					: spv::ScopeDevice;
	}

	op->add_id(builder.makeUintConstant(memory_scope));

	uint32_t semantics = spv::MemorySemanticsAcquireReleaseMask;
	if ((memory_flags & (DXIL::MemoryTypeNodeInputBit | DXIL::MemoryTypeNodeOutputBit | DXIL::MemoryTypeUavBit)) != 0)
		semantics |= spv::MemorySemanticsUniformMemoryMask;
	if ((memory_flags & DXIL::MemoryTypeUavBit) != 0)
		semantics |= spv::MemorySemanticsImageMemoryMask;

	if (stage_supports_workgroups(impl) && (memory_flags & DXIL::MemoryTypeGroupSharedBit) != 0)
		semantics |= spv::MemorySemanticsWorkgroupMemoryMask;

	op->add_id(builder.makeUintConstant(semantics));

	if (memory_scope != spv::ScopeInvocation || is_sync)
		impl.add(op);

	return true;
}

bool emit_barrier_by_memory_type(Converter::Impl &impl, const llvm::CallInst *inst)
{
	uint32_t memory_flags = 0;
	uint32_t semantics_flags = 0;
	if (!get_constant_operand(inst, 1, &memory_flags) ||
	    !get_constant_operand(inst, 2, &semantics_flags))
	{
		return false;
	}

	return emit_barrier(impl, memory_flags, semantics_flags);
}

bool emit_barrier_by_memory_handle(Converter::Impl &impl, const llvm::CallInst *inst)
{
	uint32_t semantics = 0;
	if (!get_constant_operand(inst, 2, &semantics))
		return false;

	if (value_is_dx_op_instrinsic(inst->getOperand(1), DXIL::Op::AnnotateHandle))
	{
		// Plain UAV.
		return emit_barrier(impl, DXIL::MemoryTypeUavBit, semantics);
	}
	else
		return false;
}

bool emit_barrier_by_node_record_handle(Converter::Impl &impl, const llvm::CallInst *inst)
{
	uint32_t semantics = 0;
	if (!get_constant_operand(inst, 2, &semantics))
		return false;

	if (value_is_dx_op_instrinsic(inst->getOperand(1), DXIL::Op::AnnotateNodeRecordHandle))
	{
		auto *annotation = llvm::cast<llvm::CallInst>(inst->getOperand(1));
		uint32_t node_io = get_node_io_from_annotate_handle(annotation);
		if ((node_io & DXIL::NodeIOInputBit) != 0)
			return emit_barrier(impl, DXIL::MemoryTypeNodeInputBit, semantics);
		else if ((node_io & DXIL::NodeIOOutputBit) != 0)
			return emit_barrier(impl, DXIL::MemoryTypeNodeOutputBit, semantics);
		else
			return false;
	}
	else
		return false;
}

bool emit_index_node_handle(Converter::Impl &impl, const llvm::CallInst *inst)
{
	// This is fairly easy, just add. This becomes the index into atomic array.
	auto &builder = impl.builder();
	auto *add_op = impl.allocate(spv::OpIAdd, inst, builder.makeUintType(32));
	add_op->add_id(impl.get_id_for_value(inst->getOperand(1)));
	add_op->add_id(impl.get_id_for_value(inst->getOperand(2)));
	impl.add(add_op);
	return true;
}

bool emit_annotate_node_handle(Converter::Impl &impl, const llvm::CallInst *inst)
{
	// Not sure why there are two separate opcodes for annotating a handle, but DXIL's gonna DXIL ...
	if (value_is_dx_op_instrinsic(inst->getOperand(1), DXIL::Op::IndexNodeHandle))
	{
		// Trivially forward the annotation.
		impl.rewrite_value(inst, impl.get_id_for_value(inst->getOperand(1)));
		return true;
	}

	if (!value_is_dx_op_instrinsic(inst->getOperand(1), DXIL::Op::CreateNodeOutputHandle))
		return false;

	auto *node_output = llvm::cast<llvm::CallInst>(inst->getOperand(1));
	uint32_t node_meta_index = 0;
	if (!get_constant_operand(node_output, 1, &node_meta_index))
		return false;

	if (node_meta_index >= impl.node_outputs.size())
		return false;

	auto &node_meta = impl.node_outputs[node_meta_index];
	impl.rewrite_value(inst, node_meta.spec_constant_node_index);
	return true;
}

bool emit_create_node_input_record_handle(Converter::Impl &, const llvm::CallInst *)
{
	// Node input index must be 0, since there's only one node input.
	// Do nothing here. We have to annotate the handle first, and there we can look at the node instruction.
	return true;
}

bool emit_create_node_output_handle(Converter::Impl &, const llvm::CallInst *)
{
	// Do nothing here. We have to annotate the handle first, and there we can look at the node instruction.
	return true;
}

bool emit_annotate_node_record_handle(Converter::Impl &, const llvm::CallInst *inst)
{
	return value_is_dx_op_instrinsic(inst->getOperand(1), DXIL::Op::CreateNodeInputRecordHandle) ||
	       value_is_dx_op_instrinsic(inst->getOperand(1), DXIL::Op::AllocateNodeOutputRecords);
}

bool emit_node_output_is_valid(Converter::Impl &impl, const llvm::CallInst *inst)
{
	auto &builder = impl.builder();
	auto u32 = builder.makeUintType(32);
	auto boolean = builder.makeBoolType();
	auto zero = builder.makeUintConstant(0);
	spv::Id index = zero;

	// Keep the relative index. The routed handle can point to an unrolled
	// recursion slot, which is not the physical bit index in the graph.
	const llvm::Value *handle = inst->getOperand(1);
	bool indexed = false;
	while (value_is_dx_op_instrinsic(handle, DXIL::Op::AnnotateNodeHandle) ||
	       value_is_dx_op_instrinsic(handle, DXIL::Op::IndexNodeHandle))
	{
		auto *call = llvm::cast<llvm::CallInst>(handle);
		if (value_is_dx_op_instrinsic(call, DXIL::Op::IndexNodeHandle))
		{
			if (indexed)
				return false;
			index = impl.get_id_for_value(call->getOperand(2));
			indexed = true;
		}
		handle = call->getOperand(1);
	}

	uint32_t output;
	if (!value_is_dx_op_instrinsic(handle, DXIL::Op::CreateNodeOutputHandle) ||
	    !get_constant_operand(llvm::cast<llvm::CallInst>(handle), 1, &output) || output >= impl.node_outputs.size())
		return false;

	auto &meta = impl.node_outputs[output];
	auto spec_id = NodeSpecIdOutputBase + output;
	auto make_spec = [&](unsigned id, const char *name) {
		auto value = builder.makeUintConstant(0, true);
		builder.addDecoration(value, spv::DecorationSpecId, int(id));
		builder.addName(value, name);
		return value;
	};

	// Multiple IsValid calls on one output must share the same SpecIds.
	if (!meta.presence_id)
	{
		meta.presence_id = make_spec(DXIL_SPV_NODE_PRESENCE_ID(spec_id), "NodePresence");
		if (meta.array_size > 32)
			meta.span_id = make_spec(DXIL_SPV_NODE_SPAN_ID(spec_id), "NodeSpan");
	}

	auto binary = [&](spv::Op opcode, spv::Id type, spv::Id a, spv::Id b) {
		auto *op = impl.allocate(opcode, type);
		op->add_id(a);
		op->add_id(b);
		impl.add(op);
		return op->id;
	};
	auto limit = meta.span_id ? meta.span_id : builder.makeUintConstant(meta.array_size);
	auto in_range = binary(spv::OpULessThan, boolean, index, limit);
	spv::Id word = meta.presence_id;
	spv::Id bit = index;

	if (meta.span_id)
	{
		// Select a safe slot BEFORE addressing memory. Even an entirely
		// absent output has a readable word 0 in the program's table.
		auto slot = binary(spv::OpIAdd, u32, meta.presence_id, index);
		auto *safe = impl.allocate(spv::OpSelect, u32);
		safe->add_id(in_range);
		safe->add_id(slot);
		safe->add_id(zero);
		impl.add(safe);
		bit = safe->id;
		auto word_index = binary(spv::OpShiftRightLogical, u32, bit, builder.makeUintConstant(5));
		auto table = emit_load_node_input_push_parameter(impl, NodePresenceBDA, impl.node_input.u32_array_ptr_type_id);
		auto *ptr = impl.allocate(spv::OpAccessChain, builder.makePointer(spv::StorageClassPhysicalStorageBuffer, u32));
		ptr->add_id(table);
		ptr->add_id(zero);
		ptr->add_id(word_index);
		impl.add(ptr);
		auto *load = impl.allocate(spv::OpLoad, u32);
		load->add_id(ptr->id);
		load->add_literal(spv::MemoryAccessAlignedMask);
		load->add_literal(sizeof(uint32_t));
		impl.add(load);
		word = load->id;
	}

	auto shift = binary(spv::OpBitwiseAnd, u32, bit, builder.makeUintConstant(31));
	auto mask = binary(spv::OpShiftLeftLogical, u32, builder.makeUintConstant(1), shift);
	auto present = binary(spv::OpINotEqual, boolean, binary(spv::OpBitwiseAnd, u32, word, mask), zero);
	impl.rewrite_value(inst, binary(spv::OpLogicalAnd, boolean, in_range, present));
	return true;
}

bool emit_get_remaining_recursion_levels(Converter::Impl &impl, const llvm::CallInst *inst)
{
	auto &builder = impl.builder();
	spv::Id id = emit_load_node_input_push_parameter(impl, NodeRemainingRecursionLevels, builder.makeUintType(32));
	impl.rewrite_value(inst, id);
	return true;
}

static spv::Id emit_real_builtin_id(Converter::Impl &impl, spv::Id &id, spv::BuiltIn builtin)
{
	if (id)
		return id;

	// Build our own true workgroup ID. This is hidden from application.
	auto &builder = impl.builder();
	spv::Id u32_type = builder.makeUintType(32);
	spv::Id uvec3_type = builder.makeVectorType(u32_type, 3);
	spv::Id workgroup_id = impl.create_variable(spv::StorageClassInput, uvec3_type);
	builder.addDecoration(workgroup_id, spv::DecorationBuiltIn, builtin);
	id = workgroup_id;
	return id;
}

static spv::Id emit_real_workgroup_id(Converter::Impl &impl)
{
	return emit_real_builtin_id(impl, impl.node_input.real_workgroup_id, spv::BuiltInWorkgroupId);
}

static spv::Id emit_real_global_invocation_id(Converter::Impl &impl)
{
	return emit_real_builtin_id(impl, impl.node_input.real_global_invocation_id, spv::BuiltInGlobalInvocationId);
}

static spv::Id emit_linear_node_index(Converter::Impl &impl)
{
	auto &builder = impl.builder();
	spv::Id u32_type = builder.makeUintType(32);
	spv::Id uvec3_type = builder.makeVectorType(u32_type, 3);
	spv::Id workgroup_id = emit_real_workgroup_id(impl);

	auto *load_wg_id = impl.allocate(spv::OpLoad, uvec3_type);
	load_wg_id->add_id(workgroup_id);
	impl.add(load_wg_id);

	auto *wg_x = impl.allocate(spv::OpCompositeExtract, u32_type);
	wg_x->add_id(load_wg_id->id);
	wg_x->add_literal(0);
	impl.add(wg_x);

	auto *wg_y = impl.allocate(spv::OpCompositeExtract, u32_type);
	wg_y->add_id(load_wg_id->id);
	wg_y->add_literal(1);
	impl.add(wg_y);

	auto *y_node_index = impl.allocate(spv::OpIMul, u32_type);
	y_node_index->add_id(wg_y->id);
	y_node_index->add_id(builder.makeUintConstant(32 * 1024));
	impl.add(y_node_index);

	auto *linear_wg_index = impl.allocate(spv::OpIAdd, u32_type);
	linear_wg_index->add_id(y_node_index->id);
	linear_wg_index->add_id(wg_x->id);
	impl.add(linear_wg_index);

	spv::Id linear_id;

	if (impl.node_input.launch_type == DXIL::NodeLaunchType::Thread)
	{
		spv::Id workgroup_size = builder.makeUintConstant(1, true);
		builder.addDecoration(workgroup_size, spv::DecorationSpecId, 0); // TODO: Make this configurable.
		builder.addName(workgroup_size, "ThreadGroupSize");

		auto *mul_wg_index = impl.allocate(spv::OpIMul, u32_type);
		mul_wg_index->add_id(linear_wg_index->id);
		mul_wg_index->add_id(workgroup_size);
		impl.add(mul_wg_index);

		spv::Id local_invocation_id = impl.spirv_module.get_builtin_shader_input(spv::BuiltInLocalInvocationIndex);
		auto *load_local = impl.allocate(spv::OpLoad, u32_type);
		load_local->add_id(local_invocation_id);
		impl.add(load_local);

		auto *add_op = impl.allocate(spv::OpIAdd, u32_type);
		add_op->add_id(mul_wg_index->id);
		add_op->add_id(load_local->id);
		impl.add(add_op);
		linear_id = add_op->id;
	}
	else if (impl.node_input.launch_type == DXIL::NodeLaunchType::Coalescing)
	{
		auto *mul_wg_index = impl.allocate(spv::OpIMul, u32_type);
		mul_wg_index->add_id(linear_wg_index->id);
		mul_wg_index->add_id(builder.makeUintConstant(impl.node_input.coalesce_stride));
		impl.add(mul_wg_index);
		linear_id = mul_wg_index->id;
	}
	else
	{
		linear_id = linear_wg_index->id;
	}

	spv::Id linear_ptr = emit_load_node_input_push_parameter(
	    impl, NodeLinearOffsetBDA, impl.node_input.u32_ptr_type_id);
	spv::Id linear_offset = emit_load_node_input_push_pointer(
	    impl, linear_ptr, u32_type, sizeof(uint32_t));

	auto *offset_op = impl.allocate(spv::OpIAdd, u32_type);
	offset_op->add_id(linear_id);
	offset_op->add_id(linear_offset);
	impl.add(offset_op);

	if (impl.node_input.launch_type == DXIL::NodeLaunchType::Broadcasting)
	{
		// Select between static payload and WorkGroupID.xy driven payload.
		auto *linear_id_select = impl.allocate(spv::OpSelect, u32_type);
		linear_id_select->add_id(impl.node_input.is_static_broadcast_node_id);
		linear_id_select->add_id(linear_offset);
		linear_id_select->add_id(offset_op->id);
		impl.add(linear_id_select);
		return linear_id_select->id;
	}
	else
		return offset_op->id;
}

static bool emit_payload_pointer_resolve(Converter::Impl &impl, spv::Id linear_node_index_id,
                                         DXIL::NodeLaunchType launch_type, bool is_entry_point)
{
	auto &builder = impl.builder();
	spv::Id u32_type = builder.makeUintType(32);
	spv::Id u64_type = builder.makeUintType(64);

	if (launch_type != DXIL::NodeLaunchType::Coalescing && impl.node_input.private_bda_var_id)
	{
		auto *payload_base = impl.allocate(spv::OpLoad, u64_type);
		payload_base->add_id(impl.node_input.private_bda_var_id);
		impl.add(payload_base);

		spv::Id payload_offset_id;

		// Entry points are linear. Read 64-bit stride (direct or from GPU input buffer)
		// and multiply in 64-bit unsigned arithmetic so record_index * stride cannot wrap at 4 GiB.
		if (is_entry_point)
		{
			auto *stride_load = impl.allocate(spv::OpLoad, u64_type);
			stride_load->add_id(impl.node_input.private_stride_var_id);
			impl.add(stride_load);

			auto *index_u64 = impl.allocate(spv::OpUConvert, u64_type);
			index_u64->add_id(linear_node_index_id);
			impl.add(index_u64);

			auto *payload_offset = impl.allocate(spv::OpIMul, u64_type);
			payload_offset->add_id(index_u64->id);
			payload_offset->add_id(stride_load->id);
			impl.add(payload_offset);

			payload_offset_id = payload_offset->id;
		}
		else
		{
			spv::Id uvec2_type = builder.makeVectorType(u32_type, 2);
			spv::Id payload_stride_ptr_uvec2 = emit_load_node_input_push_parameter(
				impl, NodePayloadStrideOrOffsetsBDA, uvec2_type);

			auto *cast_op = impl.allocate(spv::OpBitcast, impl.node_input.u32_array_ptr_type_id);
			cast_op->add_id(payload_stride_ptr_uvec2);
			impl.add(cast_op);

			// Load offset to payload indirectly.
			auto *offset_chain = impl.allocate(
				spv::OpInBoundsAccessChain,
				builder.makePointer(spv::StorageClassPhysicalStorageBuffer, u32_type));

			offset_chain->add_id(cast_op->id);
			offset_chain->add_id(builder.makeUintConstant(0));
			offset_chain->add_id(linear_node_index_id);
			impl.add(offset_chain);

			auto *load_op = impl.allocate(spv::OpLoad, u32_type);
			load_op->add_id(offset_chain->id);
			load_op->add_literal(spv::MemoryAccessAlignedMask);
			load_op->add_literal(sizeof(uint32_t));
			impl.add(load_op);

			auto *upconv = impl.allocate(spv::OpUConvert, u64_type);
			upconv->add_id(load_op->id);
			impl.add(upconv);

			payload_offset_id = upconv->id;
		}

		auto *offset_payload = impl.allocate(spv::OpIAdd, u64_type);
		offset_payload->add_id(payload_base->id);
		offset_payload->add_id(payload_offset_id);
		impl.add(offset_payload);

		auto *store_op = impl.allocate(spv::OpStore);
		store_op->add_id(impl.node_input.private_bda_var_id);
		store_op->add_id(offset_payload->id);
		impl.add(store_op);
	}
	else if (launch_type == DXIL::NodeLaunchType::Coalescing)
	{
		// For Coalesce, we can load an array of payloads, have to defer the resolve.
		// Fortunately, we don't have to read the payload in dispatcher, so we're okay.
		spv::Id end_ptr = emit_load_node_input_push_parameter(impl, NodeEndNodesBDA, impl.node_input.u32_ptr_type_id);
		spv::Id end_id = emit_load_node_input_push_pointer(impl, end_ptr, u32_type, sizeof(uint32_t));

		auto *store_op = impl.allocate(spv::OpStore);
		store_op->add_id(impl.node_input.private_coalesce_offset_id);
		store_op->add_id(linear_node_index_id);
		impl.add(store_op);

		auto *count_id = impl.allocate(spv::OpISub, u32_type);
		count_id->add_id(end_id);
		count_id->add_id(linear_node_index_id);
		impl.add(count_id);

		if (!impl.glsl_std450_ext)
			impl.glsl_std450_ext = builder.import("GLSL.std.450");
		auto *min_id = impl.allocate(spv::OpExtInst, u32_type);
		min_id->add_id(impl.glsl_std450_ext);
		min_id->add_literal(GLSLstd450UMin);
		min_id->add_id(count_id->id);
		min_id->add_id(builder.makeUintConstant(impl.node_input.coalesce_stride));
		impl.add(min_id);

		store_op = impl.allocate(spv::OpStore);
		store_op->add_id(impl.node_input.private_coalesce_count_id);
		store_op->add_id(min_id->id);
		impl.add(store_op);
	}

	return true;
}

static CFGNode *emit_workgraph_dispatcher_path_broadcast_static_payload(
	Converter::Impl &impl, CFGNode *path, spv::Id main_entry_id)
{
	impl.current_block = &path->ir.operations;
	auto &builder = impl.builder();
	spv::Id u32_type = builder.makeUintType(32);
	spv::Id uvec3_type = builder.makeVectorType(u32_type, 3);

	spv::Id workgroup_var_id = emit_real_workgroup_id(impl);
	spv::Id global_invocation_id = emit_real_global_invocation_id(impl);

	auto *load_wg = impl.allocate(spv::OpLoad, uvec3_type);
	load_wg->add_id(workgroup_var_id);
	impl.add(load_wg);

	auto *load_gid = impl.allocate(spv::OpLoad, uvec3_type);
	load_gid->add_id(global_invocation_id);
	impl.add(load_gid);

	auto *store_op = impl.allocate(spv::OpStore);
	store_op->add_id(impl.spirv_module.get_builtin_shader_input(spv::BuiltInWorkgroupId));
	store_op->add_id(load_wg->id);
	impl.add(store_op);

	store_op = impl.allocate(spv::OpStore);
	store_op->add_id(impl.spirv_module.get_builtin_shader_input(spv::BuiltInGlobalInvocationId));
	store_op->add_id(load_gid->id);
	impl.add(store_op);

	auto *call_op = impl.allocate(spv::OpFunctionCall, impl.builder().makeVoidType());
	call_op->add_id(main_entry_id);
	impl.add(call_op);

	return path;
}

static CFGNode *emit_workgraph_dispatcher_path_broadcast_amplified(
    Converter::Impl &impl, CFGNodePool &pool, CFGNode *path,
    spv::Id main_entry_id, bool broadcast_has_max_grid)
{
	impl.current_block = &path->ir.operations;
	auto &builder = impl.builder();
	spv::Id bool_type = builder.makeBoolType();
	spv::Id u32_type = builder.makeUintType(32);
	spv::Id u64_type = builder.makeUintType(64);
	spv::Id uvec3_type = builder.makeVectorType(u32_type, 3);
	spv::Id real_workgroup_var_id = emit_real_workgroup_id(impl);

	// Load gl_WorkGroupID.z.
	auto *load_wg = impl.allocate(spv::OpLoad, uvec3_type);
	load_wg->add_id(real_workgroup_var_id);
	impl.add(load_wg);

	auto *dispatch_z = impl.allocate(spv::OpCompositeExtract, u32_type);
	dispatch_z->add_id(load_wg->id);
	dispatch_z->add_literal(2);
	impl.add(dispatch_z);

	auto *dispatch_z_u64 = impl.allocate(spv::OpUConvert, u64_type);
	dispatch_z_u64->add_id(dispatch_z->id);
	impl.add(dispatch_z_u64);

	spv::Id num_workgroups_var_id = impl.spirv_module.get_builtin_shader_input(spv::BuiltInNumWorkgroups);
	auto *num_workgroups = impl.allocate(spv::OpLoad, uvec3_type);
	num_workgroups->add_id(num_workgroups_var_id);
	impl.add(num_workgroups);

	auto *num_workgroups_z = impl.allocate(spv::OpCompositeExtract, u32_type);
	num_workgroups_z->add_id(num_workgroups->id);
	num_workgroups_z->add_literal(2);
	impl.add(num_workgroups_z);

	auto *num_workgroups_z_u64 = impl.allocate(spv::OpUConvert, u64_type);
	num_workgroups_z_u64->add_id(num_workgroups_z->id);
	impl.add(num_workgroups_z_u64);

	spv::Id target_dispatch_grid[3] = {};

	if (broadcast_has_max_grid && impl.node_input.dispatch_grid.count)
	{
		auto *load_bda = impl.allocate(spv::OpLoad, u64_type);
		load_bda->add_id(impl.node_input.private_bda_var_id);
		impl.add(load_bda);

		auto *offset_ptr = impl.allocate(spv::OpIAdd, u64_type);
		offset_ptr->add_id(load_bda->id);
		offset_ptr->add_id(builder.makeUint64Constant(impl.node_input.dispatch_grid.offset));
		impl.add(offset_ptr);

		spv::Id u32_grid_type_id = impl.get_type_id(DXIL::ComponentType::U32, 1,
		                                            impl.node_input.dispatch_grid.count);
		spv::Id grid_type_id = impl.get_type_id(impl.node_input.dispatch_grid.component_type,
		                                        1, impl.node_input.dispatch_grid.count);

		auto *grid_cast = impl.allocate(
		    spv::OpBitcast, builder.makePointer(spv::StorageClassPhysicalStorageBuffer, grid_type_id));
		grid_cast->add_id(offset_ptr->id);
		impl.add(grid_cast);

		auto *load_grid = impl.allocate(spv::OpLoad, grid_type_id);
		load_grid->add_id(grid_cast->id);
		load_grid->add_literal(spv::MemoryAccessAlignedMask);
		load_grid->add_literal(impl.node_input.dispatch_grid.component_type == DXIL::ComponentType::U32 ?
		                           sizeof(uint32_t) : sizeof(uint16_t));
		impl.add(load_grid);

		if (impl.node_input.dispatch_grid.component_type == DXIL::ComponentType::U16)
		{
			auto *conv_op = impl.allocate(spv::OpUConvert, u32_grid_type_id);
			conv_op->add_id(load_grid->id);
			impl.add(conv_op);
			load_grid = conv_op;
		}

		for (uint32_t i = 0; i < impl.node_input.dispatch_grid.count; i++)
		{
			if (impl.node_input.dispatch_grid.count == 1)
			{
				target_dispatch_grid[i] = load_grid->id;
			}
			else
			{
				auto *ext = impl.allocate(spv::OpCompositeExtract, u32_type);
				ext->add_id(load_grid->id);
				ext->add_literal(i);
				impl.add(ext);
				target_dispatch_grid[i] = ext->id;
			}
		}

		for (uint32_t i = impl.node_input.dispatch_grid.count; i < 3; i++)
			target_dispatch_grid[i] = builder.makeUintConstant(1);
	}
	else
	{
		for (uint32_t i = 0; i < 3; i++)
			target_dispatch_grid[i] = impl.node_input.max_broadcast_grid_id[i];
	}

	// Explicit empty-grid guard before any division or modulo.
	auto *gx_zero = impl.allocate(spv::OpIEqual, bool_type);
	gx_zero->add_id(target_dispatch_grid[0]);
	gx_zero->add_id(builder.makeUintConstant(0));
	impl.add(gx_zero);

	auto *gy_zero = impl.allocate(spv::OpIEqual, bool_type);
	gy_zero->add_id(target_dispatch_grid[1]);
	gy_zero->add_id(builder.makeUintConstant(0));
	impl.add(gy_zero);

	auto *gz_zero = impl.allocate(spv::OpIEqual, bool_type);
	gz_zero->add_id(target_dispatch_grid[2]);
	gz_zero->add_id(builder.makeUintConstant(0));
	impl.add(gz_zero);

	auto *xy_zero = impl.allocate(spv::OpLogicalOr, bool_type);
	xy_zero->add_id(gx_zero->id);
	xy_zero->add_id(gy_zero->id);
	impl.add(xy_zero);

	auto *is_empty = impl.allocate(spv::OpLogicalOr, bool_type);
	is_empty->add_id(xy_zero->id);
	is_empty->add_id(gz_zero->id);
	impl.add(is_empty);

	auto *grid_nonempty = pool.create_node();
	auto *slice_load = pool.create_node();
	auto *slice_merge = pool.create_node();
	auto *loop_header = pool.create_node();
	auto *loop_body = pool.create_node();
	auto *loop_continue = pool.create_node();
	auto *loop_merge = pool.create_node();
	auto *done_block = pool.create_node();
	path->name = "path";
	grid_nonempty->name = "grid-nonempty";
	slice_load->name = "slice-load";
	slice_merge->name = "slice-merge";
	loop_header->name = "loop-header";
	loop_body->name = "loop-body";
	loop_continue->name = "loop-continue";
	loop_merge->name = "loop-merge";
	done_block->name = "done";

	path->ir.terminator.type = Terminator::Type::Condition;
	path->ir.terminator.conditional_id = is_empty->id;
	path->ir.terminator.true_block = done_block;
	path->ir.terminator.false_block = grid_nonempty;
	path->add_branch(done_block);
	path->add_branch(grid_nonempty);

	// Optional sub-grid slice from NodeBroadcastSliceBDA:
	// struct vkd3d_wg_broadcast_slice { uint64_t group_start; uint32_t group_count; uint32_t flags; };
	// A null BDA or group_count == 0 runs the unsliced full grid [0, gx * gy * gz).
	impl.current_block = &grid_nonempty->ir.operations;
	spv::Id slice_ptr_id = emit_load_node_input_push_parameter(
	    impl, NodeBroadcastSliceBDA, impl.node_input.u32_array_ptr_type_id);
	auto *slice_addr_op = impl.allocate(spv::OpConvertPtrToU, u64_type);
	slice_addr_op->add_id(slice_ptr_id);
	impl.add(slice_addr_op);

	auto *has_slice_bda = impl.allocate(spv::OpINotEqual, bool_type);
	has_slice_bda->add_id(slice_addr_op->id);
	has_slice_bda->add_id(builder.makeUint64Constant(0));
	impl.add(has_slice_bda);

	grid_nonempty->ir.terminator.type = Terminator::Type::Condition;
	grid_nonempty->ir.terminator.conditional_id = has_slice_bda->id;
	grid_nonempty->ir.terminator.true_block = slice_load;
	grid_nonempty->ir.terminator.false_block = slice_merge;
	grid_nonempty->add_branch(slice_load);
	grid_nonempty->add_branch(slice_merge);

	impl.current_block = &slice_load->ir.operations;
	spv::Id u32_psb_ptr_type = builder.makePointer(spv::StorageClassPhysicalStorageBuffer, u32_type);
	auto load_slice_word = [&](uint32_t word_index) -> spv::Id {
		auto *chain = impl.allocate(spv::OpAccessChain, u32_psb_ptr_type);
		chain->add_id(slice_ptr_id);
		chain->add_id(builder.makeUintConstant(0));
		chain->add_id(builder.makeUintConstant(word_index));
		impl.add(chain);

		auto *ld = impl.allocate(spv::OpLoad, u32_type);
		ld->add_id(chain->id);
		ld->add_literal(spv::MemoryAccessAlignedMask);
		ld->add_literal(sizeof(uint32_t));
		impl.add(ld);
		return ld->id;
	};

	spv::Id slice_start_lo = load_slice_word(0);
	spv::Id slice_start_hi = load_slice_word(1);
	spv::Id slice_count_loaded = load_slice_word(2);

	auto *start_lo_u64 = impl.allocate(spv::OpUConvert, u64_type);
	start_lo_u64->add_id(slice_start_lo);
	impl.add(start_lo_u64);

	auto *start_hi_u64 = impl.allocate(spv::OpUConvert, u64_type);
	start_hi_u64->add_id(slice_start_hi);
	impl.add(start_hi_u64);

	auto *start_hi_shifted = impl.allocate(spv::OpShiftLeftLogical, u64_type);
	start_hi_shifted->add_id(start_hi_u64->id);
	start_hi_shifted->add_id(builder.makeUint64Constant(32));
	impl.add(start_hi_shifted);

	auto *slice_start_loaded = impl.allocate(spv::OpBitwiseOr, u64_type);
	slice_start_loaded->add_id(start_lo_u64->id);
	slice_start_loaded->add_id(start_hi_shifted->id);
	impl.add(slice_start_loaded);

	slice_load->ir.terminator.type = Terminator::Type::Branch;
	slice_load->ir.terminator.direct_block = slice_merge;
	slice_load->add_branch(slice_merge);

	impl.current_block = &slice_merge->ir.operations;
	PHI slice_start_phi;
	slice_start_phi.id = builder.getUniqueId();
	slice_start_phi.type_id = u64_type;
	slice_start_phi.incoming.push_back({ grid_nonempty, builder.makeUint64Constant(0) });
	slice_start_phi.incoming.push_back({ slice_load, slice_start_loaded->id });
	spv::Id slice_start_id = slice_start_phi.id;
	slice_merge->ir.phi.push_back(std::move(slice_start_phi));

	PHI slice_count_phi;
	slice_count_phi.id = builder.getUniqueId();
	slice_count_phi.type_id = u32_type;
	slice_count_phi.incoming.push_back({ grid_nonempty, builder.makeUintConstant(0) });
	slice_count_phi.incoming.push_back({ slice_load, slice_count_loaded });
	spv::Id slice_count_id = slice_count_phi.id;
	slice_merge->ir.phi.push_back(std::move(slice_count_phi));

	auto *gx_u64 = impl.allocate(spv::OpUConvert, u64_type);
	gx_u64->add_id(target_dispatch_grid[0]);
	impl.add(gx_u64);

	auto *gy_u64 = impl.allocate(spv::OpUConvert, u64_type);
	gy_u64->add_id(target_dispatch_grid[1]);
	impl.add(gy_u64);

	auto *gz_u64 = impl.allocate(spv::OpUConvert, u64_type);
	gz_u64->add_id(target_dispatch_grid[2]);
	impl.add(gz_u64);

	auto *gxy_u64 = impl.allocate(spv::OpIMul, u64_type);
	gxy_u64->add_id(gx_u64->id);
	gxy_u64->add_id(gy_u64->id);
	impl.add(gxy_u64);

	auto *total_u64 = impl.allocate(spv::OpIMul, u64_type);
	total_u64->add_id(gxy_u64->id);
	total_u64->add_id(gz_u64->id);
	impl.add(total_u64);

	auto *use_slice = impl.allocate(spv::OpINotEqual, bool_type);
	use_slice->add_id(slice_count_id);
	use_slice->add_id(builder.makeUintConstant(0));
	impl.add(use_slice);

	auto *eff_start = impl.allocate(spv::OpSelect, u64_type);
	eff_start->add_id(use_slice->id);
	eff_start->add_id(slice_start_id);
	eff_start->add_id(builder.makeUint64Constant(0));
	impl.add(eff_start);

	auto *has_rem = impl.allocate(spv::OpUGreaterThan, bool_type);
	has_rem->add_id(total_u64->id);
	has_rem->add_id(eff_start->id);
	impl.add(has_rem);

	auto *raw_rem = impl.allocate(spv::OpISub, u64_type);
	raw_rem->add_id(total_u64->id);
	raw_rem->add_id(eff_start->id);
	impl.add(raw_rem);

	auto *rem = impl.allocate(spv::OpSelect, u64_type);
	rem->add_id(has_rem->id);
	rem->add_id(raw_rem->id);
	rem->add_id(builder.makeUint64Constant(0));
	impl.add(rem);

	auto *slice_count_u64 = impl.allocate(spv::OpUConvert, u64_type);
	slice_count_u64->add_id(slice_count_id);
	impl.add(slice_count_u64);

	auto *rem_lt_count = impl.allocate(spv::OpULessThan, bool_type);
	rem_lt_count->add_id(rem->id);
	rem_lt_count->add_id(slice_count_u64->id);
	impl.add(rem_lt_count);

	auto *sliced_lim = impl.allocate(spv::OpSelect, u64_type);
	sliced_lim->add_id(rem_lt_count->id);
	sliced_lim->add_id(rem->id);
	sliced_lim->add_id(slice_count_u64->id);
	impl.add(sliced_lim);

	auto *lim_u64 = impl.allocate(spv::OpSelect, u64_type);
	lim_u64->add_id(use_slice->id);
	lim_u64->add_id(sliced_lim->id);
	lim_u64->add_id(total_u64->id);
	impl.add(lim_u64);

	slice_merge->ir.terminator.type = Terminator::Type::Branch;
	slice_merge->ir.terminator.direct_block = loop_header;
	slice_merge->add_branch(loop_header);

	// Loop over [0, lim_u64) in 64-bit arithmetic and decode g = eff_start + local_wg.
	spv::Id local_wg_id = builder.getUniqueId();
	builder.addName(local_wg_id, "amplification_index");

	auto *dispatch_increment = impl.allocate(spv::OpIAdd, u64_type);
	dispatch_increment->add_id(local_wg_id);
	dispatch_increment->add_id(num_workgroups_z_u64->id);
	impl.current_block = &loop_continue->ir.operations;
	impl.add(dispatch_increment);

	loop_continue->ir.terminator.type = Terminator::Type::Branch;
	loop_continue->ir.terminator.direct_block = loop_header;
	loop_continue->add_branch(loop_header);

	PHI phi;
	phi.id = local_wg_id;
	phi.type_id = u64_type;
	phi.incoming.push_back({ slice_merge, dispatch_z_u64->id });
	phi.incoming.push_back({ loop_continue, dispatch_increment->id });

	auto *loop_cond = impl.allocate(spv::OpULessThan, bool_type);
	loop_cond->add_id(phi.id);
	loop_cond->add_id(lim_u64->id);
	impl.current_block = &loop_header->ir.operations;
	impl.add(loop_cond);

	loop_header->ir.terminator.type = Terminator::Type::Condition;
	loop_header->ir.terminator.true_block = loop_body;
	loop_header->ir.terminator.false_block = loop_merge;
	loop_header->ir.terminator.conditional_id = loop_cond->id;
	loop_header->add_branch(loop_body);
	loop_header->add_branch(loop_merge);
	loop_header->ir.phi.push_back(std::move(phi));

	impl.current_block = &loop_body->ir.operations;

	auto *global_wg = impl.allocate(spv::OpIAdd, u64_type);
	global_wg->add_id(eff_start->id);
	global_wg->add_id(local_wg_id);
	impl.add(global_wg);

	auto *wg_x_u64 = impl.allocate(spv::OpUMod, u64_type);
	wg_x_u64->add_id(global_wg->id);
	wg_x_u64->add_id(gx_u64->id);
	impl.add(wg_x_u64);

	auto *wg_yz_u64 = impl.allocate(spv::OpUDiv, u64_type);
	wg_yz_u64->add_id(global_wg->id);
	wg_yz_u64->add_id(gx_u64->id);
	impl.add(wg_yz_u64);

	auto *wg_y_u64 = impl.allocate(spv::OpUMod, u64_type);
	wg_y_u64->add_id(wg_yz_u64->id);
	wg_y_u64->add_id(gy_u64->id);
	impl.add(wg_y_u64);

	auto *wg_z_u64 = impl.allocate(spv::OpUDiv, u64_type);
	wg_z_u64->add_id(wg_yz_u64->id);
	wg_z_u64->add_id(gy_u64->id);
	impl.add(wg_z_u64);

	auto *wg_x = impl.allocate(spv::OpUConvert, u32_type);
	wg_x->add_id(wg_x_u64->id);
	impl.add(wg_x);

	auto *wg_y = impl.allocate(spv::OpUConvert, u32_type);
	wg_y->add_id(wg_y_u64->id);
	impl.add(wg_y);

	auto *wg_z = impl.allocate(spv::OpUConvert, u32_type);
	wg_z->add_id(wg_z_u64->id);
	impl.add(wg_z);

	spv::Id workgroup_elems[3] = { wg_x->id, wg_y->id, wg_z->id };
	spv::Id workgroup_id = impl.build_vector(u32_type, workgroup_elems, 3);

	auto *store_op = impl.allocate(spv::OpStore);
	store_op->add_id(impl.spirv_module.get_builtin_shader_input(spv::BuiltInWorkgroupId));
	store_op->add_id(workgroup_id);
	impl.add(store_op);

	auto *load_local_id = impl.allocate(spv::OpLoad, uvec3_type);
	load_local_id->add_id(impl.spirv_module.get_builtin_shader_input(spv::BuiltInLocalInvocationId));
	impl.add(load_local_id);

	auto *mul_op = impl.allocate(spv::OpIMul, uvec3_type);
	mul_op->add_id(impl.node_input.thread_group_size_id);
	mul_op->add_id(workgroup_id);
	impl.add(mul_op);

	auto *add_op = impl.allocate(spv::OpIAdd, uvec3_type);
	add_op->add_id(mul_op->id);
	add_op->add_id(load_local_id->id);
	impl.add(add_op);

	store_op = impl.allocate(spv::OpStore);
	store_op->add_id(impl.spirv_module.get_builtin_shader_input(spv::BuiltInGlobalInvocationId));
	store_op->add_id(add_op->id);
	impl.add(store_op);

	auto *call_op = impl.allocate(spv::OpFunctionCall, impl.builder().makeVoidType());
	call_op->add_id(main_entry_id);
	impl.add(call_op);

	auto *barrier_op = impl.allocate(spv::OpControlBarrier);
	barrier_op->add_id(builder.makeUintConstant(spv::ScopeWorkgroup));
	barrier_op->add_id(builder.makeUintConstant(spv::ScopeWorkgroup));
	barrier_op->add_id(builder.getWorkgroupBarrierSemanticsId());
	impl.add(barrier_op);

	loop_body->ir.terminator.type = Terminator::Type::Branch;
	loop_body->ir.terminator.direct_block = loop_continue;
	loop_body->add_branch(loop_continue);

	loop_merge->ir.terminator.type = Terminator::Type::Branch;
	loop_merge->ir.terminator.direct_block = done_block;
	loop_merge->add_branch(done_block);

	return done_block;
}

static CFGNode *emit_workgraph_dispatcher_path_broadcast(
	Converter::Impl &impl, CFGNodePool &pool, CFGNode *path,
	spv::Id main_entry_id, spv::Id linear_node_index_id,
    bool broadcast_has_max_grid, bool is_entry_point)
{
	impl.current_block = &path->ir.operations;
	emit_payload_pointer_resolve(impl, linear_node_index_id, DXIL::NodeLaunchType::Broadcasting, is_entry_point);

	if (broadcast_has_max_grid)
	{
		return emit_workgraph_dispatcher_path_broadcast_amplified(
			impl, pool, path, main_entry_id, broadcast_has_max_grid);
	}
	else
	{
		auto *static_path = pool.create_node();
		auto *amplified_path = pool.create_node();
		auto *merge_block = pool.create_node();

		auto *static_end = emit_workgraph_dispatcher_path_broadcast_static_payload(
			impl, static_path, main_entry_id);

		auto *amplified_end = emit_workgraph_dispatcher_path_broadcast_amplified(
			impl, pool, amplified_path, main_entry_id, broadcast_has_max_grid);

		path->ir.terminator.type = Terminator::Type::Condition;
		path->ir.terminator.conditional_id = impl.node_input.is_static_broadcast_node_id;
		path->ir.terminator.true_block = static_path;
		path->ir.terminator.false_block = amplified_path;
		path->add_branch(static_path);
		path->add_branch(amplified_path);

		static_end->ir.terminator.type = Terminator::Type::Branch;
		static_end->ir.terminator.direct_block = merge_block;
		static_end->add_branch(merge_block);

		amplified_end->ir.terminator.type = Terminator::Type::Branch;
		amplified_end->ir.terminator.direct_block = merge_block;
		amplified_end->add_branch(merge_block);

		return merge_block;
	}
}

static CFGNode *emit_workgraph_dispatcher_path_thread(
    Converter::Impl &impl, CFGNodePool &pool, CFGNode *path,
    spv::Id main_entry_id, spv::Id linear_node_index_id, bool is_entry_point)
{
	auto &builder = impl.builder();
	spv::Id u32_type = builder.makeUintType(32);
	impl.current_block = &path->ir.operations;

	// Execution mask is just based on linear index < total threads.
	// Nice and easy.
	spv::Id end_ptr = emit_load_node_input_push_parameter(impl, NodeEndNodesBDA, impl.node_input.u32_ptr_type_id);
	spv::Id end_id = emit_load_node_input_push_pointer(impl, end_ptr, u32_type, sizeof(uint32_t));
	auto *compare_op = impl.allocate(spv::OpULessThan, builder.makeBoolType());
	compare_op->add_id(linear_node_index_id);
	compare_op->add_id(end_id);
	impl.add(compare_op);

	auto *call_block = pool.create_node();
	auto *merge_block = pool.create_node();

	path->ir.terminator.type = Terminator::Type::Condition;
	path->ir.terminator.conditional_id = compare_op->id;
	path->ir.terminator.true_block = call_block;
	path->ir.terminator.false_block = merge_block;
	path->add_branch(call_block);
	path->add_branch(merge_block);
	call_block->add_branch(merge_block);
	call_block->ir.terminator.type = Terminator::Type::Branch;
	call_block->ir.terminator.direct_block = merge_block;
	impl.current_block = &call_block->ir.operations;

	emit_payload_pointer_resolve(impl, linear_node_index_id, DXIL::NodeLaunchType::Thread, is_entry_point);
	auto *call_op = impl.allocate(spv::OpFunctionCall, impl.builder().makeVoidType());
	call_op->add_id(main_entry_id);
	impl.add(call_op);

	return merge_block;
}

static CFGNode *emit_workgraph_dispatcher_path_coalescing(
    Converter::Impl &impl, CFGNodePool &, CFGNode *path,
    spv::Id main_entry_id, spv::Id linear_node_index_id)
{
	impl.current_block = &path->ir.operations;
	emit_payload_pointer_resolve(impl, linear_node_index_id, DXIL::NodeLaunchType::Coalescing, true);
	auto *call_op = impl.allocate(spv::OpFunctionCall, impl.builder().makeVoidType());
	call_op->add_id(main_entry_id);
	impl.add(call_op);
	return path;
}

static CFGNode *emit_workgraph_dispatcher_path(
	Converter::Impl &impl, CFGNode *return_block,
	CFGNodePool &pool,
	DXIL::NodeLaunchType launch_type,
	bool broadcast_has_max_grid,
	spv::Id main_entry_id,
	spv::Id linear_node_index_id,
	bool is_entry_point)
{
	auto *path = pool.create_node();
	CFGNode *end_path;

	if (launch_type == DXIL::NodeLaunchType::Broadcasting)
	{
		end_path = emit_workgraph_dispatcher_path_broadcast(
			impl, pool, path, main_entry_id, linear_node_index_id,
			broadcast_has_max_grid, is_entry_point);
	}
	else if (launch_type == DXIL::NodeLaunchType::Thread)
	{
		end_path = emit_workgraph_dispatcher_path_thread(
			impl, pool, path, main_entry_id, linear_node_index_id,
			is_entry_point);
	}
	else
	{
		end_path = emit_workgraph_dispatcher_path_coalescing(
			impl, pool, path, main_entry_id, linear_node_index_id);
	}

	impl.current_block = &end_path->ir.operations;
	end_path->ir.terminator.type = Terminator::Type::Branch;
	end_path->ir.terminator.direct_block = return_block;
	end_path->add_branch(return_block);

	return path;
}

bool emit_workgraph_dispatcher(Converter::Impl &impl, CFGNodePool &pool, CFGNode *entry, spv::Id main_entry_id)
{
	auto &builder = impl.builder();

	spv::Id linear_node_index_id = emit_linear_node_index(impl);
	if (!linear_node_index_id)
		return false;

	if (impl.node_input.private_bda_var_id)
	{
		spv::Id u64_type = builder.makeUintType(64);
		spv::Id payload_base = emit_load_node_input_push_parameter(impl, NodePayloadBDA, u64_type);
		auto *store_op = impl.allocate(spv::OpStore);
		store_op->add_id(impl.node_input.private_bda_var_id);
		store_op->add_id(payload_base);
		impl.add(store_op);

		auto *is_entry_block = pool.create_node();
		auto *after_is_entry_block = pool.create_node();
		entry->ir.terminator.type = Terminator::Type::Condition;
		entry->ir.terminator.conditional_id = impl.node_input.is_entry_point_id;
		entry->ir.terminator.true_block = is_entry_block;
		entry->ir.terminator.false_block = after_is_entry_block;
		entry->add_branch(is_entry_block);
		entry->add_branch(after_is_entry_block);

		impl.current_block = &is_entry_block->ir.operations;
		{
			spv::Id u32_type = builder.makeUintType(32);
			spv::Id uvec2_type = builder.makeVectorType(u32_type, 2);
			spv::Id stride_base = emit_load_node_input_push_parameter(impl, NodePayloadStrideOrOffsetsBDA, uvec2_type);

			auto *stride_u64 = impl.allocate(spv::OpBitcast, u64_type);
			stride_u64->add_id(stride_base);
			impl.add(stride_u64);

			store_op = impl.allocate(spv::OpStore);
			store_op->add_id(impl.node_input.private_stride_var_id);
			store_op->add_id(stride_u64->id);
			impl.add(store_op);

			auto *masked_block = pool.create_node();
			impl.current_block = &masked_block->ir.operations;

			// Resolve Payload pointer
			{
				auto *cast_op = impl.allocate(spv::OpConvertUToPtr, impl.node_input.u64_ptr_type_id);
				cast_op->add_id(payload_base);
				impl.add(cast_op);

				auto *chain_op = impl.allocate(spv::OpAccessChain,
				                               builder.makePointer(spv::StorageClassPhysicalStorageBuffer,
				                                                   u64_type));
				chain_op->add_id(cast_op->id);
				chain_op->add_id(builder.makeUintConstant(0));
				impl.add(chain_op);

				auto *load_op = impl.allocate(spv::OpLoad, u64_type);
				load_op->add_id(chain_op->id);
				load_op->add_literal(spv::MemoryAccessAlignedMask);
				load_op->add_literal(sizeof(uint64_t));
				impl.add(load_op);

				store_op = impl.allocate(spv::OpStore);
				store_op->add_id(impl.node_input.private_bda_var_id);
				store_op->add_id(load_op->id);
				impl.add(store_op);
			}

			// Resolve 64-bit stride pointer (D3D12_NODE_GPU_INPUT.Records.StrideInBytes is UINT64)
			{
				auto *cast_op = impl.allocate(spv::OpConvertUToPtr, impl.node_input.u64_ptr_type_id);
				cast_op->add_id(stride_u64->id);
				impl.add(cast_op);

				auto *chain_op = impl.allocate(spv::OpAccessChain,
				                               builder.makePointer(spv::StorageClassPhysicalStorageBuffer,
				                                                   u64_type));
				chain_op->add_id(cast_op->id);
				chain_op->add_id(builder.makeUintConstant(0));
				impl.add(chain_op);

				auto *load_op = impl.allocate(spv::OpLoad, u64_type);
				load_op->add_id(chain_op->id);
				load_op->add_literal(spv::MemoryAccessAlignedMask);
				load_op->add_literal(sizeof(uint64_t));
				impl.add(load_op);

				store_op = impl.allocate(spv::OpStore);
				store_op->add_id(impl.node_input.private_stride_var_id);
				store_op->add_id(load_op->id);
				impl.add(store_op);
			}

			auto *merge = pool.create_node();

			is_entry_block->ir.terminator.type = Terminator::Type::Condition;
			is_entry_block->ir.terminator.conditional_id = impl.node_input.is_indirect_payload_stride_id;
			is_entry_block->ir.terminator.true_block = masked_block;
			is_entry_block->ir.terminator.false_block = merge;
			is_entry_block->add_branch(masked_block);
			is_entry_block->add_branch(merge);
			masked_block->add_branch(merge);
			masked_block->ir.terminator.type = Terminator::Type::Branch;
			masked_block->ir.terminator.direct_block = merge;

			merge->ir.terminator.type = Terminator::Type::Branch;
			merge->ir.terminator.direct_block = after_is_entry_block;
			merge->add_branch(after_is_entry_block);
		}

		entry = after_is_entry_block;
		impl.current_block = &entry->ir.operations;
	}

	auto *return_block = pool.create_node();
	return_block->ir.terminator.type = Terminator::Type::Return;

	const auto make_cond_branch = [](CFGNode *header, CFGNode *true_block, CFGNode *false_block, spv::Id cond_id) {
		header->ir.terminator.type = Terminator::Type::Condition;
		header->ir.terminator.conditional_id = cond_id;
		header->ir.terminator.true_block = true_block;
		header->ir.terminator.false_block = false_block;
		header->add_branch(true_block);
		header->add_branch(false_block);
	};

	switch (impl.node_input.launch_type)
	{
	case DXIL::NodeLaunchType::Broadcasting:
	{
		auto *masked_broadcast_path_entry = emit_workgraph_dispatcher_path(
		    impl, return_block, pool, DXIL::NodeLaunchType::Broadcasting,
		    true, main_entry_id, linear_node_index_id, true);
		auto *broadcast_path_entry = emit_workgraph_dispatcher_path(
		    impl, return_block, pool, DXIL::NodeLaunchType::Broadcasting,
		    false, main_entry_id, linear_node_index_id, true);

		auto *masked_broadcast_path_node = emit_workgraph_dispatcher_path(
		    impl, return_block, pool, DXIL::NodeLaunchType::Broadcasting,
		    true, main_entry_id, linear_node_index_id, false);
		auto *broadcast_path_node = emit_workgraph_dispatcher_path(
		    impl, return_block, pool, DXIL::NodeLaunchType::Broadcasting,
		    false, main_entry_id, linear_node_index_id, false);

		auto *is_masked = pool.create_node();
		auto *is_unmasked = pool.create_node();

		make_cond_branch(entry, is_masked, is_unmasked, impl.node_input.broadcast_has_max_grid_id);
		make_cond_branch(is_masked, masked_broadcast_path_entry, masked_broadcast_path_node, impl.node_input.is_entry_point_id);
		make_cond_branch(is_unmasked, broadcast_path_entry, broadcast_path_node, impl.node_input.is_entry_point_id);

		break;
	}

	case DXIL::NodeLaunchType::Thread:
	{
		auto *thread_path_entry = emit_workgraph_dispatcher_path(
		    impl, return_block, pool, DXIL::NodeLaunchType::Thread,
		    false, main_entry_id, linear_node_index_id, true);

		auto *thread_path_node = emit_workgraph_dispatcher_path(
		    impl, return_block, pool, DXIL::NodeLaunchType::Thread,
		    false, main_entry_id, linear_node_index_id, false);

		make_cond_branch(entry, thread_path_entry, thread_path_node, impl.node_input.is_entry_point_id);
		break;
	}

	case DXIL::NodeLaunchType::Coalescing:
	{
		auto *coalesce_path = emit_workgraph_dispatcher_path(
			impl, return_block, pool, DXIL::NodeLaunchType::Coalescing,
			false, main_entry_id, linear_node_index_id, true);
		entry->ir.terminator.type = Terminator::Type::Branch;
		entry->ir.terminator.direct_block = coalesce_path;
		entry->add_branch(coalesce_path);
		break;
	}

	default:
		break;
	}

	return true;
}
}
