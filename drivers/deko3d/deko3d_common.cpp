/**************************************************************************/
/*  deko3d_common.cpp                                                     */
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

#include "deko3d_common.h"

DkImageFormat Deko3DCommon::image_format(RDD::DataFormat p_format) {
	switch (p_format) {
		case RDD::DATA_FORMAT_R4G4_UNORM_PACK8:
			return DkImageFormat_RGBA4_Unorm;
		case RDD::DATA_FORMAT_R5G6B5_UNORM_PACK16:
			return DkImageFormat_RGB565_Unorm;
		case RDD::DATA_FORMAT_B5G6R5_UNORM_PACK16:
			return DkImageFormat_BGR565_Unorm;
		case RDD::DATA_FORMAT_R5G5B5A1_UNORM_PACK16:
			return DkImageFormat_RGB5A1_Unorm;
		case RDD::DATA_FORMAT_A1R5G5B5_UNORM_PACK16:
			return DkImageFormat_A5BGR5_Unorm;
		case RDD::DATA_FORMAT_R8_UNORM:
			return DkImageFormat_R8_Unorm;
		case RDD::DATA_FORMAT_R8_SNORM:
			return DkImageFormat_R8_Snorm;
		case RDD::DATA_FORMAT_R8_UINT:
			return DkImageFormat_R8_Uint;
		case RDD::DATA_FORMAT_R8_SINT:
			return DkImageFormat_R8_Sint;
		case RDD::DATA_FORMAT_R8G8_UNORM:
			return DkImageFormat_RG8_Unorm;
		case RDD::DATA_FORMAT_R8G8_SNORM:
			return DkImageFormat_RG8_Snorm;
		case RDD::DATA_FORMAT_R8G8_UINT:
			return DkImageFormat_RG8_Uint;
		case RDD::DATA_FORMAT_R8G8_SINT:
			return DkImageFormat_RG8_Sint;
		case RDD::DATA_FORMAT_R8G8B8A8_UNORM:
			return DkImageFormat_RGBA8_Unorm;
		case RDD::DATA_FORMAT_R8G8B8A8_SNORM:
			return DkImageFormat_RGBA8_Snorm;
		case RDD::DATA_FORMAT_R8G8B8A8_UINT:
			return DkImageFormat_RGBA8_Uint;
		case RDD::DATA_FORMAT_R8G8B8A8_SINT:
			return DkImageFormat_RGBA8_Sint;
		case RDD::DATA_FORMAT_R8G8B8A8_SRGB:
			return DkImageFormat_RGBA8_Unorm_sRGB;
		case RDD::DATA_FORMAT_B8G8R8A8_UNORM:
			return DkImageFormat_BGRA8_Unorm;
		case RDD::DATA_FORMAT_B8G8R8A8_SRGB:
			return DkImageFormat_BGRA8_Unorm_sRGB;
		case RDD::DATA_FORMAT_A2B10G10R10_UNORM_PACK32:
			return DkImageFormat_RGB10A2_Unorm;
		case RDD::DATA_FORMAT_A2B10G10R10_UINT_PACK32:
			return DkImageFormat_RGB10A2_Uint;
		case RDD::DATA_FORMAT_R16_UNORM:
			return DkImageFormat_R16_Unorm;
		case RDD::DATA_FORMAT_R16_UINT:
			return DkImageFormat_R8_Uint;
		case RDD::DATA_FORMAT_R16_SINT:
			return DkImageFormat_R8_Sint;
		case RDD::DATA_FORMAT_R16_SFLOAT:
			return DkImageFormat_R32_Float;
		case RDD::DATA_FORMAT_R16G16_UNORM:
			return DkImageFormat_RG8_Unorm;
		case RDD::DATA_FORMAT_R16G16_UINT:
			return DkImageFormat_RG8_Uint;
		case RDD::DATA_FORMAT_R16G16_SINT:
			return DkImageFormat_RG8_Sint;
		case RDD::DATA_FORMAT_R16G16_SFLOAT:
			return DkImageFormat_RG32_Float;
		case RDD::DATA_FORMAT_R16G16B16A16_UNORM:
			return DkImageFormat_RGBA16_Unorm;
		case RDD::DATA_FORMAT_R16G16B16A16_UINT:
			return DkImageFormat_RGBA16_Uint;
		case RDD::DATA_FORMAT_R16G16B16A16_SINT:
			return DkImageFormat_RGBA16_Sint;
		case RDD::DATA_FORMAT_R16G16B16A16_SFLOAT:
			return DkImageFormat_RGBA16_Float;
		case RDD::DATA_FORMAT_R32_UINT:
			return DkImageFormat_R8_Uint;
		case RDD::DATA_FORMAT_R32_SINT:
			return DkImageFormat_R8_Sint;
		case RDD::DATA_FORMAT_R32_SFLOAT:
			return DkImageFormat_R32_Float;
		case RDD::DATA_FORMAT_R32G32_UINT:
			return DkImageFormat_RG8_Uint;
		case RDD::DATA_FORMAT_R32G32_SINT:
			return DkImageFormat_RG8_Sint;
		case RDD::DATA_FORMAT_R32G32_SFLOAT:
			return DkImageFormat_RG32_Float;
		case RDD::DATA_FORMAT_R32G32B32_UINT:
			return DkImageFormat_RGB32_Uint;
		case RDD::DATA_FORMAT_R32G32B32_SINT:
			return DkImageFormat_RGB32_Sint;
		case RDD::DATA_FORMAT_R32G32B32_SFLOAT:
			return DkImageFormat_RGB32_Float;
		case RDD::DATA_FORMAT_R32G32B32A32_UINT:
			return DkImageFormat_RGBA32_Uint;
		case RDD::DATA_FORMAT_R32G32B32A32_SINT:
			return DkImageFormat_RGBA32_Sint;
		case RDD::DATA_FORMAT_R32G32B32A32_SFLOAT:
			return DkImageFormat_RGBA32_Float;
		case RDD::DATA_FORMAT_D16_UNORM:
			return DkImageFormat_Z16;
		case RDD::DATA_FORMAT_X8_D24_UNORM_PACK32:
			return DkImageFormat_Z24S8;
		case RDD::DATA_FORMAT_D32_SFLOAT:
			return DkImageFormat_ZF32;
		case RDD::DATA_FORMAT_S8_UINT:
			return DkImageFormat_S8;
		case RDD::DATA_FORMAT_D24_UNORM_S8_UINT:
			return DkImageFormat_Z24S8;
		case RDD::DATA_FORMAT_D32_SFLOAT_S8_UINT:
			return DkImageFormat_ZF32_X24S8;
		case RDD::DATA_FORMAT_BC1_RGB_UNORM_BLOCK:
			return DkImageFormat_RGB_BC1;
		case RDD::DATA_FORMAT_BC1_RGB_SRGB_BLOCK:
			return DkImageFormat_RGB_BC1_sRGB;
		case RDD::DATA_FORMAT_BC1_RGBA_UNORM_BLOCK:
			return DkImageFormat_RGBA_BC1;
		case RDD::DATA_FORMAT_BC1_RGBA_SRGB_BLOCK:
			return DkImageFormat_RGBA_BC1_sRGB;
		case RDD::DATA_FORMAT_BC2_UNORM_BLOCK:
			return DkImageFormat_RGBA_BC2;
		case RDD::DATA_FORMAT_BC2_SRGB_BLOCK:
			return DkImageFormat_RGBA_BC2_sRGB;
		case RDD::DATA_FORMAT_BC3_UNORM_BLOCK:
			return DkImageFormat_RGBA_BC3;
		case RDD::DATA_FORMAT_BC3_SRGB_BLOCK:
			return DkImageFormat_RGBA_BC3_sRGB;
		case RDD::DATA_FORMAT_BC4_UNORM_BLOCK:
			return DkImageFormat_R_BC4_Unorm;
		case RDD::DATA_FORMAT_BC4_SNORM_BLOCK:
			return DkImageFormat_R_BC4_Snorm;
		case RDD::DATA_FORMAT_BC5_UNORM_BLOCK:
			return DkImageFormat_RG_BC5_Unorm;
		case RDD::DATA_FORMAT_BC5_SNORM_BLOCK:
			return DkImageFormat_RG_BC5_Snorm;
		case RDD::DATA_FORMAT_BC6H_UFLOAT_BLOCK:
			return DkImageFormat_RGBA_BC6H_UF16_Float;
		case RDD::DATA_FORMAT_BC6H_SFLOAT_BLOCK:
			return DkImageFormat_RGBA_BC6H_SF16_Float;
		case RDD::DATA_FORMAT_BC7_UNORM_BLOCK:
			return DkImageFormat_RGBA_BC7_Unorm;
		case RDD::DATA_FORMAT_BC7_SRGB_BLOCK:
			return DkImageFormat_RGBA_BC7_Unorm_sRGB;
		case RDD::DATA_FORMAT_ETC2_R8G8B8_UNORM_BLOCK:
			return DkImageFormat_RGB_ETC2;
		case RDD::DATA_FORMAT_ETC2_R8G8B8_SRGB_BLOCK:
			return DkImageFormat_RGB_ETC2_sRGB;
		case RDD::DATA_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK:
			return DkImageFormat_RGBA_ETC2;
		case RDD::DATA_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK:
			return DkImageFormat_RGBA_ETC2_sRGB;
		case RDD::DATA_FORMAT_EAC_R11_UNORM_BLOCK:
			return DkImageFormat_R_ETC2_Unorm;
		case RDD::DATA_FORMAT_EAC_R11_SNORM_BLOCK:
			return DkImageFormat_R_ETC2_Snorm;
		case RDD::DATA_FORMAT_EAC_R11G11_UNORM_BLOCK:
			return DkImageFormat_RG_ETC2_Unorm;
		case RDD::DATA_FORMAT_EAC_R11G11_SNORM_BLOCK:
			return DkImageFormat_RG_ETC2_Snorm;
		case RDD::DATA_FORMAT_ASTC_4x4_UNORM_BLOCK:
			return DkImageFormat_RGBA_ASTC_4x4;
		case RDD::DATA_FORMAT_ASTC_4x4_SRGB_BLOCK:
			return DkImageFormat_RGBA_ASTC_4x4_sRGB;
		case RDD::DATA_FORMAT_ASTC_8x8_UNORM_BLOCK:
			return DkImageFormat_RGBA_ASTC_8x8;
		case RDD::DATA_FORMAT_ASTC_8x8_SRGB_BLOCK:
			return DkImageFormat_RGBA_ASTC_8x8_sRGB;
		default:
			return DkImageFormat_None;
	}
}

// Format capabilities, from deko3d's format traits table (`source/maxwell/format_traits.inc`): the installed
// library predates `dkImageFormatGetFlags`, and validates layouts against these flags even in release builds.

// Whether images of this format can be render targets (`FormatTraitFlags_CanRender`).
bool Deko3DCommon::format_can_render(DkImageFormat p_format) {
	switch (p_format) {
		case DkImageFormat_None:
		case DkImageFormat_RGB32_Float:
		case DkImageFormat_RGB32_Uint:
		case DkImageFormat_RGB32_Sint:
		case DkImageFormat_RGBA4_Unorm:
		case DkImageFormat_RGB5_Unorm:
		case DkImageFormat_RGB5A1_Unorm:
		case DkImageFormat_RGB565_Unorm:
		case DkImageFormat_E5BGR9_Float:
		case DkImageFormat_RGB_BC1:
		case DkImageFormat_RGBA_BC1:
		case DkImageFormat_RGBA_BC2:
		case DkImageFormat_RGBA_BC3:
		case DkImageFormat_RGB_BC1_sRGB:
		case DkImageFormat_RGBA_BC1_sRGB:
		case DkImageFormat_RGBA_BC2_sRGB:
		case DkImageFormat_RGBA_BC3_sRGB:
		case DkImageFormat_R_BC4_Unorm:
		case DkImageFormat_R_BC4_Snorm:
		case DkImageFormat_RG_BC5_Unorm:
		case DkImageFormat_RG_BC5_Snorm:
		case DkImageFormat_RGBA_BC7_Unorm:
		case DkImageFormat_RGBA_BC7_Unorm_sRGB:
		case DkImageFormat_RGBA_BC6H_SF16_Float:
		case DkImageFormat_RGBA_BC6H_UF16_Float:
		case DkImageFormat_RGBA_ASTC_4x4:
		case DkImageFormat_RGBA_ASTC_5x4:
		case DkImageFormat_RGBA_ASTC_5x5:
		case DkImageFormat_RGBA_ASTC_6x5:
		case DkImageFormat_RGBA_ASTC_6x6:
		case DkImageFormat_RGBA_ASTC_8x5:
		case DkImageFormat_RGBA_ASTC_8x6:
		case DkImageFormat_RGBA_ASTC_8x8:
		case DkImageFormat_RGBA_ASTC_10x5:
		case DkImageFormat_RGBA_ASTC_10x6:
		case DkImageFormat_RGBA_ASTC_10x8:
		case DkImageFormat_RGBA_ASTC_10x10:
		case DkImageFormat_RGBA_ASTC_12x10:
		case DkImageFormat_RGBA_ASTC_12x12:
		case DkImageFormat_RGBA_ASTC_4x4_sRGB:
		case DkImageFormat_RGBA_ASTC_5x4_sRGB:
		case DkImageFormat_RGBA_ASTC_5x5_sRGB:
		case DkImageFormat_RGBA_ASTC_6x5_sRGB:
		case DkImageFormat_RGBA_ASTC_6x6_sRGB:
		case DkImageFormat_RGBA_ASTC_8x5_sRGB:
		case DkImageFormat_RGBA_ASTC_8x6_sRGB:
		case DkImageFormat_RGBA_ASTC_8x8_sRGB:
		case DkImageFormat_RGBA_ASTC_10x5_sRGB:
		case DkImageFormat_RGBA_ASTC_10x6_sRGB:
		case DkImageFormat_RGBA_ASTC_10x8_sRGB:
		case DkImageFormat_RGBA_ASTC_10x10_sRGB:
		case DkImageFormat_RGBA_ASTC_12x10_sRGB:
		case DkImageFormat_RGBA_ASTC_12x12_sRGB:
		case DkImageFormat_A5BGR5_Unorm:
		case DkImageFormat_R_ETC2_Unorm:
		case DkImageFormat_R_ETC2_Snorm:
		case DkImageFormat_RG_ETC2_Unorm:
		case DkImageFormat_RG_ETC2_Snorm:
		case DkImageFormat_RGB_ETC2:
		case DkImageFormat_RGB_PTA_ETC2:
		case DkImageFormat_RGBA_ETC2:
		case DkImageFormat_RGB_ETC2_sRGB:
		case DkImageFormat_RGB_PTA_ETC2_sRGB:
		case DkImageFormat_RGBA_ETC2_sRGB:
			return false;
		default:
			return true;
	}
}

// Whether images of this format can be storage images (`FormatTraitFlags_CanLoadStore`).
bool Deko3DCommon::format_can_load_store(DkImageFormat p_format) {
	switch (p_format) {
		case DkImageFormat_R8_Unorm:
		case DkImageFormat_R8_Snorm:
		case DkImageFormat_R8_Uint:
		case DkImageFormat_R8_Sint:
		case DkImageFormat_R16_Float:
		case DkImageFormat_R16_Unorm:
		case DkImageFormat_R16_Snorm:
		case DkImageFormat_R16_Uint:
		case DkImageFormat_R16_Sint:
		case DkImageFormat_R32_Float:
		case DkImageFormat_R32_Uint:
		case DkImageFormat_R32_Sint:
		case DkImageFormat_RG8_Unorm:
		case DkImageFormat_RG8_Snorm:
		case DkImageFormat_RG8_Uint:
		case DkImageFormat_RG8_Sint:
		case DkImageFormat_RG16_Float:
		case DkImageFormat_RG16_Unorm:
		case DkImageFormat_RG16_Snorm:
		case DkImageFormat_RG16_Uint:
		case DkImageFormat_RG16_Sint:
		case DkImageFormat_RG32_Float:
		case DkImageFormat_RG32_Uint:
		case DkImageFormat_RG32_Sint:
		case DkImageFormat_RGBA8_Unorm:
		case DkImageFormat_RGBA8_Snorm:
		case DkImageFormat_RGBA8_Uint:
		case DkImageFormat_RGBA8_Sint:
		case DkImageFormat_RGBA16_Float:
		case DkImageFormat_RGBA16_Unorm:
		case DkImageFormat_RGBA16_Snorm:
		case DkImageFormat_RGBA16_Uint:
		case DkImageFormat_RGBA16_Sint:
		case DkImageFormat_RGBA32_Float:
		case DkImageFormat_RGBA32_Uint:
		case DkImageFormat_RGBA32_Sint:
		case DkImageFormat_RGB10A2_Unorm:
		case DkImageFormat_RGB10A2_Uint:
		case DkImageFormat_RG11B10_Float:
		case DkImageFormat_BGRA8_Unorm:
			return true;
		default:
			return false;
	}
}

// Whether images of this format can use the 2D engine (`FormatTraitFlags_CanUse2DEngine`).
bool Deko3DCommon::format_can_use_2d_engine(DkImageFormat p_format) {
	switch (p_format) {
		case DkImageFormat_None:
		case DkImageFormat_RGB32_Float:
		case DkImageFormat_RGB32_Uint:
		case DkImageFormat_RGB32_Sint:
			return false;
		default:
			return true;
	}
}

bool Deko3DCommon::is_depth_format(RDD::DataFormat p_format) {
	switch (p_format) {
		case RDD::DATA_FORMAT_D16_UNORM:
		case RDD::DATA_FORMAT_X8_D24_UNORM_PACK32:
		case RDD::DATA_FORMAT_D32_SFLOAT:
		case RDD::DATA_FORMAT_D24_UNORM_S8_UINT:
		case RDD::DATA_FORMAT_D32_SFLOAT_S8_UINT:
			return true;
		default:
			return false;
	}
}

bool Deko3DCommon::is_stencil_format(RDD::DataFormat p_format) {
	switch (p_format) {
		case RDD::DATA_FORMAT_S8_UINT:
		case RDD::DATA_FORMAT_D24_UNORM_S8_UINT:
		case RDD::DATA_FORMAT_D32_SFLOAT_S8_UINT:
			return true;
		default:
			return false;
	}
}

uint32_t Deko3DCommon::format_pixel_size(RDD::DataFormat p_format) {
	switch (p_format) {
		case RDD::DATA_FORMAT_R8_UNORM:
		case RDD::DATA_FORMAT_R8_SNORM:
		case RDD::DATA_FORMAT_R8_UINT:
		case RDD::DATA_FORMAT_R8_SINT:
		case RDD::DATA_FORMAT_R8_SRGB:
		case RDD::DATA_FORMAT_S8_UINT:
			return 1;
		case RDD::DATA_FORMAT_R8G8_UNORM:
		case RDD::DATA_FORMAT_R8G8_SNORM:
		case RDD::DATA_FORMAT_R8G8_UINT:
		case RDD::DATA_FORMAT_R8G8_SINT:
		case RDD::DATA_FORMAT_R8G8_SRGB:
		case RDD::DATA_FORMAT_R4G4_UNORM_PACK8:
		case RDD::DATA_FORMAT_R5G6B5_UNORM_PACK16:
		case RDD::DATA_FORMAT_B5G6R5_UNORM_PACK16:
		case RDD::DATA_FORMAT_R5G5B5A1_UNORM_PACK16:
		case RDD::DATA_FORMAT_A1R5G5B5_UNORM_PACK16:
		case RDD::DATA_FORMAT_R4G4B4A4_UNORM_PACK16:
		case RDD::DATA_FORMAT_B4G4R4A4_UNORM_PACK16:
		case RDD::DATA_FORMAT_R16_UNORM:
		case RDD::DATA_FORMAT_R16_SNORM:
		case RDD::DATA_FORMAT_R16_UINT:
		case RDD::DATA_FORMAT_R16_SINT:
		case RDD::DATA_FORMAT_R16_SFLOAT:
		case RDD::DATA_FORMAT_D16_UNORM:
			return 2;
		case RDD::DATA_FORMAT_R8G8B8A8_UNORM:
		case RDD::DATA_FORMAT_R8G8B8A8_SNORM:
		case RDD::DATA_FORMAT_R8G8B8A8_UINT:
		case RDD::DATA_FORMAT_R8G8B8A8_SINT:
		case RDD::DATA_FORMAT_R8G8B8A8_SRGB:
		case RDD::DATA_FORMAT_B8G8R8A8_UNORM:
		case RDD::DATA_FORMAT_B8G8R8A8_SRGB:
		case RDD::DATA_FORMAT_A2B10G10R10_UNORM_PACK32:
		case RDD::DATA_FORMAT_A2B10G10R10_UINT_PACK32:
		case RDD::DATA_FORMAT_R16G16_UNORM:
		case RDD::DATA_FORMAT_R16G16_SNORM:
		case RDD::DATA_FORMAT_R16G16_UINT:
		case RDD::DATA_FORMAT_R16G16_SINT:
		case RDD::DATA_FORMAT_R16G16_SFLOAT:
		case RDD::DATA_FORMAT_R32_UINT:
		case RDD::DATA_FORMAT_R32_SINT:
		case RDD::DATA_FORMAT_R32_SFLOAT:
		case RDD::DATA_FORMAT_X8_D24_UNORM_PACK32:
		case RDD::DATA_FORMAT_D32_SFLOAT:
		case RDD::DATA_FORMAT_D24_UNORM_S8_UINT:
			return 4;
		case RDD::DATA_FORMAT_R16G16B16A16_UNORM:
		case RDD::DATA_FORMAT_R16G16B16A16_SNORM:
		case RDD::DATA_FORMAT_R16G16B16A16_UINT:
		case RDD::DATA_FORMAT_R16G16B16A16_SINT:
		case RDD::DATA_FORMAT_R16G16B16A16_SFLOAT:
		case RDD::DATA_FORMAT_R32G32_UINT:
		case RDD::DATA_FORMAT_R32G32_SINT:
		case RDD::DATA_FORMAT_R32G32_SFLOAT:
		case RDD::DATA_FORMAT_D32_SFLOAT_S8_UINT:
			return 8;
		case RDD::DATA_FORMAT_R32G32B32_UINT:
		case RDD::DATA_FORMAT_R32G32B32_SINT:
		case RDD::DATA_FORMAT_R32G32B32_SFLOAT:
			return 12;
		case RDD::DATA_FORMAT_R32G32B32A32_UINT:
		case RDD::DATA_FORMAT_R32G32B32A32_SINT:
		case RDD::DATA_FORMAT_R32G32B32A32_SFLOAT:
			return 16;
		default:
			return 0;
	}
}

DkPrimitive Deko3DCommon::primitive(RDD::RenderPrimitive p_primitive) {
	switch (p_primitive) {
		case RDD::RENDER_PRIMITIVE_POINTS:
			return DkPrimitive_Points;
		case RDD::RENDER_PRIMITIVE_LINES:
			return DkPrimitive_Lines;
		case RDD::RENDER_PRIMITIVE_LINES_WITH_ADJACENCY:
			return DkPrimitive_LineStrip;
		case RDD::RENDER_PRIMITIVE_LINESTRIPS:
			return DkPrimitive_LineStrip;
		case RDD::RENDER_PRIMITIVE_LINESTRIPS_WITH_ADJACENCY:
			return DkPrimitive_LineStrip;
		case RDD::RENDER_PRIMITIVE_TRIANGLES:
			return DkPrimitive_Triangles;
		case RDD::RENDER_PRIMITIVE_TRIANGLES_WITH_ADJACENCY:
			return DkPrimitive_Triangles;
		case RDD::RENDER_PRIMITIVE_TRIANGLE_STRIPS:
			return DkPrimitive_TriangleStrip;
		case RDD::RENDER_PRIMITIVE_TRIANGLE_STRIPS_WITH_AJACENCY:
			return DkPrimitive_TriangleStrip;
		case RDD::RENDER_PRIMITIVE_TRIANGLE_STRIPS_WITH_RESTART_INDEX:
			return DkPrimitive_TriangleStrip;
		case RDD::RENDER_PRIMITIVE_TESSELATION_PATCH:
			return DkPrimitive_Patches;
		default:
			return DkPrimitive_Triangles;
	}
}

DkCompareOp Deko3DCommon::compare_op(RDD::CompareOperator p_op) {
	switch (p_op) {
		case RDD::COMPARE_OP_NEVER:
			return DkCompareOp_Never;
		case RDD::COMPARE_OP_LESS:
			return DkCompareOp_Less;
		case RDD::COMPARE_OP_EQUAL:
			return DkCompareOp_Equal;
		case RDD::COMPARE_OP_LESS_OR_EQUAL:
			return DkCompareOp_Lequal;
		case RDD::COMPARE_OP_GREATER:
			return DkCompareOp_Greater;
		case RDD::COMPARE_OP_NOT_EQUAL:
			return DkCompareOp_NotEqual;
		case RDD::COMPARE_OP_GREATER_OR_EQUAL:
			return DkCompareOp_Gequal;
		case RDD::COMPARE_OP_ALWAYS:
		default:
			return DkCompareOp_Always;
	}
}

DkStencilOp Deko3DCommon::stencil_op(RDD::StencilOperation p_op) {
	switch (p_op) {
		case RDD::STENCIL_OP_KEEP:
			return DkStencilOp_Keep;
		case RDD::STENCIL_OP_ZERO:
			return DkStencilOp_Zero;
		case RDD::STENCIL_OP_REPLACE:
			return DkStencilOp_Replace;
		case RDD::STENCIL_OP_INCREMENT_AND_CLAMP:
			return DkStencilOp_Incr;
		case RDD::STENCIL_OP_DECREMENT_AND_CLAMP:
			return DkStencilOp_Decr;
		case RDD::STENCIL_OP_INVERT:
			return DkStencilOp_Invert;
		case RDD::STENCIL_OP_INCREMENT_AND_WRAP:
			return DkStencilOp_IncrWrap;
		case RDD::STENCIL_OP_DECREMENT_AND_WRAP:
		default:
			return DkStencilOp_DecrWrap;
	}
}

DkBlendFactor Deko3DCommon::blend_factor(RDD::BlendFactor p_factor) {
	switch (p_factor) {
		case RDD::BLEND_FACTOR_ZERO:
			return DkBlendFactor_Zero;
		case RDD::BLEND_FACTOR_ONE:
			return DkBlendFactor_One;
		case RDD::BLEND_FACTOR_SRC_COLOR:
			return DkBlendFactor_SrcColor;
		case RDD::BLEND_FACTOR_ONE_MINUS_SRC_COLOR:
			return DkBlendFactor_InvSrcColor;
		case RDD::BLEND_FACTOR_DST_COLOR:
			return DkBlendFactor_DstColor;
		case RDD::BLEND_FACTOR_ONE_MINUS_DST_COLOR:
			return DkBlendFactor_InvDstColor;
		case RDD::BLEND_FACTOR_SRC_ALPHA:
			return DkBlendFactor_SrcAlpha;
		case RDD::BLEND_FACTOR_ONE_MINUS_SRC_ALPHA:
			return DkBlendFactor_InvSrcAlpha;
		case RDD::BLEND_FACTOR_DST_ALPHA:
			return DkBlendFactor_DstAlpha;
		case RDD::BLEND_FACTOR_ONE_MINUS_DST_ALPHA:
			return DkBlendFactor_InvDstAlpha;
		case RDD::BLEND_FACTOR_CONSTANT_COLOR:
			return DkBlendFactor_ConstColor;
		case RDD::BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR:
			return DkBlendFactor_InvConstColor;
		case RDD::BLEND_FACTOR_CONSTANT_ALPHA:
			return DkBlendFactor_ConstAlpha;
		case RDD::BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA:
			return DkBlendFactor_InvConstAlpha;
		case RDD::BLEND_FACTOR_SRC_ALPHA_SATURATE:
			return DkBlendFactor_SrcAlphaSaturate;
		case RDD::BLEND_FACTOR_SRC1_COLOR:
			return DkBlendFactor_Src1Color;
		case RDD::BLEND_FACTOR_ONE_MINUS_SRC1_COLOR:
			return DkBlendFactor_InvSrc1Color;
		case RDD::BLEND_FACTOR_SRC1_ALPHA:
			return DkBlendFactor_Src1Alpha;
		case RDD::BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA:
		default:
			return DkBlendFactor_InvSrc1Alpha;
	}
}

DkBlendOp Deko3DCommon::blend_op(RDD::BlendOperation p_op) {
	switch (p_op) {
		case RDD::BLEND_OP_ADD:
			return DkBlendOp_Add;
		case RDD::BLEND_OP_SUBTRACT:
			return DkBlendOp_Sub;
		case RDD::BLEND_OP_REVERSE_SUBTRACT:
			return DkBlendOp_RevSub;
		case RDD::BLEND_OP_MINIMUM:
			return DkBlendOp_Min;
		case RDD::BLEND_OP_MAXIMUM:
		default:
			return DkBlendOp_Max;
	}
}

DkFilter Deko3DCommon::filter(RDD::SamplerFilter p_filter) {
	return p_filter == RDD::SAMPLER_FILTER_LINEAR ? DkFilter_Linear : DkFilter_Nearest;
}

DkMipFilter Deko3DCommon::mip_filter(RDD::SamplerFilter p_filter) {
	return p_filter == RDD::SAMPLER_FILTER_LINEAR ? DkMipFilter_Linear : DkMipFilter_Nearest;
}

DkWrapMode Deko3DCommon::wrap_mode(RDD::SamplerRepeatMode p_mode) {
	switch (p_mode) {
		case RDD::SAMPLER_REPEAT_MODE_REPEAT:
			return DkWrapMode_Repeat;
		case RDD::SAMPLER_REPEAT_MODE_MIRRORED_REPEAT:
			return DkWrapMode_MirroredRepeat;
		case RDD::SAMPLER_REPEAT_MODE_CLAMP_TO_BORDER:
			return DkWrapMode_ClampToBorder;
		case RDD::SAMPLER_REPEAT_MODE_MIRROR_CLAMP_TO_EDGE:
			return DkWrapMode_MirrorClampToEdge;
		case RDD::SAMPLER_REPEAT_MODE_CLAMP_TO_EDGE:
		default:
			return DkWrapMode_ClampToEdge;
	}
}

DkFrontFace Deko3DCommon::front_face(RDD::PolygonFrontFace p_face) {
	return p_face == RDD::POLYGON_FRONT_FACE_CLOCKWISE ? DkFrontFace_CW : DkFrontFace_CCW;
}

DkFace Deko3DCommon::cull_mode(RDD::PolygonCullMode p_mode) {
	switch (p_mode) {
		case RDD::POLYGON_CULL_DISABLED:
			return DkFace_None;
		case RDD::POLYGON_CULL_FRONT:
			return DkFace_Front;
		case RDD::POLYGON_CULL_BACK:
		default:
			return DkFace_Back;
	}
}

DkLogicOp Deko3DCommon::logic_op(RDD::LogicOperation p_op) {
	switch (p_op) {
		case RDD::LOGIC_OP_CLEAR:
			return DkLogicOp_Clear;
		case RDD::LOGIC_OP_AND:
			return DkLogicOp_And;
		case RDD::LOGIC_OP_AND_REVERSE:
			return DkLogicOp_AndReverse;
		case RDD::LOGIC_OP_COPY:
			return DkLogicOp_Copy;
		case RDD::LOGIC_OP_AND_INVERTED:
			return DkLogicOp_AndInverted;
		case RDD::LOGIC_OP_NO_OP:
			return DkLogicOp_NoOp;
		case RDD::LOGIC_OP_XOR:
			return DkLogicOp_Xor;
		case RDD::LOGIC_OP_OR:
			return DkLogicOp_Or;
		case RDD::LOGIC_OP_NOR:
			return DkLogicOp_Nor;
		case RDD::LOGIC_OP_EQUIVALENT:
			return DkLogicOp_Equivalent;
		case RDD::LOGIC_OP_INVERT:
			return DkLogicOp_Invert;
		case RDD::LOGIC_OP_OR_REVERSE:
			return DkLogicOp_OrReverse;
		case RDD::LOGIC_OP_COPY_INVERTED:
			return DkLogicOp_CopyInverted;
		case RDD::LOGIC_OP_OR_INVERTED:
			return DkLogicOp_OrInverted;
		case RDD::LOGIC_OP_NAND:
			return DkLogicOp_Nand;
		case RDD::LOGIC_OP_SET:
		default:
			return DkLogicOp_Set;
	}
}
