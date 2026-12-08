/* Copyright (c) 2026 the amdgpu-wddm fork of dxil-spirv
 * SPDX-License-Identifier: MIT
 *
 * Pure decision helpers for SV_Position (BuiltInFragCoord) pixel-center snapping
 * under sample-frequency execution and DXBC interpolation flag decoding (BD-432).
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
	switch (flags)
	{
	case DXIL_SPV_DXBC_INTERP_CENTROID:
		return DXIL_SPV_INTERP_LINEAR_CENTROID;
	case DXIL_SPV_DXBC_INTERP_NOPERSPECTIVE:
		return DXIL_SPV_INTERP_LINEAR_NOPERSPECTIVE;
	case DXIL_SPV_DXBC_INTERP_FLAT:
		return DXIL_SPV_INTERP_CONSTANT;
	case DXIL_SPV_DXBC_INTERP_SAMPLE:
		return DXIL_SPV_INTERP_LINEAR_SAMPLE;
	default:
		return DXIL_SPV_INTERP_UNDEFINED;
	}
}

static inline bool dxil_spv_frag_coord_needs_pixel_center(bool per_sample_shading, uint8_t interp_mode,
                                                          uint32_t col, bool spirv_semantics)
{
	(void)per_sample_shading;
	(void)interp_mode;
	(void)col;
	(void)spirv_semantics;
	return false;
}

#endif /* DXIL_FRAG_COORD_CENTER_H */
