/**************************************************************************/
/*  deko3d_common.h                                                       */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#pragma once

#include "servers/rendering/rendering_device_driver.h"

#include <deko3d.h>

// deko3d works with a flat, per-stage binding model: uniform/storage buffers are addressed by GPU
// address, while textures, images and samplers are indexed entries of descriptor sets kept in GPU
// memory. Godot's binding model is flattened onto it the same way in every stage:
//
//   slot  0..13   uniform buffers
//   slot  0..15   storage buffers
//   slot  0..31   textures (combined image + sampler)
//   slot  0.. 7   storage images
//
// The slot of a binding is decided at shader bake time (PLAN.md §3), so it is stable and known to the driver
// without further bookkeeping.

class Deko3DCommon {
public:
	static constexpr uint32_t MAX_UNIFORM_BUFFERS = 14;
	static constexpr uint32_t MAX_STORAGE_BUFFERS = 16;
	static constexpr uint32_t MAX_TEXTURES = 32;
	static constexpr uint32_t MAX_IMAGES = 8;

	// deko3d requires uniform buffers to be aligned this much; Godot respects it through API_TRAIT.
	static constexpr uint64_t UNIFORM_BUFFER_ALIGNMENT = 256;

	static constexpr uint32_t MAX_FRAMES = 4;

	static inline uint32_t align_up(uint32_t p_value, uint32_t p_alignment) {
		return (p_value + p_alignment - 1) & ~(p_alignment - 1);
	}

	static DkImageFormat image_format(RDD::DataFormat p_format);
	static bool format_can_render(DkImageFormat p_format);
	static bool format_can_load_store(DkImageFormat p_format);
	static bool format_can_use_2d_engine(DkImageFormat p_format);
	static bool is_depth_format(RDD::DataFormat p_format);
	static bool is_stencil_format(RDD::DataFormat p_format);

	// Bytes per pixel of a format, 0 when unknown.
	static uint32_t format_pixel_size(RDD::DataFormat p_format);

	static DkPrimitive primitive(RDD::RenderPrimitive p_primitive);
	static DkCompareOp compare_op(RDD::CompareOperator p_op);
	static DkStencilOp stencil_op(RDD::StencilOperation p_op);
	static DkBlendFactor blend_factor(RDD::BlendFactor p_factor);
	static DkBlendOp blend_op(RDD::BlendOperation p_op);
	static DkFilter filter(RDD::SamplerFilter p_filter);
	static DkMipFilter mip_filter(RDD::SamplerFilter p_filter);
	static DkWrapMode wrap_mode(RDD::SamplerRepeatMode p_mode);
	static DkFrontFace front_face(RDD::PolygonFrontFace p_face);
	static DkFace cull_mode(RDD::PolygonCullMode p_mode);
	static DkLogicOp logic_op(RDD::LogicOperation p_op);
};

using RDDCommon = Deko3DCommon;
