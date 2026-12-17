/* Copyright (c) 2026 the amdgpu-wddm fork of dxil-spirv
 * SPDX-License-Identifier: MIT
 *
 * The matrix type of shader model 6.10 Linear Algebra: what the translator reads out of a module and what it
 * refuses. The operations themselves are not translated yet, so a module that is right still ends on the
 * refusal of its opcode, and that refusal is the positive control of the type parse.
 *
 * Two rules, from DEFECTS.md BD-549, measured on retail WARP 1.0.23 with the debug layer on:
 * 1. The runtime refuses an illegal scope or use with no message at all. It removes the device. So the
 *    translator refuses such a type itself, and does not hand it on.
 * 2. !dx.targetTypes is the authoritative record of the five fields. The name of the struct is a second record
 *    of the same fields, and a module where the two disagree is refused and not guessed at.
 *
 * The fixtures are our own reconstruction, hand-written DXIL assembled with IDxcAssembler: no compiler on this
 * machine has a 6.10 profile (GATE-0B-LINALG-CONTRACT.md section 6). Each one is the control fixture with one
 * field changed, so a refusal names the field that was changed. Their shader model tag says 6.9 while
 * dx.version says 1.10, which is the path a 6.10 module takes.
 */
#define _CRT_SECURE_NO_WARNINGS
#include "dxil_spirv_c.h"
#include "sm610_linalg_fixture.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string>

static int g_checks;
static int g_fails;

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

struct CompileResult
{
	dxil_spv_result res = DXIL_SPV_ERROR_GENERIC;
	std::string errors;
};

static void capture_log_cb(void *userdata, dxil_spv_log_level level, const char *msg)
{
	if (level == DXIL_SPV_LOG_LEVEL_ERROR && userdata && msg)
		static_cast<std::string *>(userdata)->append(msg);
}

/* The same remappers as the baseline test of this directory. The fixtures hold a buffer binding, which the
 * converter resolves before it reaches the matrix operation, so without these every module would end on a
 * resource error and no check below would say anything about a matrix type. */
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

/* Converts one fixture. The two options are the only difference between the arms of a test, so that a change of
 * behaviour can come from nothing else. */
static CompileResult compile_fixture(const uint8_t *blob, size_t size, bool linear_algebra, bool bfloat16)
{
	CompileResult result;
	dxil_spv_set_thread_log_callback(capture_log_cb, &result.errors);

	dxil_spv_parsed_blob parsed = nullptr;
	if (dxil_spv_parse_dxil_blob(blob, size, &parsed) == DXIL_SPV_SUCCESS)
	{
		dxil_spv_converter converter = nullptr;
		if (dxil_spv_create_converter(parsed, &converter) == DXIL_SPV_SUCCESS)
		{
			dxil_spv_converter_set_srv_remapper(converter, remap_srv_cb, nullptr);
			dxil_spv_converter_set_uav_remapper(converter, remap_uav_cb, nullptr);

			if (linear_algebra)
			{
				dxil_spv_option_linear_algebra_support option = {
					{ DXIL_SPV_OPTION_LINEAR_ALGEBRA_SUPPORT }, DXIL_SPV_TRUE
				};
				dxil_spv_converter_add_option(converter, &option.base);
			}

			if (bfloat16)
			{
				dxil_spv_option_bfloat16_support option = {
					{ DXIL_SPV_OPTION_BFLOAT16_SUPPORT }, DXIL_SPV_TRUE
				};
				dxil_spv_converter_add_option(converter, &option.base);
			}

			result.res = dxil_spv_converter_run(converter);
			dxil_spv_converter_free(converter);
		}
		dxil_spv_parsed_blob_free(parsed);
	}

	dxil_spv_set_thread_log_callback(nullptr, nullptr);
	return result;
}

static bool says(const std::string &errors, const char *what)
{
	return errors.find(what) != std::string::npos;
}

/* Both options must be recognized by the library, which is what this answers and all it answers: from this
 * commit on it is true while no operation of the range is translated. The signal the engine needs for its tier
 * is a different one, and it belongs to the item that flips the translation input. */
static void test_options_are_reported()
{
	check("the linear algebra option is reported as supported",
	      dxil_spv_converter_supports_option(DXIL_SPV_OPTION_LINEAR_ALGEBRA_SUPPORT) == DXIL_SPV_TRUE);
	check("the bfloat16 option is reported as supported",
	      dxil_spv_converter_supports_option(DXIL_SPV_OPTION_BFLOAT16_SUPPORT) == DXIL_SPV_TRUE);
}

/* The control: the type is read, nothing is wrong with it, and the module ends on the opcode refusal. */
static void test_control_reaches_the_opcode()
{
	auto r = compile_fixture(linalg_legal_control_dxil, sizeof(linalg_legal_control_dxil), true, false);
	check("control: refused, because no operation is translated yet", r.res != DXIL_SPV_SUCCESS);
	check("control: the refusal is the opcode one", says(r.errors, "is not implemented yet"));
	check("control: no fault of the type itself",
	      !says(r.errors, "is not a scope") && !says(r.errors, "is not a use") &&
	      !says(r.errors, "no !dx.targetTypes tuple"));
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

/* Both values are legal on their own: what is wrong is that the two records disagree. */
static void test_name_tuple_mismatch()
{
	auto r = compile_fixture(linalg_name_tuple_mismatch_dxil, sizeof(linalg_name_tuple_mismatch_dxil), true, false);
	check("name and tuple disagree: refused", r.res != DXIL_SPV_SUCCESS);
	/* The whole of what the parse read, in one phrase: this is the one check that says the five fields are read
	 * and not only counted. The shape is 4 by 8, so a reader that swapped the rows and the columns fails here.
	 * The phrase is the one of the disagreement and not the one of a type that no tuple records at all, which
	 * would also hold the words "tuple records". */
	check("name and tuple disagree: the error gives the five fields the tuple records",
	      says(r.errors, "the tuple of that type records component 9, 4 by 8, use 2, scope 1"));
	check("name and tuple disagree: not refused as a type that no tuple records",
	      !says(r.errors, "no !dx.targetTypes tuple records it"));
	check("name and tuple disagree: refused before the opcode refusal",
	      !says(r.errors, "is not implemented yet"));
}

/* The name alone is not what the translator goes by. */
static void test_no_target_type()
{
	auto r = compile_fixture(linalg_no_target_type_dxil, sizeof(linalg_no_target_type_dxil), true, false);
	check("no tuple: refused", r.res != DXIL_SPV_SUCCESS);
	check("no tuple: the error says that no tuple records the type",
	      says(r.errors, "no !dx.targetTypes tuple records it"));
	check("no tuple: refused before the opcode refusal", !says(r.errors, "is not implemented yet"));
}

/* The BFLOAT16 component needs the second option. With it off the type is refused, with it on the module reaches
 * the opcode refusal like the control. */
static void test_bfloat16_option()
{
	auto off = compile_fixture(linalg_bfloat16_dxil, sizeof(linalg_bfloat16_dxil), true, false);
	check("bfloat16 off: refused", off.res != DXIL_SPV_SUCCESS);
	check("bfloat16 off: the error names the component and the option",
	      says(off.errors, "is BFLOAT16, and bfloat16 support is off"));

	auto on = compile_fixture(linalg_bfloat16_dxil, sizeof(linalg_bfloat16_dxil), true, true);
	check("bfloat16 on: the type is accepted and the module ends on the opcode refusal",
	      on.res != DXIL_SPV_SUCCESS && says(on.errors, "is not implemented yet"));
	check("bfloat16 on: no fault of the component", !says(on.errors, "bfloat16 support is off"));
}

/* With Linear Algebra off nothing of the above runs: the range is refused as it was before this work, and an
 * illegal type is not read at all. */
static void test_option_off_keeps_the_old_refusal()
{
	auto r = compile_fixture(linalg_illegal_scope_dxil, sizeof(linalg_illegal_scope_dxil), false, false);
	check("option off: refused", r.res != DXIL_SPV_SUCCESS);
	check("option off: the refusal is the opcode one", says(r.errors, "is not implemented yet"));
	check("option off: the type is not read", !says(r.errors, "is not a scope"));
}

int main()
{
	dxil_spv_begin_thread_allocator_context();

	test_options_are_reported();
	test_control_reaches_the_opcode();
	test_illegal_scope();
	test_illegal_use();
	test_name_tuple_mismatch();
	test_no_target_type();
	test_bfloat16_option();
	test_option_off_keeps_the_old_refusal();

	dxil_spv_end_thread_allocator_context();

	printf("Total checks: %d, failures: %d\n", g_checks, g_fails);
	return g_fails == 0 ? 0 : 1;
}
