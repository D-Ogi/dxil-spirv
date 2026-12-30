/* Copyright (c) 2026 D-Ogi */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Host verification that dxil_spv_parsed_blob_get_entry_point_node_input()
 * reports node_input_is_rw for read-only, empty, plain RW (broadcast, thread,
 * coalescing), and [NodeTrackRWInputSharing] work graph node inputs without
 * changing the C ABI size or field offsets of dxil_spv_node_input_data.
 */
#ifndef DXIL_SPV_ENABLE_EXPERIMENTAL_WORKGRAPHS
#define DXIL_SPV_ENABLE_EXPERIMENTAL_WORKGRAPHS
#endif
#include "dxil_spirv_c.h"
#include "wg_rw_input_fixture.h"

#include <cstddef>
#include <cstdio>
#include <cstring>

namespace {

#if INTPTR_MAX == INT64_MAX
static_assert(sizeof(dxil_spv_node_input_data) == 120,
              "dxil_spv_node_input_data x64 size must remain 120 bytes");
static_assert(offsetof(dxil_spv_node_input_data, is_program_entry) == 114,
              "is_program_entry x64 offset must remain 114");
static_assert(offsetof(dxil_spv_node_input_data, node_input_is_rw) == 115,
              "node_input_is_rw x64 must occupy the 1-byte padding hole at 115");
static_assert(offsetof(dxil_spv_node_input_data, record_size) == 116,
              "record_size x64 offset must remain 116");
#else
static_assert(sizeof(dxil_spv_node_input_data) == 108,
              "dxil_spv_node_input_data x86 size must remain 108 bytes");
static_assert(offsetof(dxil_spv_node_input_data, is_program_entry) == 102,
              "is_program_entry x86 offset must remain 102");
static_assert(offsetof(dxil_spv_node_input_data, node_input_is_rw) == 103,
              "node_input_is_rw x86 must occupy the 1-byte padding hole at 103");
static_assert(offsetof(dxil_spv_node_input_data, record_size) == 104,
              "record_size x86 offset must remain 104");
#endif

struct ExpectedNodeInput
{
	const char *name;
	dxil_spv_bool is_rw;
	dxil_spv_bool track_rw_sharing;
	unsigned record_size;
	unsigned payload_stride;
};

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

} // namespace

int main()
{
	static const ExpectedNodeInput kExpected[] = {
		{ "RoBroadcast", DXIL_SPV_FALSE, DXIL_SPV_FALSE, 8u, 8u },
		{ "RoBroadcastReader", DXIL_SPV_FALSE, DXIL_SPV_FALSE, 8u, 8u },
		{ "EmptyReader", DXIL_SPV_FALSE, DXIL_SPV_FALSE, 0u, 0u },
		{ "RoThread", DXIL_SPV_FALSE, DXIL_SPV_FALSE, 8u, 8u },
		{ "RoCoalescing", DXIL_SPV_FALSE, DXIL_SPV_FALSE, 8u, 8u },
		{ "PlainRwBroadcast", DXIL_SPV_TRUE, DXIL_SPV_FALSE, 8u, 8u },
		{ "SharePlainRwOwner", DXIL_SPV_FALSE, DXIL_SPV_FALSE, 8u, 8u },
		{ "SharePlainRwReader", DXIL_SPV_TRUE, DXIL_SPV_FALSE, 8u, 8u },
		{ "PlainRwThread", DXIL_SPV_TRUE, DXIL_SPV_FALSE, 8u, 8u },
		{ "SharePlainRwThread", DXIL_SPV_FALSE, DXIL_SPV_FALSE, 8u, 8u },
		{ "PlainRwCoalescing", DXIL_SPV_TRUE, DXIL_SPV_FALSE, 8u, 8u },
		{ "SharePlainRwCoalescing", DXIL_SPV_FALSE, DXIL_SPV_FALSE, 8u, 8u },
		{ "TrackedRwBroadcast", DXIL_SPV_TRUE, DXIL_SPV_TRUE, 8u, 12u },
		{ "ShareTrackedRwOwner", DXIL_SPV_FALSE, DXIL_SPV_FALSE, 8u, 8u },
	};

	dxil_spv_begin_thread_allocator_context();
	dxil_spv_parsed_blob blob = nullptr;
	check("parse DXIL library",
	      dxil_spv_parse_dxil_blob(kWgRwInputDxil, sizeof(kWgRwInputDxil), &blob) == DXIL_SPV_SUCCESS &&
	      blob != nullptr);

	if (blob)
	{
		unsigned num_eps = 0;
		check("get_num_entry_points",
		      dxil_spv_parsed_blob_get_num_entry_points(blob, &num_eps) == DXIL_SPV_SUCCESS);
		check("entry point count == 14", num_eps == sizeof(kExpected) / sizeof(kExpected[0]));

		for (size_t i = 0; i < sizeof(kExpected) / sizeof(kExpected[0]); ++i)
		{
			const auto &exp = kExpected[i];
			bool found = false;
			for (unsigned ep = 0; ep < num_eps; ++ep)
			{
				const char *ep_name = nullptr;
				if (dxil_spv_parsed_blob_get_entry_point_name(blob, ep, &ep_name) != DXIL_SPV_SUCCESS || !ep_name)
					continue;
				if (std::strcmp(ep_name, exp.name) != 0)
					continue;

				found = true;
				dxil_spv_node_input_data data;
				std::memset(&data, 0xCC, sizeof(data));
				check(exp.name,
				      dxil_spv_parsed_blob_get_entry_point_node_input(blob, ep, &data) == DXIL_SPV_SUCCESS);
				if (data.node_input_is_rw != exp.is_rw ||
				    data.node_track_rw_input_sharing != exp.track_rw_sharing ||
				    data.record_size != exp.record_size ||
				    data.payload_stride != exp.payload_stride)
				{
					std::fprintf(stderr,
					             "FAIL %s: got (is_rw=%u track=%u rec=%u stride=%u) "
					             "want (is_rw=%u track=%u rec=%u stride=%u)\n",
					             exp.name,
					             unsigned(data.node_input_is_rw),
					             unsigned(data.node_track_rw_input_sharing),
					             data.record_size,
					             data.payload_stride,
					             unsigned(exp.is_rw),
					             unsigned(exp.track_rw_sharing),
					             exp.record_size,
					             exp.payload_stride);
					++g_failures;
				}
				++g_checks;
				break;
			}
			check(exp.name, found);
		}
		dxil_spv_parsed_blob_free(blob);
	}

	dxil_spv_end_thread_allocator_context();
	std::printf("wg_rw_input_test: %d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
