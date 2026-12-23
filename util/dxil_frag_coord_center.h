/* Copyright (c) 2026 the amdgpu-wddm fork of dxil-spirv
/* Copyright (c) 2026 D-Ogi */
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * Pure decision helpers for SV_Position (BuiltInFragCoord) pixel-center snapping
 * under sample-frequency execution and DXBC interpolation flag decoding (BD-432).
 *
 * Contract:
 * - D3D11.3 functional specification 16.3: SV_Position with LINEAR_NOPERSPECTIVE
 *   (default) yields the pixel center (floor(x) + 0.5, floor(y) + 0.5) even when
 *   the pixel shader runs at sample frequency (e.g. via SV_SampleIndex or another
 *   sample-interpolated input). Only LINEAR_NOPERSPECTIVE_SAMPLE yields the sample
 *   location.
 * - Vulkan specification (interfaces, FragCoord): whenever sample shading is enabled,
 *   BuiltInFragCoord.xy reflects the sample location, even without DecorationSample.
 * - VRS and sample shading are mutually exclusive in D3D12 and Vulkan, so when
 *   per_sample_shading is true every fragment is 1x1 pixel and floor(FragCoord.xy) + 0.5
 *   gives the exact pixel center. Pixel-frequency shaders are untouched.
 * - In bc/module_dxbc_ir.cpp, dxbc-spirv passes ir::InterpolationModes as a bitmask
 *   (eFlat=1, eCentroid=2, eSample=4, eNoPerspective=8). Combined flags such as
 *   (eNoPerspective | eSample) must decode to LinearNoperspectiveSample instead of
 *   falling through to Undefined.
 */
#ifndef DXIL_FRAG_COORD_CENTER_H
#define DXIL_FRAG_COORD_CENTER_H

#include <stdbool.h>
#include <stdint.h>

enum dxil_spv_interp_mode_value
{
	DXIL_SPV_INTERP_UNDEFINED = 0,
	DXIL_SPV_INTERP_CONSTANT = 1,
	DXIL_SPV_INTERP_LINEAR = 2,
	DXIL_SPV_INTERP_LINEAR_CENTROID = 3,
	DXIL_SPV_INTERP_LINEAR_NOPERSPECTIVE = 4,
	DXIL_SPV_INTERP_LINEAR_NOPERSPECTIVE_CENTROID = 5,
	DXIL_SPV_INTERP_LINEAR_SAMPLE = 6,
	DXIL_SPV_INTERP_LINEAR_NOPERSPECTIVE_SAMPLE = 7,
	DXIL_SPV_INTERP_INVALID = 8
};

enum dxil_spv_dxbc_interp_flag
{
	DXIL_SPV_DXBC_INTERP_FLAT = 1u << 0,
	DXIL_SPV_DXBC_INTERP_CENTROID = 1u << 1,
	DXIL_SPV_DXBC_INTERP_SAMPLE = 1u << 2,
	DXIL_SPV_DXBC_INTERP_NOPERSPECTIVE = 1u << 3
};

static inline uint8_t dxil_spv_convert_dxbc_interp_flags(uint32_t flags)
{
	if (flags & DXIL_SPV_DXBC_INTERP_FLAT)
		return DXIL_SPV_INTERP_CONSTANT;
	if (flags & DXIL_SPV_DXBC_INTERP_NOPERSPECTIVE)
	{
		if (flags & DXIL_SPV_DXBC_INTERP_SAMPLE)
			return DXIL_SPV_INTERP_LINEAR_NOPERSPECTIVE_SAMPLE;
		if (flags & DXIL_SPV_DXBC_INTERP_CENTROID)
			return DXIL_SPV_INTERP_LINEAR_NOPERSPECTIVE_CENTROID;
		return DXIL_SPV_INTERP_LINEAR_NOPERSPECTIVE;
	}
	if (flags & DXIL_SPV_DXBC_INTERP_SAMPLE)
		return DXIL_SPV_INTERP_LINEAR_SAMPLE;
	if (flags & DXIL_SPV_DXBC_INTERP_CENTROID)
		return DXIL_SPV_INTERP_LINEAR_CENTROID;
	return DXIL_SPV_INTERP_UNDEFINED;
}

static inline bool dxil_spv_frag_coord_needs_pixel_center(bool per_sample_shading, uint8_t interp_mode,
                                                          uint32_t col)
{
	if (!per_sample_shading || col >= 2)
		return false;

	switch (interp_mode)
	{
	case DXIL_SPV_INTERP_UNDEFINED:
	case DXIL_SPV_INTERP_LINEAR:
	case DXIL_SPV_INTERP_LINEAR_NOPERSPECTIVE:
		return true;

	case DXIL_SPV_INTERP_LINEAR_CENTROID:
	case DXIL_SPV_INTERP_LINEAR_NOPERSPECTIVE_CENTROID:
	case DXIL_SPV_INTERP_LINEAR_SAMPLE:
	case DXIL_SPV_INTERP_LINEAR_NOPERSPECTIVE_SAMPLE:
	case DXIL_SPV_INTERP_CONSTANT:
	case DXIL_SPV_INTERP_INVALID:
	default:
		return false;
	}
}

#endif /* DXIL_FRAG_COORD_CENTER_H */
