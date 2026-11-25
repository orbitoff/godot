/**************************************************************************/
/*  rendering_device_driver_deko3d.cpp                                    */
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

#include "rendering_device_driver_deko3d.h"


#include "core/os/os.h"

#include "core/string/print_string.h"

#include "platform/switch/switch_glue.h"

// Command memory fed to a `DkCmdBuf`. Each command buffer owns a block of its own, so recording a
// buffer never stomps another one that is still in flight.
static constexpr uint32_t COMMAND_MEMORY_SIZE = 64 * 1024;

#ifdef DEBUG_ENABLED
static uint32_t draw_debug_budget = 64;
static uint32_t swapchain_debug_budget = 16;
static uint32_t pipeline_debug_budget = 24;
#endif

DkMemBlock RenderingDeviceDriverDeko3D::_mem_block_create(uint32_t p_size, uint32_t p_flags) {
	// deko3d rejects sizes that are not a multiple of DK_MEMBLOCK_ALIGNMENT.
	const uint32_t size = Deko3DCommon::align_up(MAX(p_size, 1u), (uint32_t)DK_MEMBLOCK_ALIGNMENT);
	DkMemBlockMaker maker;
	dkMemBlockMakerDefaults(&maker, device, size);
	maker.flags = p_flags;
	return dkMemBlockCreate(&maker);
}

DkImageView *RenderingDeviceDriverDeko3D::TextureInfo::view_get(uint32_t p_mipmap, uint32_t p_layer, bool p_force_2d) {
	const uint64_t key = ((uint64_t)p_mipmap << 32) | p_layer | (p_force_2d ? (1ULL << 63) : 0);
	for (uint32_t i = 0; i < view_keys.size(); i++) {
		if (view_keys[i] == key) {
			return &views[i];
		}
	}

	DkImageView view;
	dkImageViewDefaults(&view, &image);
	view.mipLevelOffset = (uint8_t)p_mipmap;
	view.mipLevelCount = 1;
	// deko3d rejects layer ranges on 3D images: the slice is addressed by the image rect's `z` instead.
	if (type != TEXTURE_TYPE_3D) {
		view.layerOffset = (uint16_t)p_layer;
		view.layerCount = 1;
	}
	if (p_force_2d) {
		view.type = DkImageType_2D;
	}
	view_keys.push_back(key);
	views.push_back(view);
	return &views[views.size() - 1];
}

void RenderingDeviceDriverDeko3D::_defer_mem_block_free(DkMemBlock p_block) {
	if (p_block == nullptr) {
		return;
	}
	if (queue_in_error_state) {
		dkMemBlockDestroy(p_block);
		return;
	}
	deferred_frees.push_back({ p_block, submit_count });
}

void RenderingDeviceDriverDeko3D::_release_deferred_frees() {
	// Three submissions is more than the number of frames the engine keeps in flight.
	uint32_t kept = 0;
	for (uint32_t i = 0; i < deferred_frees.size(); i++) {
		if (submit_count - deferred_frees[i].submit < 3) {
			deferred_frees[kept++] = deferred_frees[i];
		} else {
			dkMemBlockDestroy(deferred_frees[i].block);
		}
	}
	deferred_frees.resize(kept);
}

DkImageView *RenderingDeviceDriverDeko3D::TextureInfo::view_get_all_layers(uint32_t p_mipmap) {
	// A descriptor for an array or cube texture must cover every layer: a single-layer view describes a
	// different image type than the shader's `sampler2DArray`/`samplerCube` expects.
	const uint64_t key = ((uint64_t)p_mipmap << 32) | (1ULL << 62);
	for (uint32_t i = 0; i < view_keys.size(); i++) {
		if (view_keys[i] == key) {
			return &views[i];
		}
	}

	DkImageView view;
	dkImageViewDefaults(&view, &image);
	view.mipLevelOffset = (uint8_t)p_mipmap;
	view.mipLevelCount = 1;
	if (type != TEXTURE_TYPE_3D) {
		view.layerOffset = 0;
		view.layerCount = (uint16_t)MAX(layers, 1u);
	}
	view_keys.push_back(key);
	views.push_back(view);
	return &views[views.size() - 1];
}

void RenderingDeviceDriverDeko3D::_record_op(CommandBufferInfo *p_cmd, const String &p_op) {
#ifdef DEBUG_ENABLED
	if (p_cmd != nullptr && p_cmd->ops.size() < 200) {
		p_cmd->ops.push_back(p_op);
	}
#endif
}

void RenderingDeviceDriverDeko3D::_check_queue_error() {
	if (!queue_in_error_state && dkQueueIsInErrorState(queue)) {
		queue_in_error_state = true;
		WARN_PRINT("Switch: the deko3d queue entered an error state; GPU work is no longer submitted.");
	}
}

void RenderingDeviceDriverDeko3D::_trace_call(const char *p_name) {
#ifdef DEBUG_ENABLED
	if (trace_budget == 0) {
		return;
	}
	trace_budget--;
	print_line(vformat("Switch: deko3d call %s", p_name));
	_record_op(current_cmd, p_name);
#endif
}


// Runs a matrix of buffer->image copies, each on its own queue, so one boot answers several questions
// about which shapes deko3d accepts. A faulted queue does not affect the following cases.
void RenderingDeviceDriverDeko3D::_copy_selftest() {
	print_line("Switch: copy self-test");

	struct Case {
		DkImageFormat format;
		uint32_t bpp;
		uint32_t width;
		uint32_t height;
		uint32_t row_length;
		uint32_t copy_width;
		const char *label;
	};
	static const Case cases[] = {
		// No known-failing control: a failing case ends the run, so the informative cases come first.
		{ DkImageFormat_RGBA8_Unorm, 4, 8, 4, 0, 8, "B 8w copy 8w row0 (32B, derived)" },
		{ DkImageFormat_RGBA8_Unorm, 4, 16, 4, 0, 16, "C 16w copy 16w row0 (64B, derived)" },
		{ DkImageFormat_RG8_Unorm, 2, 160, 4, 0, 160, "D 160w copy 160w row0 (320B, derived)" },
		{ DkImageFormat_RG8_Unorm, 2, 160, 560, 0, 160, "E 160x560 copy full row0 (320B, derived)" },
	};

	for (const Case &test : cases) {
		DkQueueMaker queue_maker;
		dkQueueMakerDefaults(&queue_maker, device);
		DkQueue test_queue = dkQueueCreate(&queue_maker);
		if (test_queue == nullptr) {
			print_line(vformat("Switch: selftest %-38s -> QUEUE FAILED", test.label));
			continue;
		}

		// With a derived pitch the source still has to hold the data, so size it from the copy width.
		const uint32_t row_texels = test.row_length != 0 ? test.row_length : test.copy_width;
		const uint32_t row_bytes = row_texels * test.bpp;
		const uint32_t needed = Deko3DCommon::align_up(row_bytes * test.height, 0x1000);

		DkMemBlockMaker block_maker;
		dkMemBlockMakerDefaults(&block_maker, device, needed);
		block_maker.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
		DkMemBlock src_block = dkMemBlockCreate(&block_maker);
		if (src_block == nullptr) {
			print_line(vformat("Switch: selftest %-38s -> BLOCK FAILED", test.label));
			dkQueueDestroy(test_queue);
			continue;
		}

		DkImageLayoutMaker layout_maker;
		dkImageLayoutMakerDefaults(&layout_maker, device);
		layout_maker.type = DkImageType_2D;
		layout_maker.format = test.format;
		layout_maker.dimensions[0] = test.width;
		layout_maker.dimensions[1] = test.height;
		layout_maker.mipLevels = 1;
		layout_maker.flags = DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine;
		DkImageLayout layout;
		dkImageLayoutInitialize(&layout, &layout_maker);

		const uint32_t image_alignment = MAX((uint32_t)dkImageLayoutGetAlignment(&layout), (uint32_t)DK_MEMBLOCK_ALIGNMENT);
		DkMemBlockMaker image_block_maker;
		dkMemBlockMakerDefaults(&image_block_maker, device,
				Deko3DCommon::align_up((uint32_t)dkImageLayoutGetSize(&layout) + image_alignment, (uint32_t)DK_MEMBLOCK_ALIGNMENT));
		image_block_maker.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
		DkMemBlock image_block = dkMemBlockCreate(&image_block_maker);
		if (image_block == nullptr) {
			print_line(vformat("Switch: selftest %-38s -> IMAGE BLOCK FAILED", test.label));
			dkMemBlockDestroy(src_block);
			dkQueueDestroy(test_queue);
			continue;
		}

		const uint32_t base = (uint32_t)dkMemBlockGetGpuAddr(image_block);
		DkImage image;
		dkImageInitialize(&image, &layout, image_block, Deko3DCommon::align_up(base, image_alignment) - base);
		DkImageView view;
		dkImageViewDefaults(&view, &image);

		DkMemBlockMaker cmd_block_maker;
		dkMemBlockMakerDefaults(&cmd_block_maker, device, 0x10000);
		cmd_block_maker.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
		DkMemBlock cmd_block = dkMemBlockCreate(&cmd_block_maker);
		DkCmdBufMaker cmd_maker;
		dkCmdBufMakerDefaults(&cmd_maker, device);
		DkCmdBuf cmdbuf = dkCmdBufCreate(&cmd_maker);
		dkCmdBufAddMemory(cmdbuf, cmd_block, 0, 0x10000);

		DkCopyBuf copy = { dkMemBlockGetGpuAddr(src_block), test.row_length, test.row_length == 0 ? 0u : test.height };
		DkImageRect rect = { 0, 0, 0, test.copy_width, test.height, 1 };
		dkCmdBufCopyBufferToImage(cmdbuf, &copy, &view, &rect, 0);
		dkQueueSubmitCommands(test_queue, dkCmdBufFinishList(cmdbuf));
		dkQueueFlush(test_queue);
		dkQueueWaitIdle(test_queue);

		print_line(vformat("Switch: selftest %-38s -> %s", test.label, dkQueueIsInErrorState(test_queue) ? "FAILED" : "ok"));

		dkCmdBufDestroy(cmdbuf);
		dkMemBlockDestroy(cmd_block);
		dkMemBlockDestroy(image_block);
		dkMemBlockDestroy(src_block);
		dkQueueDestroy(test_queue);
	}
	print_line("Switch: copy self-test done");
}

// Long enough that a slow frame is never mistaken for a hang, short enough to surface a real one.
static constexpr int64_t FENCE_TIMEOUT_NS = 2'000'000'000;

RenderingDeviceDriverDeko3D::RenderingDeviceDriverDeko3D(RenderingContextDriverDeko3D *p_context_driver) {
	context_driver = p_context_driver;
}

RenderingDeviceDriverDeko3D::~RenderingDeviceDriverDeko3D() {
}

Error RenderingDeviceDriverDeko3D::initialize(uint32_t p_device_index, uint32_t p_frame_count) {
	ERR_FAIL_COND_V(p_device_index != 0, ERR_INVALID_PARAMETER);

	device = context_driver->get_device();
	queue = context_driver->get_queue();

	for (const String &arg : OS::get_singleton()->get_cmdline_args()) {
		if (arg == "--switch-copy-selftest") {
			_copy_selftest();
		}
	}

	frame_count = CLAMP(p_frame_count, 1u, (uint32_t)Deko3DCommon::MAX_FRAMES);

	capabilities.device_family = DEVICE_UNKNOWN;
	capabilities.version_major = 1;
	capabilities.version_minor = 0;

	return OK;
}

/****************/
/**** MEMORY ****/
/****************/

RDD::BufferID RenderingDeviceDriverDeko3D::buffer_create(uint64_t p_size, BitField<BufferUsageBits> p_usage, MemoryAllocationType p_allocation_type, uint64_t p_frames_drawn) {
	_trace_call("buffer_create");
	const bool dynamic = p_usage.has_flag(BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT);
	const uint64_t total_size = dynamic ? p_size * frame_count : p_size;

	// Buffers live in GPU-visible memory; the CPU side is mapped when the buffer is host-writable.
	uint32_t flags = DkMemBlockFlags_GpuCached;
	// Every buffer stays CPU-mapped: the engine writes small buffers (uniforms, vertex data) through the CPU
	// as often as through the copy engine, and a GPU-only buffer cannot be inspected when something is wrong.
	flags |= DkMemBlockFlags_CpuUncached;

	BufferInfo *buffer = buffers_allocator.alloc();
	memnew_placement(buffer, BufferInfo);
	buffer->size = p_size;
	buffer->dynamic = dynamic;
#ifdef DEBUG_ENABLED
	print_line(vformat("Switch: buffer_create size=%d total=%d dynamic=%d cpu=%d frames=%d",
			(int)p_size, (int)total_size, (int)dynamic, (int)(p_allocation_type == MEMORY_ALLOCATION_TYPE_CPU), (int)p_frames_drawn));
#endif
	if (total_size > 0x7FFFFFFFull) {
		ERR_PRINT("Switch: refusing an absurdly large buffer allocation.");
		buffers_allocator.free(buffer);
		return BufferID();
	}
	buffer->memblock = _mem_block_create((uint32_t)total_size, flags);
	if (buffer->memblock == nullptr) {
		buffers_allocator.free(buffer);
		ERR_FAIL_V_MSG(BufferID(), "Switch: failed to allocate a buffer.");
	}
	buffer->gpu_addr = dkMemBlockGetGpuAddr(buffer->memblock);
#ifdef DEBUG_ENABLED
	print_line(vformat("Switch: buffer_create done addr=0x%08x", (uint32_t)buffer->gpu_addr));
#endif
	buffer->cpu_addr = (flags & DkMemBlockFlags_CpuUncached) ? (uint8_t *)dkMemBlockGetCpuAddr(buffer->memblock) : nullptr;

	return BufferID(buffer);
}

bool RenderingDeviceDriverDeko3D::buffer_set_texel_format(BufferID p_buffer, DataFormat p_format) {
	// deko3d reads texel formats from the shader's buffer descriptor; nothing to do here.
	return true;
}

void RenderingDeviceDriverDeko3D::buffer_free(BufferID p_buffer) {
	BufferInfo *buffer = buffer_get(p_buffer);
	ERR_FAIL_NULL(buffer);
	_defer_mem_block_free(buffer->memblock);
	buffers_allocator.free(buffer);
}

uint64_t RenderingDeviceDriverDeko3D::buffer_get_allocation_size(BufferID p_buffer) {
	return buffer_get(p_buffer)->size;
}

uint8_t *RenderingDeviceDriverDeko3D::buffer_map(BufferID p_buffer) {
	BufferInfo *buffer = buffer_get(p_buffer);
	ERR_FAIL_COND_V_MSG(buffer->dynamic, nullptr, "Switch: dynamic buffers must use buffer_persistent_map_advance().");
	return buffer->cpu_addr;
}

void RenderingDeviceDriverDeko3D::buffer_unmap(BufferID p_buffer) {
	// Persistent mappings: nothing to release.
}

uint8_t *RenderingDeviceDriverDeko3D::buffer_persistent_map_advance(BufferID p_buffer, uint64_t p_frames_drawn) {
	BufferInfo *buffer = buffer_get(p_buffer);
	ERR_FAIL_COND_V_MSG(!buffer->dynamic, nullptr, "Switch: buffer is not dynamic.");
#ifdef DEBUG_ENABLED
	ERR_FAIL_COND_V_MSG(buffer->last_frame_mapped == p_frames_drawn, nullptr, "Switch: a dynamic buffer must only be mapped once per frame.");
	buffer->last_frame_mapped = p_frames_drawn;
#endif
	if (buffer->cpu_addr == nullptr) {
		ERR_PRINT_ONCE("Switch: dynamic buffer is not CPU-mapped; uploads into it will be skipped.");
		return nullptr;
	}
	buffer->frame_idx = (buffer->frame_idx + 1u) % frame_count;
	return buffer->cpu_addr + buffer->frame_idx * buffer->size;
}

uint64_t RenderingDeviceDriverDeko3D::buffer_get_dynamic_offsets(Span<BufferID> p_buffers) {
	uint64_t mask = 0;
	uint64_t shift = 0;
	for (const BufferID &buffer_id : p_buffers) {
		const BufferInfo *buffer = buffer_get(buffer_id);
		if (!buffer->dynamic) {
			continue;
		}
		mask |= (uint64_t)buffer->frame_idx << shift;
		shift += 2;
	}
	return mask;
}

void RenderingDeviceDriverDeko3D::buffer_flush(BufferID p_buffer) {
	BufferInfo *buffer = buffer_get(p_buffer);
	ERR_FAIL_NULL(buffer);
	dkMemBlockFlushCpuCache(buffer->memblock, 0, (uint32_t)(buffer->size * (buffer->dynamic ? frame_count : 1)));
}

uint64_t RenderingDeviceDriverDeko3D::buffer_get_device_address(BufferID p_buffer) {
	return buffer_get(p_buffer)->gpu_addr;
}

/*****************/
/**** TEXTURE ****/
/*****************/

RDD::TextureID RenderingDeviceDriverDeko3D::texture_create(const TextureFormat &p_format, const TextureView &p_view) {
	_trace_call("texture_create");
	const DkImageFormat dk_format = Deko3DCommon::image_format(p_format.format);
	ERR_FAIL_COND_V_MSG(dk_format == DkImageFormat_None, TextureID(), vformat("Switch: unsupported texture format %s.", FORMAT_NAMES[p_format.format]));

	TextureInfo *texture = textures_allocator.alloc();
	memnew_placement(texture, TextureInfo);
	texture->dk_format = dk_format;
	texture->format = p_format.format;
	texture->type = p_format.texture_type;
	texture->width = p_format.width;
	texture->height = p_format.height;
	texture->depth = p_format.depth;
	texture->layers = p_format.array_layers;
	texture->mipmaps = p_format.mipmaps;
	texture->bytes_per_pixel = Deko3DCommon::format_pixel_size(p_format.format);
	texture->cpu_readable = (p_format.usage_bits & TEXTURE_USAGE_CPU_READ_BIT) != 0;

	DkImageLayoutMaker layout_maker;
	dkImageLayoutMakerDefaults(&layout_maker, device);
	layout_maker.format = dk_format;
	layout_maker.mipLevels = p_format.mipmaps;

	switch (p_format.texture_type) {
		case TEXTURE_TYPE_1D:
			layout_maker.type = DkImageType_1D;
			layout_maker.dimensions[0] = p_format.width;
			break;
		case TEXTURE_TYPE_3D:
			layout_maker.type = DkImageType_3D;
			layout_maker.dimensions[0] = p_format.width;
			layout_maker.dimensions[1] = p_format.height;
			layout_maker.dimensions[2] = p_format.depth;
			break;
		case TEXTURE_TYPE_CUBE:
		case TEXTURE_TYPE_CUBE_ARRAY:
			layout_maker.type = DkImageType_Cubemap;
			layout_maker.dimensions[0] = p_format.width;
			layout_maker.dimensions[1] = p_format.height;
			layout_maker.dimensions[2] = p_format.array_layers;
			break;
		default:
			layout_maker.type = DkImageType_2D;
			layout_maker.dimensions[0] = p_format.width;
			layout_maker.dimensions[1] = p_format.height;
			layout_maker.dimensions[2] = p_format.array_layers;
			break;
	}

	// The engine clears textures by binding them as render targets, so every image is created renderable
	// (binding one that lacks DkImageFlags_UsageRender faults the GPU instead of failing cleanly).
	layout_maker.flags |= DkImageFlags_UsageRender;
	// Likewise for uploads: any texture can be the destination of a buffer copy (the engine does not
	// advertise which ones will be), and a copy into an image without this flag faults the queue. The
	// flag is invalid for 3D images, which are uploaded another way.
	if (p_format.texture_type != TEXTURE_TYPE_3D) {
		layout_maker.flags |= DkImageFlags_Usage2DEngine;
	}

	if (p_format.samples != TEXTURE_SAMPLES_1) {
		switch (TEXTURE_SAMPLES_COUNT[p_format.samples]) {
			case 2:
				layout_maker.msMode = DkMsMode_2x;
				break;
			case 4:
				layout_maker.msMode = DkMsMode_4x;
				break;
			case 8:
				layout_maker.msMode = DkMsMode_8x;
				break;
			default:
				break;
		}
	}

	dkImageLayoutInitialize(&texture->layout, &layout_maker);

	// Image memory must start at the layout's own alignment, which is usually far larger than the
	// memblock alignment (a block is only 0x1000-aligned), so the image is placed at the first aligned
	// address inside an oversized block instead of at offset 0.
	const uint32_t image_alignment = MAX((uint32_t)dkImageLayoutGetAlignment(&texture->layout), (uint32_t)DK_MEMBLOCK_ALIGNMENT);
	texture->allocation_size = (uint32_t)dkImageLayoutGetSize(&texture->layout) + image_alignment;

	// CpuUncached is required here too: without it the copy engine can write and read the image, but the
	// texture unit samples black (the driver's own test images all have the flag, which hid this).
	texture->memblock = _mem_block_create(Deko3DCommon::align_up(texture->allocation_size, DK_MEMBLOCK_ALIGNMENT), DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image);
	if (texture->memblock == nullptr) {
		_texture_free(texture);
		ERR_FAIL_V_MSG(TextureID(), "Switch: failed to allocate texture memory.");
	}

	const uint32_t block_base = (uint32_t)dkMemBlockGetGpuAddr(texture->memblock);
	const uint32_t image_offset = Deko3DCommon::align_up(block_base, image_alignment) - block_base;
	dkImageInitialize(&texture->image, &texture->layout, texture->memblock, image_offset);

	return TextureID(texture);
}

RDD::TextureID RenderingDeviceDriverDeko3D::texture_create_from_extension(uint64_t p_native_texture, TextureType p_type, DataFormat p_format, uint32_t p_array_layers, bool p_depth_stencil, uint32_t p_mipmaps) {
	ERR_FAIL_V_MSG(TextureID(), "Switch: wrapping native textures is not implemented.");
}

RDD::TextureID RenderingDeviceDriverDeko3D::texture_create_shared(TextureID p_original_texture, const TextureView &p_view) {
	TextureInfo *original = texture_get(p_original_texture);
	ERR_FAIL_NULL_V(original, TextureID());

	TextureInfo *texture = textures_allocator.alloc();
	memnew_placement(texture, TextureInfo);
	texture->is_view = true;
	texture->original = original;
	texture->format = p_view.format != DATA_FORMAT_MAX ? p_view.format : original->format;
	texture->dk_format = original->dk_format;
	texture->type = original->type;
	texture->width = original->width;
	texture->height = original->height;
	texture->depth = original->depth;
	texture->layers = original->layers;
	texture->mipmaps = original->mipmaps;
	texture->bytes_per_pixel = original->bytes_per_pixel;
	texture->allocation_size = original->allocation_size;
	texture->image = original->image;
	texture->layout = original->layout;
	return TextureID(texture);
}

RDD::TextureID RenderingDeviceDriverDeko3D::texture_create_shared_from_slice(TextureID p_original_texture, const TextureView &p_view, TextureSliceType p_slice_type, uint32_t p_layer, uint32_t p_layers, uint32_t p_mipmap, uint32_t p_mipmaps) {
	TextureID texture = texture_create_shared(p_original_texture, p_view);
	TextureInfo *info = texture_get(texture);
	ERR_FAIL_NULL_V(info, TextureID());
	info->type = p_slice_type == TEXTURE_SLICE_3D ? TEXTURE_TYPE_3D : info->type;
	info->mipmaps = p_mipmaps;
	info->layers = p_layers;
	info->slice_layer = p_layer;
	info->slice_mipmap = p_mipmap;
	return texture;
}

void RenderingDeviceDriverDeko3D::_texture_free(TextureInfo *p_texture) {
	if (!p_texture->is_view) {
		if (p_texture->memblock) {
			dkMemBlockDestroy(p_texture->memblock);
		}
	}
	p_texture->~TextureInfo();
	textures_allocator.free(p_texture);
}

void RenderingDeviceDriverDeko3D::texture_free(TextureID p_texture) {
	TextureInfo *texture = texture_get(p_texture);
	ERR_FAIL_NULL(texture);
	_texture_free(texture);
}

uint64_t RenderingDeviceDriverDeko3D::texture_get_allocation_size(TextureID p_texture) {
	return texture_get(p_texture)->allocation_size;
}

void RenderingDeviceDriverDeko3D::texture_get_copyable_layout(TextureID p_texture, const TextureSubresource &p_subresource, TextureCopyableLayout *r_layout) {
	TextureInfo *texture = texture_get(p_texture);
	ERR_FAIL_NULL(texture);

	r_layout->row_pitch = Deko3DCommon::align_up(texture->bytes_per_pixel * texture->width, 256);
	r_layout->size = r_layout->row_pitch * texture->height * texture->depth;
}

Vector<uint8_t> RenderingDeviceDriverDeko3D::texture_get_data(TextureID p_texture, uint32_t p_layer) {
	TextureInfo *texture = texture_get(p_texture);
	ERR_FAIL_NULL_V(texture, Vector<uint8_t>());
	ERR_FAIL_COND_V_MSG(!texture->cpu_readable, Vector<uint8_t>(), "Switch: texture is not CPU-readable.");

	const uint32_t row_pitch = Deko3DCommon::align_up(texture->bytes_per_pixel * texture->width, 256);
	Vector<uint8_t> data;
	data.resize(row_pitch * texture->height);
	// Tiled images cannot be read back by the CPU; a copy to a linear buffer is required first.
	ERR_FAIL_V_MSG(Vector<uint8_t>(), "Switch: reading back tiled textures is not implemented.");
}

BitField<RDD::TextureUsageBits> RenderingDeviceDriverDeko3D::texture_get_usages_supported_by_format(DataFormat p_format, bool p_cpu_readable) {
	BitField<TextureUsageBits> usages;
	if (Deko3DCommon::image_format(p_format) == DkImageFormat_None) {
		return usages;
	}

	if (Deko3DCommon::is_depth_format(p_format) || Deko3DCommon::is_stencil_format(p_format)) {
		// Not a colour target, and on Tegra the 2D engine cannot touch depth/stencil at all.
		usages.set_flag(TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
		usages.set_flag(TEXTURE_USAGE_SAMPLING_BIT);
		if (!Deko3DCommon::is_stencil_format(p_format) || p_format == DATA_FORMAT_D24_UNORM_S8_UINT || p_format == DATA_FORMAT_D32_SFLOAT_S8_UINT) {
			usages.set_flag(TEXTURE_USAGE_CAN_COPY_FROM_BIT);
			usages.set_flag(TEXTURE_USAGE_CAN_COPY_TO_BIT);
		}
	} else {
		usages.set_flag(TEXTURE_USAGE_SAMPLING_BIT);
		usages.set_flag(TEXTURE_USAGE_COLOR_ATTACHMENT_BIT);
		usages.set_flag(TEXTURE_USAGE_CAN_COPY_FROM_BIT);
		usages.set_flag(TEXTURE_USAGE_CAN_COPY_TO_BIT);
		usages.set_flag(TEXTURE_USAGE_STORAGE_BIT);
		if (p_cpu_readable) {
			usages.set_flag(TEXTURE_USAGE_CPU_READ_BIT);
		}
	}
	return usages;
}

bool RenderingDeviceDriverDeko3D::texture_can_make_shared_with_format(TextureID p_texture, DataFormat p_format, bool &r_raw_reinterpretation) {
	r_raw_reinterpretation = false;
	return texture_get(p_texture)->format == p_format;
}

/*****************/
/**** SAMPLER ****/
/*****************/

RDD::SamplerID RenderingDeviceDriverDeko3D::sampler_create(const SamplerState &p_state) {
	_trace_call("sampler_create");
	SamplerInfo *sampler = samplers_allocator.alloc();
	memnew_placement(sampler, SamplerInfo);

	dkSamplerDefaults(&sampler->sampler);
	sampler->sampler.minFilter = Deko3DCommon::filter(p_state.min_filter);
	sampler->sampler.magFilter = Deko3DCommon::filter(p_state.mag_filter);
	sampler->sampler.mipFilter = Deko3DCommon::mip_filter(p_state.mip_filter);
	sampler->sampler.reductionMode = DkSamplerReduction_WeightedAverage;
	sampler->sampler.wrapMode[0] = Deko3DCommon::wrap_mode(p_state.repeat_u);
	sampler->sampler.wrapMode[1] = Deko3DCommon::wrap_mode(p_state.repeat_v);
	sampler->sampler.wrapMode[2] = Deko3DCommon::wrap_mode(p_state.repeat_w);
	sampler->sampler.lodClampMin = p_state.min_lod;
	sampler->sampler.lodClampMax = p_state.max_lod;
	sampler->sampler.lodBias = p_state.lod_bias;
	sampler->sampler.maxAnisotropy = p_state.use_anisotropy ? (uint32_t)p_state.anisotropy_max : 1u;
	sampler->sampler.compareEnable = p_state.enable_compare;
	sampler->sampler.compareOp = Deko3DCommon::compare_op(p_state.compare_op);
	sampler->sampler.borderColor[0].value_f = 0.0f;
	sampler->sampler.borderColor[1].value_f = 0.0f;
	sampler->sampler.borderColor[2].value_f = 0.0f;
	sampler->sampler.borderColor[3].value_f = 1.0f;

	return SamplerID(sampler);
}

void RenderingDeviceDriverDeko3D::sampler_free(SamplerID p_sampler) {
	SamplerInfo *sampler = (SamplerInfo *)p_sampler.id;
	sampler->~SamplerInfo();
	samplers_allocator.free(sampler);
}

bool RenderingDeviceDriverDeko3D::sampler_is_format_supported_for_filter(DataFormat p_format, SamplerFilter p_filter) {
	return Deko3DCommon::image_format(p_format) != DkImageFormat_None;
}

/**********************/
/**** VERTEX ARRAY ****/
/**********************/

RDD::VertexFormatID RenderingDeviceDriverDeko3D::vertex_format_create(Span<VertexAttribute> p_vertex_attribs, const VertexAttributeBindingsMap &p_vertex_bindings) {
	_trace_call("vertex_format_create");
	VertexFormatInfo *vertex_format = vertex_formats_allocator.alloc();
	memnew_placement(vertex_format, VertexFormatInfo);

	// deko3d requires every binding slot up to the highest one used to be described.
	uint32_t binding_count = 0;
	for (const VertexAttribute &attrib : p_vertex_attribs) {
		binding_count = MAX(binding_count, attrib.binding != UINT32_MAX ? attrib.binding + 1 : 1u);
	}
	for (const KeyValue<uint32_t, VertexAttributeBinding> &binding : p_vertex_bindings) {
		binding_count = MAX(binding_count, binding.key + 1);
	}
	vertex_format->buffers.resize(binding_count);
	for (uint32_t i = 0; i < binding_count; i++) {
		vertex_format->buffers[i].stride = 0;
		vertex_format->buffers[i].divisor = 0;
	}
	// The bindings map is the only place that says whether a stream is per-vertex or per-instance: with the
	// wrong divisor an instanced draw (the canvas item path) fetches vertex data where it expects instance
	// data and the geometry collapses.
	for (const KeyValue<uint32_t, VertexAttributeBinding> &binding : p_vertex_bindings) {
		if (binding.key < vertex_format->buffers.size()) {
			vertex_format->buffers[binding.key].stride = binding.value.stride;
			vertex_format->buffers[binding.key].divisor =
					binding.value.frequency == VERTEX_FREQUENCY_INSTANCE ? 1u : 0u;
		}
	}

	// deko3d binds attribute state by array index, so an attribute has to sit at its shader `location` and
	// the gaps between sparse locations must hold a valid disabled state (the same one deko3d writes for
	// the unused tail): `IsFixed | 1x32 | Float`. A zeroed state is invalid and faults the GPU.
	uint32_t max_location = 0;
	for (const VertexAttribute &attrib : p_vertex_attribs) {
		max_location = MAX(max_location, attrib.location);
	}
	vertex_format->attribs.resize(max_location + 1);
	for (DkVtxAttribState &slot : vertex_format->attribs) {
		slot = {};
		slot.isFixed = 1;
		slot.size = DkVtxAttribSize_1x32;
		slot.type = DkVtxAttribType_Float;
	}

	for (uint32_t i = 0; i < vertex_format->buffers.size(); i++) {
		print_line(vformat("Switch: vtx stream %d stride=%d divisor=%d", (int)i,
				(int)vertex_format->buffers[i].stride, (int)vertex_format->buffers[i].divisor));
	}

	for (const VertexAttribute &attrib : p_vertex_attribs) {

		// Zero-initialised: the struct has reserved bits (bit 5) that the GPU rejects when set.
		DkVtxAttribState state = {};
		state.bufferId = attrib.binding != UINT32_MAX ? attrib.binding : 0;
		state.isFixed = 0;
		state.offset = attrib.offset;
		state.isBgra = 0;
		switch (attrib.format) {
			case DATA_FORMAT_R32G32B32A32_SFLOAT:
				state.size = DkVtxAttribSize_4x32;
				state.type = DkVtxAttribType_Float;
				break;
			case DATA_FORMAT_R32G32B32_SFLOAT:
				state.size = DkVtxAttribSize_3x32;
				state.type = DkVtxAttribType_Float;
				break;
			case DATA_FORMAT_R32G32_SFLOAT:
				state.size = DkVtxAttribSize_2x32;
				state.type = DkVtxAttribType_Float;
				break;
			case DATA_FORMAT_R32_SFLOAT:
				state.size = DkVtxAttribSize_1x32;
				state.type = DkVtxAttribType_Float;
				break;
			case DATA_FORMAT_R16G16B16A16_SFLOAT:
				state.size = DkVtxAttribSize_4x16;
				state.type = DkVtxAttribType_Float;
				break;
			case DATA_FORMAT_R16G16_SFLOAT:
				state.size = DkVtxAttribSize_2x16;
				state.type = DkVtxAttribType_Float;
				break;
			case DATA_FORMAT_R16_SFLOAT:
				state.size = DkVtxAttribSize_1x16;
				state.type = DkVtxAttribType_Float;
				break;
			case DATA_FORMAT_R8G8B8A8_UNORM:
				state.size = DkVtxAttribSize_4x8;
				state.type = DkVtxAttribType_Unorm;
				break;
			case DATA_FORMAT_R8G8B8A8_UINT:
				state.size = DkVtxAttribSize_4x8;
				state.type = DkVtxAttribType_Uint;
				break;
			case DATA_FORMAT_R32G32B32A32_UINT:
				state.size = DkVtxAttribSize_4x32;
				state.type = DkVtxAttribType_Uint;
				break;
			case DATA_FORMAT_R32G32B32A32_SINT:
				state.size = DkVtxAttribSize_4x32;
				state.type = DkVtxAttribType_Sint;
				break;
			case DATA_FORMAT_R32G32B32_UINT:
				state.size = DkVtxAttribSize_3x32;
				state.type = DkVtxAttribType_Uint;
				break;
			case DATA_FORMAT_R32G32B32_SINT:
				state.size = DkVtxAttribSize_3x32;
				state.type = DkVtxAttribType_Sint;
				break;
			case DATA_FORMAT_R32G32_UINT:
				state.size = DkVtxAttribSize_2x32;
				state.type = DkVtxAttribType_Uint;
				break;
			case DATA_FORMAT_R32G32_SINT:
				state.size = DkVtxAttribSize_2x32;
				state.type = DkVtxAttribType_Sint;
				break;
			case DATA_FORMAT_R32_UINT:
				state.size = DkVtxAttribSize_1x32;
				state.type = DkVtxAttribType_Uint;
				break;
			case DATA_FORMAT_R32_SINT:
				state.size = DkVtxAttribSize_1x32;
				state.type = DkVtxAttribType_Sint;
				break;
			case DATA_FORMAT_R16G16B16A16_UINT:
				state.size = DkVtxAttribSize_4x16;
				state.type = DkVtxAttribType_Uint;
				break;
			case DATA_FORMAT_R16G16B16A16_SINT:
				state.size = DkVtxAttribSize_4x16;
				state.type = DkVtxAttribType_Sint;
				break;
			case DATA_FORMAT_R16G16_UINT:
				state.size = DkVtxAttribSize_2x16;
				state.type = DkVtxAttribType_Uint;
				break;
			case DATA_FORMAT_R16G16_SINT:
				state.size = DkVtxAttribSize_2x16;
				state.type = DkVtxAttribType_Sint;
				break;
			case DATA_FORMAT_R16_UINT:
				state.size = DkVtxAttribSize_1x16;
				state.type = DkVtxAttribType_Uint;
				break;
			case DATA_FORMAT_R16_SINT:
				state.size = DkVtxAttribSize_1x16;
				state.type = DkVtxAttribType_Sint;
				break;
			case DATA_FORMAT_R8G8B8A8_SINT:
				state.size = DkVtxAttribSize_4x8;
				state.type = DkVtxAttribType_Sint;
				break;
			default:
				// An unmapped format silently becomes a float attribute, which the GPU then feeds to whatever
				// the shader declared: an integer input with a float binding produces nothing at all.
				ERR_PRINT_ONCE(vformat("Switch: vertex attribute format %d has no mapping; treated as 4x32 float.", (int)attrib.format));
				state.size = DkVtxAttribSize_4x32;
				state.type = DkVtxAttribType_Float;
				break;
		}
		// deko3d binds attribute state by array index, so an attribute must sit at its `location`: the
		// engine does not promise to list them in that order.
		const uint32_t location = attrib.location;
		if (location >= vertex_format->attribs.size()) {
			vertex_format->attribs.resize(location + 1);
		}
		vertex_format->attribs[location] = state;

		print_line(vformat("Switch: attrib loc=%d buffer=%d offset=%d size=%d type=%d stride=%d",
				(int)attrib.location, (int)state.bufferId, (int)state.offset, (int)state.size, (int)state.type,
				(int)attrib.stride));
	}

	return VertexFormatID(vertex_format);
}

void RenderingDeviceDriverDeko3D::vertex_format_free(VertexFormatID p_vertex_format) {
	VertexFormatInfo *vertex_format = (VertexFormatInfo *)p_vertex_format.id;
	ERR_FAIL_NULL(vertex_format);
	vertex_format->~VertexFormatInfo();
	vertex_formats_allocator.free(vertex_format);
}

/******************/
/**** BARRIERS ****/
/******************/

void RenderingDeviceDriverDeko3D::command_pipeline_barrier(
		CommandBufferID p_cmd_buffer,
		BitField<PipelineStageBits> p_src_stages,
		BitField<PipelineStageBits> p_dst_stages,
		VectorView<MemoryAccessBarrier> p_memory_barriers,
		VectorView<BufferBarrier> p_buffer_barriers,
		VectorView<TextureBarrier> p_texture_barriers,
		VectorView<AccelerationStructureBarrier> p_acceleration_structure_barriers) {
	_trace_call("command_pipeline_barrier");
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	ERR_FAIL_NULL(cmd);
	// deko3d does NOT track cross-engine hazards by itself: without a barrier the copy engine can read an
	// image before the 3D engine's writes land, and sampling a freshly rendered texture sees nothing. A full
	// barrier is heavy but correct; narrowing it is an optimisation for later.
	if (p_texture_barriers.size() != 0) {
		dkCmdBufBarrier(cmd->cmd_buf, DkBarrier_Full, 0);
	} else if (p_buffer_barriers.size() != 0 || p_memory_barriers.size() != 0) {
		dkCmdBufBarrier(cmd->cmd_buf, DkBarrier_Primitives, 0);
	}
}

/****************/
/**** FENCES ****/
/****************/

RDD::FenceID RenderingDeviceDriverDeko3D::fence_create() {
	FenceInfo *fence = fences_allocator.alloc();
	memnew_placement(fence, FenceInfo);
	fence->fence = {};
	fence->signalled = false;
	return FenceID(fence);
}

Error RenderingDeviceDriverDeko3D::fence_wait(FenceID p_fence) {
	FenceInfo *fence = (FenceInfo *)p_fence.id;
	ERR_FAIL_NULL_V(fence, ERR_INVALID_PARAMETER);
	// A bounded wait turns a missed signal into a visible message instead of a permanent hang.
	if (dkFenceWait(&fence->fence, FENCE_TIMEOUT_NS) != 0) {
		WARN_PRINT_ONCE("Switch: fence wait timed out; the submission never signalled.");
	}
	return OK;
}

void RenderingDeviceDriverDeko3D::fence_free(FenceID p_fence) {
	FenceInfo *fence = (FenceInfo *)p_fence.id;
	ERR_FAIL_NULL(fence);
	fence->~FenceInfo();
	fences_allocator.free(fence);
}

/********************/
/**** SEMAPHORES ****/
/********************/

RDD::SemaphoreID RenderingDeviceDriverDeko3D::semaphore_create() {
	// deko3d has no semaphores: submissions are ordered by the single queue, so ordering is implicit.
	// A non-zero id is still required, as RenderingDevice treats 0 as a creation failure.
	return SemaphoreID((uint64_t)1);
}

void RenderingDeviceDriverDeko3D::semaphore_free(SemaphoreID p_semaphore) {
}

/****************/
/**** QUEUE ****/
/****************/

RDD::CommandQueueFamilyID RenderingDeviceDriverDeko3D::command_queue_family_get(BitField<CommandQueueFamilyBits> p_cmd_queue_family_bits, RenderingContextDriver::SurfaceID p_surface) {
	// There is a single graphics/compute/present family.
	return CommandQueueFamilyID((uint64_t)1);
}

RDD::CommandQueueID RenderingDeviceDriverDeko3D::command_queue_create(CommandQueueFamilyID p_cmd_queue_family, bool p_identify_as_main_queue) {
	return CommandQueueID((uint64_t)1);
}

Error RenderingDeviceDriverDeko3D::command_queue_execute_and_present(CommandQueueID p_cmd_queue, VectorView<SemaphoreID> p_wait_semaphores, VectorView<CommandBufferID> p_cmd_buffers, VectorView<SemaphoreID> p_cmd_semaphores, FenceID p_cmd_fence, VectorView<SwapChainID> p_swap_chains) {
	_trace_call("command_queue_execute_and_present");
	_check_queue_error();
	if (queue_in_error_state) {
		return OK; // Nothing can be submitted any more; keep running instead of throwing.
	}
	_release_deferred_frees();

	for (uint32_t i = 0; i < p_cmd_buffers.size(); i++) {
		CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffers[i]);
		ERR_CONTINUE(cmd == nullptr);
		DkCmdList list = dkCmdBufFinishList(cmd->cmd_buf);
		if (list != 0) {
			dkQueueSubmitCommands(queue, list);
		}
	}

	if (p_cmd_fence) {
		FenceInfo *fence = (FenceInfo *)p_cmd_fence.id;
		if (fence) {
			// Flushing is part of signalling: without it the GPU never runs these commands and
			// `fence_wait` blocks forever (which shows up as a silent hang, not an error).
			dkQueueSignalFence(queue, &fence->fence, true);
		}
	}

#ifdef DEBUG_ENABLED
	if (submit_count < 20 || (submit_count % 200) == 0) {
		print_line(vformat("Switch: submit #%d (%d buffer(s), %d swapchain(s), frame %d)",
				submit_count, (int)p_cmd_buffers.size(), (int)p_swap_chains.size(), (int)frames_drawn));
		if (submit_count >= 8 && submit_count <= 14) {
			for (uint32_t b = 0; b < p_cmd_buffers.size(); b++) {
				CommandBufferInfo *logged = cmd_buf_get(p_cmd_buffers[b]);
				if (logged == nullptr) {
					continue;
				}
				for (const String &op : logged->ops) {
					print_line(vformat("Switch:   op %s", op));
				}
			}
		}
	}
	submit_count++;
#endif

	for (uint32_t i = 0; i < p_swap_chains.size(); i++) {
		SwapChainInfo *swap_chain = (SwapChainInfo *)p_swap_chains[i].id;
		ERR_CONTINUE(swap_chain == nullptr);
		if (swap_chain->swapchain && swap_chain->pending_count > 0) {
			// Hand back the oldest acquired image: every acquire must be answered by a present, or the
			// next acquire blocks forever.
			const uint32_t slot = swap_chain->pending_slots[0];
			for (uint32_t i = 1; i < swap_chain->pending_count; i++) {
				swap_chain->pending_slots[i - 1] = swap_chain->pending_slots[i];
			}
			swap_chain->pending_count--;
#ifdef DEBUG_ENABLED
			if (present_count < 12 || (present_count % 200) == 0) {
				print_line(vformat("Switch: present #%d slot %d (%dx%d)", present_count, slot,
						swap_chain->width, swap_chain->height));
			}
			present_count++;
#endif
			if (true) {
				dkQueuePresentImage(queue, swap_chain->swapchain, (int)slot);
			}
#ifdef DEBUG_ENABLED
			if (swapchain_debug_budget > 0) {
				swapchain_debug_budget--;
				print_line(vformat("Switch: present slot %d (pending %d, presented %d)",
						(int)slot, (int)swap_chain->pending_count, (int)swap_chain->presented_count));
			}
#endif
			swap_chain->presented_count++;
			swap_chain->acquired = false;
		}
	}

	dkQueueSignalFence(queue, &last_submit_fence, true);
	has_submit_fence = true;
	dkQueueFlush(queue);
#ifdef DEBUG_ENABLED
#endif
#ifdef DEBUG_ENABLED
	// Poll the submission for a bounded time and report what happened to it: deko3d only reports a
	// fault at the next call that touches the queue, which makes the reported site misleading.
	if (submit_count < 16) {
		// Verify with a fence of our own: the engine does not pass one for every submission, and an
		// unverified submission looks like an instant success.
		DkFence probe = {};
		dkQueueSignalFence(queue, &probe, true);
		dkQueueFlush(queue);
		const uint64_t start = OS::get_singleton()->get_ticks_usec();
		const bool settled = dkFenceWait(&probe, 500000000) == 0;
		const bool errored = dkQueueIsInErrorState(queue);
		print_line(vformat("Switch: submit #%d settled=%d after %d us (queue error: %d)",
				(int)submit_count - 1, (int)settled, (int)(OS::get_singleton()->get_ticks_usec() - start), (int)errored));
		if (errored) {
			queue_in_error_state = true;
		}
	}
#endif
	return OK;
}

void RenderingDeviceDriverDeko3D::command_queue_free(CommandQueueID p_cmd_queue) {
	// Owned by the context driver.
}

/****************/
/**** POOL ****/
/****************/

RDD::CommandPoolID RenderingDeviceDriverDeko3D::command_pool_create(CommandQueueFamilyID p_cmd_queue_family, CommandBufferType p_cmd_buffer_type) {
	CommandPoolInfo *pool = command_pools_allocator.alloc();
	memnew_placement(pool, CommandPoolInfo);
	pool->type = p_cmd_buffer_type;
	return CommandPoolID(pool);
}

bool RenderingDeviceDriverDeko3D::command_pool_reset(CommandPoolID p_cmd_pool) {
	return true;
}

void RenderingDeviceDriverDeko3D::command_pool_free(CommandPoolID p_cmd_pool) {
	CommandPoolInfo *pool = (CommandPoolInfo *)p_cmd_pool.id;
	ERR_FAIL_NULL(pool);
	for (const CommandBufferID &command_buffer_id : pool->command_buffers) {
		CommandBufferInfo *cmd = cmd_buf_get(command_buffer_id);
		if (cmd == nullptr) {
			continue;
		}
		if (cmd->cmd_buf) {
			dkCmdBufDestroy(cmd->cmd_buf);
		}
		if (cmd->memblock) {
			dkMemBlockDestroy(cmd->memblock);
		}
		if (cmd->push_memblock) {
			dkMemBlockDestroy(cmd->push_memblock);
		}
		if (cmd->descriptor_memblock) {
			dkMemBlockDestroy(cmd->descriptor_memblock);
		}
		cmd->~CommandBufferInfo();
		command_buffers_allocator.free(cmd);
	}
	pool->~CommandPoolInfo();
	command_pools_allocator.free(pool);
}

/******************/
/**** BUFFER ****/
/******************/

RDD::CommandBufferID RenderingDeviceDriverDeko3D::command_buffer_create(CommandPoolID p_cmd_pool) {
	CommandPoolInfo *pool = (CommandPoolInfo *)p_cmd_pool.id;
	ERR_FAIL_NULL_V(pool, CommandBufferID());

	CommandBufferInfo *cmd = command_buffers_allocator.alloc();
	memnew_placement(cmd, CommandBufferInfo);
	cmd->pool = p_cmd_pool;
	cmd->is_compute = pool->type == COMMAND_BUFFER_TYPE_SECONDARY;

	cmd->memblock = _mem_block_create(COMMAND_MEMORY_SIZE, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
	ERR_FAIL_NULL_V(cmd->memblock, CommandBufferID());
	pool->command_buffers.push_back(CommandBufferID(cmd));

	DkCmdBufMaker maker;
	dkCmdBufMakerDefaults(&maker, device);
	cmd->cmd_buf = dkCmdBufCreate(&maker);
	dkCmdBufAddMemory(cmd->cmd_buf, cmd->memblock, 0, COMMAND_MEMORY_SIZE);

	return CommandBufferID(cmd);
}

bool RenderingDeviceDriverDeko3D::command_buffer_begin(CommandBufferID p_cmd_buffer) {
	_trace_call("command_buffer_begin");
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	ERR_FAIL_NULL_V(cmd, false);
	dkCmdBufClear(cmd->cmd_buf);
	cmd->ops.clear();
	cmd->descriptor_sets.clear();
	cmd->descriptor_offset = 0;
	cmd->descriptors_bound = false;
	cmd->push_offset = 0;
	cmd->push_fresh = true;
	current_cmd = cmd;

	return true;
}

bool RenderingDeviceDriverDeko3D::command_buffer_begin_secondary(CommandBufferID p_cmd_buffer, RenderPassID p_render_pass, uint32_t p_subpass, FramebufferID p_framebuffer) {
	return command_buffer_begin(p_cmd_buffer);
}

void RenderingDeviceDriverDeko3D::command_buffer_end(CommandBufferID p_cmd_buffer) {
	current_cmd = nullptr;
	_trace_call("command_buffer_end");
}

void RenderingDeviceDriverDeko3D::command_buffer_execute_secondary(CommandBufferID p_cmd_buffer, VectorView<CommandBufferID> p_secondary_cmd_buffers) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	ERR_FAIL_NULL(cmd);
	for (uint32_t i = 0; i < p_secondary_cmd_buffers.size(); i++) {
		CommandBufferInfo *secondary = cmd_buf_get(p_secondary_cmd_buffers[i]);
		if (secondary) {
			DkCmdList list = dkCmdBufFinishList(secondary->cmd_buf);
			if (list != 0) {
				dkCmdBufCallList(cmd->cmd_buf, list);
			}
		}
	}
}

/********************/
/**** SWAP CHAIN ****/
/********************/

RDD::SwapChainID RenderingDeviceDriverDeko3D::swap_chain_create(RenderingContextDriver::SurfaceID p_surface) {
	_trace_call("swap_chain_create");
	SwapChainInfo *swap_chain = swap_chains_allocator.alloc();
	memnew_placement(swap_chain, SwapChainInfo);
	swap_chain->surface = p_surface;
	swap_chain->render_pass = RenderPassID();
	return SwapChainID(swap_chain);
}

Error RenderingDeviceDriverDeko3D::swap_chain_resize(CommandQueueID p_cmd_queue, SwapChainID p_swap_chain, uint32_t p_desired_framebuffer_count) {
	_trace_call("swap_chain_resize");
	SwapChainInfo *swap_chain = (SwapChainInfo *)p_swap_chain.id;
	ERR_FAIL_NULL_V(swap_chain, ERR_INVALID_PARAMETER);

	_check_queue_error();
	if (queue_in_error_state) {
		return OK;
	}

	RenderingContextDriverDeko3D::Surface *surface = context_driver->surface_get(swap_chain->surface);
	ERR_FAIL_NULL_V(surface, ERR_INVALID_PARAMETER);

	swap_chain->width = surface->width;
	swap_chain->height = surface->height;

	// Everything tied to the previous size must go before the new images are created.
	if (swap_chain->swapchain) {
		if (!queue_in_error_state) {
			dkQueueWaitIdle(queue);
		}
		dkSwapchainDestroy(swap_chain->swapchain);
		swap_chain->swapchain = nullptr;
	}
	for (uint32_t i = 0; i < SwapChainInfo::IMAGE_COUNT; i++) {
		if (swap_chain->image_memory[i]) {
			dkMemBlockDestroy(swap_chain->image_memory[i]);
			swap_chain->image_memory[i] = nullptr;
		}
	}
	swap_chain->acquired = false;

	DkImageLayoutMaker layout_maker;
	dkImageLayoutMakerDefaults(&layout_maker, device);
	// No DkImageFlags_HwCompression: `dkQueuePresentImage` then has to run a decompression pass on
	// every present, which is the only GPU work an otherwise empty frame does.
	layout_maker.flags = DkImageFlags_UsageRender | DkImageFlags_UsagePresent;
	layout_maker.format = DkImageFormat_RGBA8_Unorm;
	layout_maker.dimensions[0] = swap_chain->width;
	layout_maker.dimensions[1] = swap_chain->height;
	dkImageLayoutInitialize(&swap_chain->image_layout, &layout_maker);
	swap_chain->format = DATA_FORMAT_R8G8B8A8_UNORM;

	const uint32_t image_size = Deko3DCommon::align_up((uint32_t)dkImageLayoutGetSize(&swap_chain->image_layout),
			MAX((uint32_t)dkImageLayoutGetAlignment(&swap_chain->image_layout), (uint32_t)DK_MEMBLOCK_ALIGNMENT));
	// One block per image: the scanout engine rejects images that share a block, and presenting the
	// second image of a shared block kills the queue with a GPU timeout.
	DkImage const *images[SwapChainInfo::IMAGE_COUNT] = {};
	for (uint32_t i = 0; i < SwapChainInfo::IMAGE_COUNT; i++) {
		swap_chain->image_memory[i] = _mem_block_create(image_size, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image);
		ERR_FAIL_NULL_V_MSG(swap_chain->image_memory[i], ERR_CANT_CREATE, "Switch: failed to allocate a swapchain image.");
		dkImageInitialize(&swap_chain->images[i], &swap_chain->image_layout, swap_chain->image_memory[i], 0);
		dkImageViewDefaults(&swap_chain->image_views[i], &swap_chain->images[i]);
		images[i] = &swap_chain->images[i];
	}

	DkSwapchainMaker maker;
	dkSwapchainMakerDefaults(&maker, device, surface->window, images, SwapChainInfo::IMAGE_COUNT);
	print_line(vformat("Switch: swapchain %dx%d, %d images of %d bytes each, window %s",
			(int)swap_chain->width, (int)swap_chain->height, (int)SwapChainInfo::IMAGE_COUNT,
			(int)image_size, surface->window != nullptr ? "ok" : "null"));
	print_line(vformat("Switch: swapchain layout alignment=%d size=%d block=%d",
			(int)dkImageLayoutGetAlignment(&swap_chain->image_layout),
			(int)dkImageLayoutGetSize(&swap_chain->image_layout),
			(int)(image_size * SwapChainInfo::IMAGE_COUNT)));
	swap_chain->swapchain = dkSwapchainCreate(&maker);
	ERR_FAIL_NULL_V_MSG(swap_chain->swapchain, ERR_CANT_CREATE, "Switch: failed to create the deko3d swapchain.");
	dkSwapchainSetSwapInterval(swap_chain->swapchain, surface->vsync_mode == DisplayServerEnums::VSyncMode::VSYNC_ENABLED ? 1 : 0);
	// The window flip is deliberately NOT applied now: with it, every frame that lands the right way up
	// ends up mirrored, which is what put a bottom-left rectangle where a top-left one belongs.

	return OK;
}

RDD::FramebufferID RenderingDeviceDriverDeko3D::swap_chain_acquire_framebuffer(CommandQueueID p_cmd_queue, SwapChainID p_swap_chain, bool &r_resize_required) {
	_trace_call("swap_chain_acquire_framebuffer");
	SwapChainInfo *swap_chain = (SwapChainInfo *)p_swap_chain.id;
	ERR_FAIL_NULL_V(swap_chain, FramebufferID());

	r_resize_required = false;
	if (swap_chain->swapchain == nullptr) {
		r_resize_required = true;
		return FramebufferID();
	}

	RenderingContextDriverDeko3D::Surface *surface = context_driver->surface_get(swap_chain->surface);
	ERR_FAIL_NULL_V(surface, FramebufferID());
	int32_t slot = -1;
	// The blocking libnx acquire waits for the compositor to release a buffer and for its fence. Both
	// deko3d acquire entry points dequeue without waiting for buffer availability, which starves when
	// the renderer runs ahead of presentation.
	const uint32_t acquire_result = switch_glue_window_acquire_image(surface->window, &slot);
	if (acquire_result != 0 || slot < 0) {
		WARN_PRINT_ONCE(vformat("Switch: failed to acquire a swapchain image (libnx result 0x%x); skipping this frame.", acquire_result));
		return FramebufferID();
	}
	swap_chain->current_slot = (uint32_t)slot;
	swap_chain->acquired = true;
	swap_chain->acquired_count++;

	if (swap_chain->pending_count < SwapChainInfo::MAX_PENDING) {
		swap_chain->pending_slots[swap_chain->pending_count++] = (uint32_t)slot;
	}

	// The framebuffer wraps the acquired image: it has no render target textures of its own, the render
	// pass binds `swap_chain->image_views[slot]` instead.
	FramebufferInfo *framebuffer = framebuffers_allocator.alloc();
	memnew_placement(framebuffer, FramebufferInfo);
	framebuffer->render_pass = swap_chain->render_pass;
	framebuffer->width = swap_chain->width;
	framebuffer->height = swap_chain->height;
	framebuffer->swap_chain = swap_chain;
	framebuffer->swapchain_slot = slot;
	return FramebufferID(framebuffer);
}

RDD::RenderPassID RenderingDeviceDriverDeko3D::swap_chain_get_render_pass(SwapChainID p_swap_chain) {
	SwapChainInfo *swap_chain = (SwapChainInfo *)p_swap_chain.id;
	ERR_FAIL_NULL_V(swap_chain, RenderPassID());
	if (!swap_chain->render_pass) {
		Attachment attachment;
		attachment.format = swap_chain->format;
		attachment.load_op = ATTACHMENT_LOAD_OP_CLEAR;
		attachment.store_op = ATTACHMENT_STORE_OP_STORE;
		attachment.samples = TEXTURE_SAMPLES_1;

		Subpass subpass;
		AttachmentReference reference;
		reference.attachment = 0;
		reference.layout = TEXTURE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		reference.aspect = TEXTURE_ASPECT_COLOR_BIT;
		subpass.color_references.push_back(reference);

		LocalVector<Attachment> attachments;
		attachments.push_back(attachment);
		LocalVector<Subpass> subpasses;
		subpasses.push_back(subpass);
		LocalVector<SubpassDependency> dependencies;

		swap_chain->render_pass = render_pass_create(attachments, subpasses, dependencies, 1, AttachmentReference());
	}
	return swap_chain->render_pass;
}

RDD::DataFormat RenderingDeviceDriverDeko3D::swap_chain_get_format(SwapChainID p_swap_chain) {
	return ((SwapChainInfo *)p_swap_chain.id)->format;
}

RDD::ColorSpace RenderingDeviceDriverDeko3D::swap_chain_get_color_space(SwapChainID p_swap_chain) {
	return COLOR_SPACE_REC709_NONLINEAR_SRGB;
}

bool RenderingDeviceDriverDeko3D::swap_chain_get_hdr_output_supported(SwapChainID p_swap_chain) {
	return false;
}

void RenderingDeviceDriverDeko3D::swap_chain_free(SwapChainID p_swap_chain) {
	SwapChainInfo *swap_chain = (SwapChainInfo *)p_swap_chain.id;
	ERR_FAIL_NULL(swap_chain);
	_check_queue_error();
	if (swap_chain->swapchain) {
		if (!queue_in_error_state) {
			dkQueueWaitIdle(queue);
		}
		dkSwapchainDestroy(swap_chain->swapchain);
	}
	for (uint32_t i = 0; i < SwapChainInfo::IMAGE_COUNT; i++) {
		if (swap_chain->image_memory[i]) {
			dkMemBlockDestroy(swap_chain->image_memory[i]);
		}
	}
	swap_chain->~SwapChainInfo();
	swap_chains_allocator.free(swap_chain);
}

/**********************/
/**** FRAMEBUFFER ****/
/**********************/

RDD::FramebufferID RenderingDeviceDriverDeko3D::framebuffer_create(RenderPassID p_render_pass, VectorView<TextureID> p_attachments, uint32_t p_width, uint32_t p_height) {
	_trace_call("framebuffer_create");
	FramebufferInfo *framebuffer = framebuffers_allocator.alloc();
	memnew_placement(framebuffer, FramebufferInfo);
	framebuffer->render_pass = p_render_pass;
	framebuffer->width = p_width;
	framebuffer->height = p_height;
	for (uint32_t i = 0; i < p_attachments.size(); i++) {
		framebuffer->attachments.push_back(p_attachments[i]);
	}
	return FramebufferID(framebuffer);
}

void RenderingDeviceDriverDeko3D::framebuffer_free(FramebufferID p_framebuffer) {
	FramebufferInfo *framebuffer = (FramebufferInfo *)p_framebuffer.id;
	ERR_FAIL_NULL(framebuffer);
	framebuffer->~FramebufferInfo();
	framebuffers_allocator.free(framebuffer);
}

/*****************/
/**** SHADER ****/
/*****************/

RDD::ShaderID RenderingDeviceDriverDeko3D::shader_create_from_container(const Ref<RenderingShaderContainer> &p_shader_container, const Vector<ImmutableSampler> &p_immutable_samplers) {
	_trace_call("shader_create_from_container");
	ERR_FAIL_COND_V(p_shader_container.is_null(), ShaderID());

	const RenderingShaderContainerDeko3D *container = Object::cast_to<RenderingShaderContainerDeko3D>(p_shader_container.ptr());
	ERR_FAIL_NULL_V_MSG(container, ShaderID(), "Switch: shader container is not in deko3d format (shaders must be baked at export time).");

	ShaderInfo *shader = shaders_allocator.alloc();
	memnew_placement(shader, ShaderInfo);
	shader->reflection = p_shader_container->get_shader_reflection();
	shader->binding_layout = container->binding_layout;
#ifdef DEBUG_ENABLED
	{
		static int layout_budget = 12;
		if (layout_budget > 0) {
			layout_budget--;
			print_line(vformat("Switch: shader layout: %d slot(s), %d sampler pair(s)",
					(int)shader->binding_layout.slots.size(), (int)shader->binding_layout.pairs.size()));
		}
	}
#endif
	shader->push_constant_size = shader->reflection.push_constant_size;

	const Vector<RenderingShaderContainer::Shader> &shaders = p_shader_container->shaders;
#ifdef DEBUG_ENABLED
	{
		static int container_budget = 6;
		if (container_budget > 0) {
			container_budget--;
			String ids;
			for (const RenderingShaderContainer::Shader &st : shaders) {
				ids += vformat("%d(%d) ", (int)st.shader_stage, (int)st.code_compressed_bytes.size());
			}
			print_line(vformat("Switch: container stages=%d [%s]", (int)shaders.size(), ids.strip_edges()));
		}
	}
#endif
	for (const RenderingShaderContainer::Shader &stage : shaders) {
		const PackedByteArray &code = stage.code_compressed_bytes;
		ERR_CONTINUE_MSG(code.is_empty(), "Switch: empty shader stage.");
		ERR_CONTINUE_MSG((uint32_t)code.size() < 4 || *(const uint32_t *)code.ptr() != RenderingShaderContainerDeko3D::DKSH_MAGIC,
				"Switch: shader stage payload is not a deko3d shader.");

		DkStage dk_stage = DkStage_Vertex;
		switch (stage.shader_stage) {
			case SHADER_STAGE_VERTEX:
				dk_stage = DkStage_Vertex;
				break;
			case SHADER_STAGE_FRAGMENT:
				dk_stage = DkStage_Fragment;
				break;
			case SHADER_STAGE_COMPUTE:
				dk_stage = DkStage_Compute;
				break;
			case SHADER_STAGE_TESSELATION_CONTROL:
				dk_stage = DkStage_TessCtrl;
				break;
			case SHADER_STAGE_TESSELATION_EVALUATION:
				dk_stage = DkStage_TessEval;
				break;
			default:
				continue;
		}

		// A stage payload is a `.dksh` file as produced by `uam`:
		//   DkshHeader{ magic, header_size, control_size, code_size, programs_offset, program_count }
		//   [control block of control_size bytes, starting at byte 0]
		//   [code of code_size bytes]
		const uint32_t *words = (const uint32_t *)code.ptr();
		const uint32_t control_size = words[2];
		const uint32_t code_size = words[3];
		ERR_CONTINUE_MSG(control_size < 24 || code_size == 0 || (uint32_t)code.size() < control_size + code_size,
				"Switch: malformed DKSH payload.");

		// deko3d copies the control block when the shader is initialized, so it only has to stay alive
		// during this call.
		LocalVector<uint8_t> control;
		control.resize(control_size);
		memcpy(control.ptr(), code.ptr(), control_size);

		ShaderInfo::Stage &shader_stage = shader->stages[stage.shader_stage];
		shader_stage.code_size = code_size;
		shader_stage.dk_stage = dk_stage;
#ifdef DEBUG_ENABLED
		static int shader_valid_budget = 20;
#endif
		// `dkShaderInitialize` only accepts code memory; the code must start on a
		// `DK_SHADER_CODE_ALIGNMENT` boundary and may not extend into the block's last
		// `DK_SHADER_CODE_UNUSABLE_SIZE` bytes.
		shader_stage.memblock = _mem_block_create(
				Deko3DCommon::align_up(code_size, DK_SHADER_CODE_ALIGNMENT) + DK_SHADER_CODE_UNUSABLE_SIZE,
				DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code);
		ERR_CONTINUE(shader_stage.memblock == nullptr);
		memcpy(dkMemBlockGetCpuAddr(shader_stage.memblock), code.ptr() + control_size, code_size);

		DkShaderMaker maker;
		dkShaderMakerDefaults(&maker, shader_stage.memblock, 0);
		maker.control = control.ptr();
		maker.programId = 0;
		dkShaderInitialize(&shader_stage.shader, &maker);
		shader_stage.valid = dkShaderIsValid(&shader_stage.shader);
#ifdef DEBUG_ENABLED
		{
			static int shader_valid_budget = 400;
			if (shader_valid_budget > 0) {
				shader_valid_budget--;
				print_line(vformat("Switch: shader stage %d valid=%d code=%d bytes control=%d",
						(int)stage.shader_stage, (int)shader_stage.valid, (int)code.size(), (int)control_size));
			}
		}
#endif
		if (shader_stage.valid) {
			shader->stage_mask |= 1u << dk_stage;
		}
	}

	ERR_FAIL_COND_V_MSG(shader->stage_mask == 0, ShaderID(), "Switch: the shader has no usable deko3d stage.");
	return ShaderID(shader);
}

void RenderingDeviceDriverDeko3D::shader_free(ShaderID p_shader) {
	ShaderInfo *shader = (ShaderInfo *)p_shader.id;
	ERR_FAIL_NULL(shader);
	shader_destroy_modules(p_shader);
	shader->~ShaderInfo();
	shaders_allocator.free(shader);
}

void RenderingDeviceDriverDeko3D::shader_destroy_modules(ShaderID p_shader) {
	ShaderInfo *shader = (ShaderInfo *)p_shader.id;
	ERR_FAIL_NULL(shader);
	for (uint32_t i = 0; i < 5; i++) {
		if (shader->stages[i].memblock) {
			dkMemBlockDestroy(shader->stages[i].memblock);
			shader->stages[i].memblock = nullptr;
		}
	}
}

/*********************/
/**** UNIFORM SET ****/
/*********************/

void RenderingDeviceDriverDeko3D::_bind_descriptor_arrays(CommandBufferInfo *p_cmd, UniformSetInfo *p_set) {
	constexpr uint32_t DESCRIPTOR_TABLE_COUNT = 2048;
	if (p_cmd->descriptor_memblock == nullptr) {
		p_cmd->descriptor_memblock = _mem_block_create(DESCRIPTOR_BLOCK_SIZE * DESCRIPTOR_TABLE_COUNT, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
		ERR_FAIL_NULL(p_cmd->descriptor_memblock);
	}
	if (!p_cmd->descriptors_bound) {
		if (p_cmd->descriptor_offset + DESCRIPTOR_BLOCK_SIZE > DESCRIPTOR_BLOCK_SIZE * DESCRIPTOR_TABLE_COUNT) {
			ERR_FAIL_MSG("Switch: command buffer exhausted its descriptor table arena.");
		}
		const uint32_t offset = p_cmd->descriptor_offset;
		p_cmd->descriptor_offset += DESCRIPTOR_BLOCK_SIZE;
		p_cmd->descriptor_gpu_addr = dkMemBlockGetGpuAddr(p_cmd->descriptor_memblock) + offset;
		p_cmd->descriptor_cpu_addr = (uint8_t *)dkMemBlockGetCpuAddr(p_cmd->descriptor_memblock) + offset;
		memset(p_cmd->descriptor_cpu_addr, 0, DESCRIPTOR_BLOCK_SIZE);
		p_cmd->descriptors_bound = true;
	}

	// Each draw gets a new table in the command buffer's arena. Multiple sets for that draw fill the same
	// table, while later draws cannot overwrite descriptors that earlier queued commands still reference.
	if (p_set->cpu_addr != nullptr) {
		const uint8_t *source = p_set->cpu_addr;
		for (const uint32_t slot : p_set->image_slots) {
			memcpy(p_cmd->descriptor_cpu_addr + slot * DESCRIPTOR_SIZE, source + slot * DESCRIPTOR_SIZE, DESCRIPTOR_SIZE);
			p_cmd->texture_mask |= 1u << slot;
		}
		const uint32_t sampler_base = MAX_TEXTURE_SLOTS * DESCRIPTOR_SIZE;
		for (const uint32_t slot : p_set->sampler_slots) {
			memcpy(p_cmd->descriptor_cpu_addr + sampler_base + slot * DESCRIPTOR_SIZE,
					source + sampler_base + slot * DESCRIPTOR_SIZE, DESCRIPTOR_SIZE);
			p_cmd->sampler_mask |= 1u << slot;
		}
	}

	// A combined sampler needs its sampler at the texture's own slot. Godot often keeps the texture in one
	// set and the samplers in another, so any texture slot still without a sampler borrows the first one
	// this draw bound.
	const uint32_t missing = p_cmd->texture_mask & ~p_cmd->sampler_mask;
	if (missing != 0 && p_cmd->sampler_mask != 0) {
		uint32_t donor = 0;
		for (uint32_t slot = 0; slot < MAX_SAMPLER_SLOTS; slot++) {
			if (p_cmd->sampler_mask & (1u << slot)) {
				donor = slot;
				break;
			}
		}
		// A known-good sampler, not "whichever the set happened to list first": Godot's canvas sets include
		// comparison samplers, and sampling a colour texture with one returns zero everywhere.
		if (!default_sampler_ready) {
			default_sampler_ready = true;
			dkSamplerDefaults(&default_sampler);
			// ClampToEdge, not the default Repeat: a uv that drifts outside [0,1] must land on a texel,
			// never on a transparent border.
			default_sampler.wrapMode[0] = DkWrapMode_ClampToEdge;
			default_sampler.wrapMode[1] = DkWrapMode_ClampToEdge;
			default_sampler.wrapMode[2] = DkWrapMode_ClampToEdge;
		}
		DkSamplerDescriptor default_desc;
		dkSamplerDescriptorInitialize(&default_desc, &default_sampler);
		const uint32_t sampler_base = MAX_TEXTURE_SLOTS * DESCRIPTOR_SIZE;
		for (uint32_t slot = 0; slot < MAX_TEXTURE_SLOTS; slot++) {
			if (missing & (1u << slot)) {
				memcpy(p_cmd->descriptor_cpu_addr + sampler_base + slot * DESCRIPTOR_SIZE, &default_desc, DESCRIPTOR_SIZE);
			}
		}
		(void)donor;
	}




	// The descriptor cache is only invalidated at flush boundaries, and the engine records a frame ahead of
	// what the GPU executes, so descriptors written this frame would be read from a stale cache: invalidate
	// them here, before they are bound.
	dkCmdBufBarrier(p_cmd->cmd_buf, DkBarrier_Full, DkInvalidateFlags_Descriptors);
	dkCmdBufBindImageDescriptorSet(p_cmd->cmd_buf, p_cmd->descriptor_gpu_addr, MAX_TEXTURE_SLOTS);
	dkCmdBufBindSamplerDescriptorSet(p_cmd->cmd_buf, p_cmd->descriptor_gpu_addr + MAX_TEXTURE_SLOTS * DESCRIPTOR_SIZE, MAX_SAMPLER_SLOTS);

	// Descriptor sets only provide the descriptor memory. The texture units also need resource handles,
	// which select one image descriptor and one sampler descriptor for each shader binding.
	DkResHandle handles[MAX_TEXTURE_SLOTS];
	for (uint32_t slot = 0; slot < MAX_TEXTURE_SLOTS; slot++) {
		handles[slot] = dkMakeTextureHandle(slot, slot);
	}
	dkCmdBufBindTextures(p_cmd->cmd_buf, DkStage_Vertex, 0, handles, MAX_TEXTURE_SLOTS);
	dkCmdBufBindTextures(p_cmd->cmd_buf, DkStage_Fragment, 0, handles, MAX_TEXTURE_SLOTS);
	dkCmdBufBindTextures(p_cmd->cmd_buf, DkStage_Compute, 0, handles, MAX_TEXTURE_SLOTS);
}

void RenderingDeviceDriverDeko3D::_bind_draw_descriptors(CommandBufferInfo *p_cmd) {
	p_cmd->texture_mask = 0;
	p_cmd->sampler_mask = 0;
	p_cmd->descriptors_bound = false;
	for (const UniformSetID &id : p_cmd->descriptor_sets) {
		UniformSetInfo *set = (UniformSetInfo *)id.id;
		if (set != nullptr) {
			_bind_descriptor_arrays(p_cmd, set);
		}
	}
}

uint32_t RenderingDeviceDriverDeko3D::_flat_slot(const ShaderInfo *p_shader, uint32_t p_set, uint32_t p_binding) {
	uint32_t slot = 0;
	if (p_shader != nullptr && p_shader->binding_layout.find_slot(p_set, p_binding, slot)) {
		return slot;
	}
	return UINT32_MAX;
}

RDD::UniformSetID RenderingDeviceDriverDeko3D::uniform_set_create(VectorView<BoundUniform> p_uniforms, ShaderID p_shader, uint32_t p_set_index, int p_linear_pool_index) {
	_trace_call("uniform_set_create");
	UniformSetInfo *uniform_set = uniform_sets_allocator.alloc();
	memnew_placement(uniform_set, UniformSetInfo);
	uniform_set->shader = p_shader;
	uniform_set->set_index = p_set_index;

	for (uint32_t uniform_index = 0; uniform_index < p_uniforms.size(); uniform_index++) {
		const BoundUniform &uniform = p_uniforms[uniform_index];
		uniform_set->uniforms.push_back(uniform);
	}

	ShaderInfo *shader = (ShaderInfo *)p_shader.id;
	ERR_FAIL_NULL_V_MSG(shader, UniformSetID(), "Switch: uniform set created without a shader.");

	uniform_set->memblock = _mem_block_create(DESCRIPTOR_BLOCK_SIZE, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
	if (uniform_set->memblock == nullptr) {
		ERR_FAIL_V_MSG(UniformSetID(), "Switch: could not allocate descriptor memory for a uniform set.");
	}
	uniform_set->gpu_addr = dkMemBlockGetGpuAddr(uniform_set->memblock);
	uniform_set->cpu_addr = (uint8_t *)dkMemBlockGetCpuAddr(uniform_set->memblock);
	memset(uniform_set->cpu_addr, 0, DESCRIPTOR_BLOCK_SIZE);
	uniform_set->descriptor_count = MAX_TEXTURE_SLOTS + MAX_SAMPLER_SLOTS;

	DkImageDescriptor *images = (DkImageDescriptor *)uniform_set->cpu_addr;
	DkSamplerDescriptor *samplers = (DkSamplerDescriptor *)(uniform_set->cpu_addr + MAX_TEXTURE_SLOTS * DESCRIPTOR_SIZE);

	for (uint32_t uniform_index = 0; uniform_index < p_uniforms.size(); uniform_index++) {
		const BoundUniform &uniform = p_uniforms[uniform_index];
		if (uniform.ids.is_empty() || uniform.immutable_sampler) {
			continue;
		}
		uint32_t slot = _flat_slot(shader, p_set_index, uniform.binding);
		if (slot == UINT32_MAX) {
			// A standalone sampler keeps no slot of its own in the shader: deko3d samples combined, so the
			// sampler is bound at the slot of the texture that uses it. Give it a free slot here and let
			// the draw-level bind move it there.
			if (uniform.type == UNIFORM_TYPE_SAMPLER && uniform_set->sampler_slots.size() < MAX_SAMPLER_SLOTS) {
				slot = (uint32_t)uniform_set->sampler_slots.size();
			} else {
#if DEBUG_ENABLED
				static int missing_budget = 8;
				if (missing_budget > 0) {
					missing_budget--;
					String have;
					for (const RenderingShaderContainerDeko3D::SlotBinding &b : shader->binding_layout.slots) {
						have += vformat("%d:%d->%d ", (int)b.set, (int)b.binding, (int)b.slot);
					}
					print_line(vformat("Switch: binding %d in set %d has no slot; map has [%s]",
							(int)uniform.binding, (int)p_set_index, have.strip_edges()));
				}
#endif
				continue;
			}
		}

		switch (uniform.type) {
			case UNIFORM_TYPE_TEXTURE:
			case UNIFORM_TYPE_TEXTURE_BUFFER: {
				if (slot >= MAX_TEXTURE_SLOTS) {
					break;
				}
				TextureInfo *texture = texture_get(TextureID(uniform.ids[0].id));
				if (texture == nullptr) {
					break;
				}
				dkImageDescriptorInitialize(&images[slot], texture->view_get(0, 0, false), false, false);
				uniform_set->image_slots.push_back(slot);

				// A texture declared as a combined sampler needs its sampler at the same slot.
				for (const RenderingShaderContainerDeko3D::SamplerPair &pair : shader->binding_layout.pairs) {
					if (pair.texture_set != p_set_index || pair.texture_binding != uniform.binding) {
						continue;
					}
					if (pair.sampler_set != p_set_index) {
						WARN_PRINT_ONCE("Switch: a sampler in another uniform set cannot be bound; the texture stays uncombined.");
						break;
					}
					for (uint32_t candidate_index = 0; candidate_index < p_uniforms.size(); candidate_index++) {
						const BoundUniform &candidate = p_uniforms[candidate_index];
						if (candidate.type == UNIFORM_TYPE_SAMPLER && candidate.binding == pair.sampler_binding && !candidate.ids.is_empty()) {
							SamplerInfo *sampler = sampler_get(SamplerID(candidate.ids[0].id));
							if (sampler != nullptr) {
								dkSamplerDescriptorInitialize(&samplers[slot], &sampler->sampler);
								uniform_set->sampler_slots.push_back(slot);
							}
						}
					}
					break;
				}
			} break;
			case UNIFORM_TYPE_SAMPLER_WITH_TEXTURE: {
				// A combined sampler carries both resources: `ids[2j]` is the sampler and `ids[2j+1]` the
				// texture, and deko3d wants them in the two descriptor arrays at the same slot.
				const uint32_t count = (uint32_t)uniform.ids.size() / 2;
				for (uint32_t j = 0; j < count; j++) {
					const uint32_t combined_slot = slot + j;
					if (combined_slot >= MAX_TEXTURE_SLOTS) {
						break;
					}
					TextureInfo *texture = texture_get(TextureID(uniform.ids[j * 2 + 1].id));
#ifdef DEBUG_ENABLED
					{
						static int combined_trace_budget = 24;
						if (combined_trace_budget > 0) {
							combined_trace_budget--;
							print_line(vformat("Switch: combined set=%d binding=%d slot=%d tex=%x %dx%d fmt=%d uploaded=%d",
									(int)p_set_index, (int)uniform.binding, (int)combined_slot,
									(uint64_t)(texture ? (uint64_t)texture : 0),
									texture ? (int)texture->width : 0, texture ? (int)texture->height : 0,
									texture ? (int)texture->format : -1,
									texture ? (int)(texture->memblock != nullptr) : 0));
						}
					}
#endif
					if (texture != nullptr) {
						dkImageDescriptorInitialize(&images[combined_slot], texture->view_get_all_layers(0), false, false);
						uniform_set->image_slots.push_back(combined_slot);
					}
					SamplerInfo *sampler = sampler_get(SamplerID(uniform.ids[j * 2].id));
					if (sampler != nullptr) {
						dkSamplerDescriptorInitialize(&samplers[combined_slot], &sampler->sampler);
						uniform_set->sampler_slots.push_back(combined_slot);
					}
				}
			} break;
			case UNIFORM_TYPE_SAMPLER: {
				if (slot >= MAX_SAMPLER_SLOTS) {
					break;
				}
				SamplerInfo *sampler = sampler_get(SamplerID(uniform.ids[0].id));
				if (sampler != nullptr) {
					dkSamplerDescriptorInitialize(&samplers[slot], &sampler->sampler);
					uniform_set->sampler_slots.push_back(slot);
				}
			} break;
			default:
				// Uniform and storage buffers are bound by GPU address at draw time.
				break;
		}
	}

#ifdef DEBUG_ENABLED
	if (uniform_set->image_slots.is_empty()) {
		static int empty_budget = 12;
		if (empty_budget > 0) {
			empty_budget--;
			String detail;
			for (uint32_t i = 0; i < p_uniforms.size(); i++) {
				const BoundUniform &u = p_uniforms[i];
				uint32_t flat = 0;
				const bool mapped = shader->binding_layout.find_slot(p_set_index, u.binding, flat);
				detail += vformat("[%d b=%d ids=%d mapped=%d slot=%d] ", (int)u.type, (int)u.binding,
						(int)u.ids.size(), (int)mapped, (int)flat);
			}
			print_line(vformat("Switch: set %d has no image slots: %d uniform(s) %s",
					(int)p_set_index, (int)p_uniforms.size(), detail.strip_edges()));
		}
	}
#endif
	// A texture whose sampler pair did not resolve still needs a sampler at its slot: bind the set's
	// samplers onto the textures in order, which matches Godot's one-texture-one-sampler sets.
	{
		uint32_t used = 0;
		for (const uint32_t texture_slot : uniform_set->image_slots) {
			bool already = false;
			for (const uint32_t sampler_slot : uniform_set->sampler_slots) {
				if (sampler_slot == texture_slot) {
					already = true;
					break;
				}
			}
			if (already) {
				continue;
			}
			for (uint32_t i = 0; i < p_uniforms.size(); i++) {
				if (used >= p_uniforms.size()) {
					break;
				}
				if (p_uniforms[i].type != UNIFORM_TYPE_SAMPLER || p_uniforms[i].ids.is_empty()) {
					continue;
				}
				used++;
				SamplerInfo *sampler = sampler_get(SamplerID(p_uniforms[i].ids[0].id));
				if (sampler == nullptr || texture_slot >= MAX_SAMPLER_SLOTS) {
					continue;
				}
				dkSamplerDescriptorInitialize(&samplers[texture_slot], &sampler->sampler);
				uniform_set->sampler_slots.push_back(texture_slot);
				break;
			}
		}
	}

	return UniformSetID(uniform_set);
}

void RenderingDeviceDriverDeko3D::uniform_set_free(UniformSetID p_uniform_set) {
	UniformSetInfo *uniform_set = (UniformSetInfo *)p_uniform_set.id;
	ERR_FAIL_NULL(uniform_set);
	if (uniform_set->memblock) {
		dkMemBlockDestroy(uniform_set->memblock);
	}
	uniform_set->~UniformSetInfo();
	uniform_sets_allocator.free(uniform_set);
}

uint32_t RenderingDeviceDriverDeko3D::uniform_sets_get_dynamic_offsets(VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count) const {
	return 0;
}

/******************/
/**** TRANSFER ****/
/******************/

void RenderingDeviceDriverDeko3D::command_clear_buffer(CommandBufferID p_cmd_buffer, BufferID p_buffer, uint64_t p_offset, uint64_t p_size) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	BufferInfo *buffer = buffer_get(p_buffer);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(buffer);
	// The 2D engine cannot clear; a zeroed staging copy is used instead.
	uint8_t *dst = (uint8_t *)dkMemBlockGetCpuAddr(buffer->memblock);
	ERR_FAIL_NULL(dst);
	memset(dst + p_offset, 0, (size_t)p_size);
	dkMemBlockFlushCpuCache(buffer->memblock, (uint32_t)p_offset, (uint32_t)p_size);
}

void RenderingDeviceDriverDeko3D::command_copy_buffer(CommandBufferID p_cmd_buffer, BufferID p_src_buffer, BufferID p_dst_buffer, VectorView<BufferCopyRegion> p_regions) {
	_trace_call("command_copy_buffer");
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	BufferInfo *src = buffer_get(p_src_buffer);
	BufferInfo *dst = buffer_get(p_dst_buffer);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(src);
	ERR_FAIL_NULL(dst);
	for (uint32_t region_index = 0; region_index < p_regions.size(); region_index++) {
		const BufferCopyRegion &region = p_regions[region_index];
		const uint32_t size = Deko3DCommon::align_up((uint32_t)region.size, 16);
		const bool skipped = false;
#ifdef DEBUG_ENABLED
		{
			static int copy_budget = 60;
			if (copy_budget > 0) {
				copy_budget--;
				const uint64_t src_addr = src->gpu_addr + region.src_offset;
				const uint64_t dst_addr = dst->gpu_addr + region.dst_offset;
				print_line(vformat("Switch: copybuf src=0x%08x dst=0x%08x size=%d srcsize=%d dstsize=%d dyn=%d cpu=%d srcoff=%d dstoff=%d skipped=%d",
						(uint32_t)src_addr, (uint32_t)dst_addr, (int)region.size,
						(int)src->size, (int)dst->size, (int)dst->dynamic,
						(int)(dst->cpu_addr != nullptr), (int)region.src_offset, (int)region.dst_offset,
						(int)skipped));
			}
		}
#endif
		// The copy engine moves whole 16-byte units and reports anything else as a GPU timeout, never as
		// an argument error, so the size is always padded. Padding past the buffer's own size is harmless:
		// the allocation behind it is a whole number of 4 KB blocks.
		const uint64_t block_size = Deko3DCommon::align_up(dst->size, (uint64_t)DK_MEMBLOCK_ALIGNMENT);
		if (skipped) {
			continue;
		}
		if (region.dst_offset + size > block_size) {
			ERR_PRINT_ONCE("Switch: a buffer copy would leave its allocation; the copy is skipped.");
			continue;
		}
		// A dynamic buffer is a per-frame ring: the engine uploads into this frame's slice, and the vertex and
		// index bindings read that same slice.
		const uint64_t dst_ring = dst->dynamic ? (uint64_t)dst->frame_idx * dst->size : 0;
		dkCmdBufCopyBuffer(cmd->cmd_buf, src->gpu_addr + region.src_offset, dst->gpu_addr + dst_ring + region.dst_offset, size);
	}
}

void RenderingDeviceDriverDeko3D::command_copy_texture(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, VectorView<TextureCopyRegion> p_regions) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	TextureInfo *src = texture_get(p_src_texture);
	TextureInfo *dst = texture_get(p_dst_texture);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(src);
	ERR_FAIL_NULL(dst);

	for (uint32_t region_index = 0; region_index < p_regions.size(); region_index++) {
		const TextureCopyRegion &region = p_regions[region_index];
		DkImageView *src_view = src->view_get(region.src_subresources.mipmap, region.src_subresources.base_layer);
		DkImageView *dst_view = dst->view_get(region.dst_subresources.mipmap, region.dst_subresources.base_layer);
		DkImageRect src_rect = { (uint32_t)region.src_offset.x, (uint32_t)region.src_offset.y, (uint32_t)region.src_offset.z,
			(uint32_t)region.size.x, (uint32_t)region.size.y, (uint32_t)region.size.z };
		DkImageRect dst_rect = { (uint32_t)region.dst_offset.x, (uint32_t)region.dst_offset.y, (uint32_t)region.dst_offset.z,
			(uint32_t)region.size.x, (uint32_t)region.size.y, (uint32_t)region.size.z };
		dkCmdBufCopyImage(cmd->cmd_buf, src_view, &src_rect, dst_view, &dst_rect, 0);
	}
}

void RenderingDeviceDriverDeko3D::command_resolve_texture(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, uint32_t p_src_layer, uint32_t p_src_mipmap, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, uint32_t p_dst_layer, uint32_t p_dst_mipmap) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	TextureInfo *src = texture_get(p_src_texture);
	TextureInfo *dst = texture_get(p_dst_texture);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(src);
	ERR_FAIL_NULL(dst);
	dkCmdBufResolveImage(cmd->cmd_buf, src->view_get(p_src_mipmap, p_src_layer), dst->view_get(p_dst_mipmap, p_dst_layer));
}

void RenderingDeviceDriverDeko3D::command_clear_color_texture(CommandBufferID p_cmd_buffer, TextureID p_texture, TextureLayout p_texture_layout, const Color &p_color, const TextureSubresourceRange &p_subresources) {
	_trace_call("command_clear_color_texture");
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	TextureInfo *texture = texture_get(p_texture);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(texture);

	const uint32_t layer_count = p_subresources.layer_count != 0 ? p_subresources.layer_count : 1;
	const uint32_t mipmap_count = p_subresources.mipmap_count != 0 ? p_subresources.mipmap_count : 1;
	for (uint32_t layer = 0; layer < layer_count; layer++) {
		for (uint32_t mipmap = 0; mipmap < mipmap_count; mipmap++) {
			DkImageView *view = texture->view_get(p_subresources.base_mipmap + mipmap, p_subresources.base_layer + layer, true);
#ifdef DEBUG_ENABLED
			if (clear_trace_budget > 0) {
				clear_trace_budget--;
				print_line(vformat("Switch: clear colour tex %s type=%d mip=%d layer=%d colour=(%.2f,%.2f,%.2f,%.2f)",
						FORMAT_NAMES[texture->format], (int)texture->type,
						p_subresources.base_mipmap + mipmap, p_subresources.base_layer + layer,
						p_color.r, p_color.g, p_color.b, p_color.a));
			}
#endif
			_record_op(cmd, vformat("clear_color %s mip%d layer%d", FORMAT_NAMES[texture->format], p_subresources.base_mipmap + mipmap, p_subresources.base_layer + layer));
			dkCmdBufBindRenderTarget(cmd->cmd_buf, view, nullptr);
			dkCmdBufClearColorFloat(cmd->cmd_buf, 0, 0xf, p_color.r, p_color.g, p_color.b, p_color.a);
		}
	}
}

void RenderingDeviceDriverDeko3D::command_clear_depth_stencil_texture(CommandBufferID p_cmd_buffer, TextureID p_texture, TextureLayout p_texture_layout, float p_depth, uint8_t p_stencil, const TextureSubresourceRange &p_subresources) {
	_trace_call("command_clear_depth_stencil_texture");
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	TextureInfo *texture = texture_get(p_texture);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(texture);
	_record_op(cmd, vformat("clear_depth %s", FORMAT_NAMES[texture->format]));
	DkImageView *view = texture->view_get(p_subresources.base_mipmap, p_subresources.base_layer, true);
	dkCmdBufBindRenderTarget(cmd->cmd_buf, nullptr, view);
	dkCmdBufClearDepthStencil(cmd->cmd_buf, true, p_depth, 0xff, p_stencil);
}

void RenderingDeviceDriverDeko3D::command_copy_buffer_to_texture(CommandBufferID p_cmd_buffer, BufferID p_src_buffer, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, VectorView<BufferTextureCopyRegion> p_regions) {
	_trace_call("command_copy_buffer_to_texture");
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	BufferInfo *buffer = buffer_get(p_src_buffer);
	TextureInfo *texture = texture_get(p_dst_texture);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(buffer);
	ERR_FAIL_NULL(texture);


	for (uint32_t region_index = 0; region_index < p_regions.size(); region_index++) {
		const BufferTextureCopyRegion &region = p_regions[region_index];
		if (texture->type == TEXTURE_TYPE_3D) {
			// The 2D copy engine cannot write 3D images (there is no per-slice view it would accept),
			// and issuing the copy anyway faults the queue. 3D uploads need a compute pass; until that
			// exists they are skipped so start-up doesn't kill the GPU.
			WARN_PRINT_ONCE("Switch: skipping 3D texture uploads (needs a compute copy path).");
			return;
		}


		DkCopyBuf copy;
		copy.addr = buffer->gpu_addr + region.buffer_offset;
		const uint32_t copy_width = (uint32_t)region.texture_region_size.x;
		// DkCopyBuf describes a linear buffer in bytes: rowLength goes directly to the copy engine's
		// PitchIn register. Godot has already padded each staging row to our reported pitch step.
		copy.rowLength = region.row_pitch != 0 ? (uint32_t)region.row_pitch : copy_width * texture->bytes_per_pixel;
		copy.imageHeight = (uint32_t)region.texture_region_size.y;

		DkImageView *view = texture->view_get(region.texture_subresource.mipmap, region.texture_subresource.layer);
		DkImageRect rect = { (uint32_t)region.texture_offset.x, (uint32_t)region.texture_offset.y, (uint32_t)region.texture_offset.z,
			(uint32_t)region.texture_region_size.x, (uint32_t)region.texture_region_size.y, (uint32_t)region.texture_region_size.z };
#ifdef DEBUG_ENABLED
		if (upload_trace_budget > 0) {
			upload_trace_budget--;
			print_line(vformat("Switch: upload %s type=%d mip=%d layer=%d rect=(%d,%d,%d %dx%dx%d) rowLength=%d imageHeight=%d buf_off=%d/%d bytes=%d bpp=%d tex=%dx%dx%d mips=%d",
					FORMAT_NAMES[texture->format], (int)texture->type,
					region.texture_subresource.mipmap, region.texture_subresource.layer,
					rect.x, rect.y, rect.z, rect.width, rect.height, rect.depth,
					copy.rowLength, copy.imageHeight, (int)region.buffer_offset, (int)buffer->size,
					(int)((uint64_t)copy.rowLength * texture->bytes_per_pixel * copy.imageHeight), texture->bytes_per_pixel,
					texture->width, texture->height, texture->depth, texture->mipmaps));
		}
#endif
#ifdef DEBUG_ENABLED
		{
			static int detail_budget = 300;
			if (detail_budget > 0) {
				detail_budget--;
				print_line(vformat("Switch: copy dst dims=%dx%dx%d mips=%d bpp=%d layout=%d/%d | addr_off=%d row=%d h=%d rect=%d,%d,%d %dx%dx%d",
						(int)texture->width, (int)texture->height, (int)texture->depth,
						(int)texture->mipmaps, (int)texture->bytes_per_pixel, (int)dkImageLayoutGetSize(&texture->layout), (int)dkImageLayoutGetAlignment(&texture->layout), (int)region.buffer_offset,
						(int)copy.rowLength, (int)copy.imageHeight, rect.x, rect.y, rect.z, rect.width, rect.height, rect.depth));
			}
		}
#endif
		_record_op(cmd, vformat("copy_buffer_to_image %s %dx%d mip%d layer%d bufoff%d row%d", FORMAT_NAMES[texture->format], rect.width, rect.height, (int)region.texture_subresource.mipmap, (int)region.texture_subresource.layer, (int)region.buffer_offset, copy.rowLength));

		dkCmdBufCopyBufferToImage(cmd->cmd_buf, &copy, view, &rect, 0);
		// deko3d only invalidates the image cache at flush boundaries, so a texture uploaded and sampled
		// within the same batch would read stale memory: make the copy visible to the texture unit here.
		dkCmdBufBarrier(cmd->cmd_buf, DkBarrier_Full,
				DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache | DkInvalidateFlags_Descriptors);
	}
}

void RenderingDeviceDriverDeko3D::command_copy_texture_to_buffer(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, BufferID p_dst_buffer, VectorView<BufferTextureCopyRegion> p_regions) {
	_trace_call("command_copy_texture_to_buffer");
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	TextureInfo *texture = texture_get(p_src_texture);
	BufferInfo *buffer = buffer_get(p_dst_buffer);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(texture);
	ERR_FAIL_NULL(buffer);


	for (uint32_t region_index = 0; region_index < p_regions.size(); region_index++) {
		const BufferTextureCopyRegion &region = p_regions[region_index];
		if (texture->type == TEXTURE_TYPE_3D) {
			// The 2D copy engine cannot write 3D images (there is no per-slice view it would accept),
			// and issuing the copy anyway faults the queue. 3D uploads need a compute pass; until that
			// exists they are skipped so start-up doesn't kill the GPU.
			WARN_PRINT_ONCE("Switch: skipping 3D texture uploads (needs a compute copy path).");
			return;
		}


		DkCopyBuf copy;
		copy.addr = buffer->gpu_addr + region.buffer_offset;
		copy.rowLength = region.row_pitch != 0 && texture->bytes_per_pixel != 0
				? (uint32_t)(region.row_pitch / texture->bytes_per_pixel)
				: (uint32_t)region.texture_region_size.x;
		copy.imageHeight = (uint32_t)region.texture_region_size.y;

		DkImageView *view = texture->view_get(region.texture_subresource.mipmap, region.texture_subresource.layer);
		DkImageRect rect = { (uint32_t)region.texture_offset.x, (uint32_t)region.texture_offset.y, (uint32_t)region.texture_offset.z,
			(uint32_t)region.texture_region_size.x, (uint32_t)region.texture_region_size.y, (uint32_t)region.texture_region_size.z };
		dkCmdBufCopyImageToBuffer(cmd->cmd_buf, view, &rect, &copy, 0);
	}
}

/*******************/
/**** RENDERING ****/
/*******************/

RDD::RenderPassID RenderingDeviceDriverDeko3D::render_pass_create(VectorView<Attachment> p_attachments, VectorView<Subpass> p_subpasses, VectorView<SubpassDependency> p_subpass_dependencies, uint32_t p_view_count, AttachmentReference p_fragment_density_map_attachment) {
	_trace_call("render_pass_create");
	RenderPassInfo *render_pass = render_passes_allocator.alloc();
	memnew_placement(render_pass, RenderPassInfo);

	for (uint32_t attachment_index = 0; attachment_index < p_attachments.size(); attachment_index++) {
		const Attachment &attachment = p_attachments[attachment_index];
		RenderPassInfo::Attachment info;
		info.format = attachment.format;
		info.samples = attachment.samples;
		info.load_op = attachment.load_op;
		info.store_op = attachment.store_op;
		info.stencil_load_op = attachment.stencil_load_op;
		info.stencil_store_op = attachment.stencil_store_op;
		info.is_depth = Deko3DCommon::is_depth_format(attachment.format);
		render_pass->attachments.push_back(info);
	}
	for (uint32_t subpass_index = 0; subpass_index < p_subpasses.size(); subpass_index++) {
		const Subpass &subpass = p_subpasses[subpass_index];
		render_pass->subpasses.push_back(subpass);
	}

	return RenderPassID(render_pass);
}

void RenderingDeviceDriverDeko3D::render_pass_free(RenderPassID p_render_pass) {
	RenderPassInfo *render_pass = (RenderPassInfo *)p_render_pass.id;
	ERR_FAIL_NULL(render_pass);
	render_pass->~RenderPassInfo();
	render_passes_allocator.free(render_pass);
}

void RenderingDeviceDriverDeko3D::_set_viewport_scissor(CommandBufferInfo *p_cmd, const Rect2i &p_rect, uint32_t p_width, uint32_t p_height) {
	// An empty rect means the whole framebuffer; deko3d's default viewport is not the target's size, so
	// it always has to be established or the pass produces no fragments at all.
	Rect2i rect = p_rect;
	if (rect.size.width <= 0 || rect.size.height <= 0) {
		rect = Rect2i(0, 0, (int)p_width, (int)p_height);
	}
	DkViewport viewport = { (float)rect.position.x, (float)rect.position.y, (float)rect.size.width, (float)rect.size.height, 0.0f, 1.0f };
	dkCmdBufSetViewports(p_cmd->cmd_buf, 0, &viewport, 1);
	DkScissor scissor = { (uint32_t)rect.position.x, (uint32_t)rect.position.y, (uint32_t)MAX(rect.size.width, 0), (uint32_t)MAX(rect.size.height, 0) };
	dkCmdBufSetScissors(p_cmd->cmd_buf, 0, &scissor, 1);
#ifdef DEBUG_ENABLED
	if (draw_debug_budget > 0) {
		print_line(vformat("Switch: viewport rect=(%d,%d %dx%d) of %dx%d",
				rect.position.x, rect.position.y, rect.size.width, rect.size.height, (int)p_width, (int)p_height));
	}
#endif
}

void RenderingDeviceDriverDeko3D::command_begin_render_pass(CommandBufferID p_cmd_buffer, RenderPassID p_render_pass, FramebufferID p_framebuffer, CommandBufferType p_cmd_buffer_type, const Rect2i &p_rect, VectorView<RenderPassClearValue> p_clear_values) {
	_trace_call("command_begin_render_pass");
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	FramebufferInfo *framebuffer = (FramebufferInfo *)p_framebuffer.id;
	RenderPassInfo *render_pass = (RenderPassInfo *)p_render_pass.id;
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(framebuffer);
	ERR_FAIL_NULL(render_pass);

	cmd->current_framebuffer = framebuffer;

	_record_op(cmd, framebuffer->swap_chain ? "begin_render_pass swapchain" : "begin_render_pass textures");
#ifdef DEBUG_ENABLED
	if (draw_debug_budget > 0) {
		print_line(vformat("Switch: render pass begin attachments=%d fb=%dx%d swapchain=%d target=%x",
				(int)render_pass->attachments.size(),
				(int)framebuffer->width, (int)framebuffer->height, (int)(framebuffer->swap_chain != nullptr),
				(uint64_t)(framebuffer->attachments.is_empty() ? 0 : framebuffer->attachments[0].id)));
	}
#endif
	if (framebuffer->swap_chain != nullptr && framebuffer->swapchain_slot >= 0) {
		const int bind_slot = framebuffer->swapchain_slot;
		DkImageView *color_view = &framebuffer->swap_chain->image_views[bind_slot];
		dkCmdBufBindRenderTarget(cmd->cmd_buf, color_view, nullptr);

		for (uint32_t i = 0; i < render_pass->attachments.size() && i < p_clear_values.size(); i++) {
			if (render_pass->attachments[i].is_depth || render_pass->attachments[i].load_op != ATTACHMENT_LOAD_OP_CLEAR) {
				continue;
			}
			dkCmdBufClearColorFloat(cmd->cmd_buf, i, 0xf, p_clear_values[i].color.r, p_clear_values[i].color.g,
					p_clear_values[i].color.b, p_clear_values[i].color.a);
		}
		_set_viewport_scissor(cmd, p_rect, framebuffer->width, framebuffer->height);
		return;
	}

	DkImageView *color_view = nullptr;
	DkImageView *depth_view = nullptr;
	uint32_t color_index = 0;
	for (const TextureID &attachment : framebuffer->attachments) {
		TextureInfo *texture = texture_get(attachment);
		ERR_CONTINUE(texture == nullptr);
		const bool is_depth = color_index < render_pass->attachments.size() && render_pass->attachments[color_index].is_depth;
		if (is_depth) {
			depth_view = texture->view_get(0, 0);
		} else {
			if (color_view == nullptr) {
				color_view = texture->view_get(0, 0);
			}
			color_index++;
		}
	}
	dkCmdBufBindRenderTarget(cmd->cmd_buf, color_view, depth_view);

	for (uint32_t i = 0; i < render_pass->attachments.size(); i++) {
		const RenderPassInfo::Attachment &attachment = render_pass->attachments[i];
		if (attachment.load_op != ATTACHMENT_LOAD_OP_CLEAR) {
			continue;
		}
		if (i >= p_clear_values.size()) {
			continue;
		}
		if (attachment.is_depth) {
			dkCmdBufClearDepthStencil(cmd->cmd_buf, true, p_clear_values[i].depth, 0xff, (uint8_t)p_clear_values[i].stencil);
		} else {
			dkCmdBufClearColorFloat(cmd->cmd_buf, i, 0xf, p_clear_values[i].color.r, p_clear_values[i].color.g, p_clear_values[i].color.b, p_clear_values[i].color.a);
		}
	}

	// After the engine's clears, before its draws: yellow on screen then means the composite samples this
	// target and the draws add nothing to it.
	_set_viewport_scissor(cmd, p_rect, framebuffer->width, framebuffer->height);
}

void RenderingDeviceDriverDeko3D::command_end_render_pass(CommandBufferID p_cmd_buffer) {
	_trace_call("command_end_render_pass");
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	ERR_FAIL_NULL(cmd);

	// deko3d ends a pass implicitly when the next render target is bound; there is no explicit end.
	cmd->current_framebuffer = nullptr;
}

void RenderingDeviceDriverDeko3D::command_render_set_viewport(CommandBufferID p_cmd_buffer, VectorView<Rect2i> p_viewports) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	ERR_FAIL_NULL(cmd);
	for (uint32_t i = 0; i < p_viewports.size(); i++) {
		DkViewport viewport = { (float)p_viewports[i].position.x, (float)p_viewports[i].position.y,
			(float)p_viewports[i].size.width, (float)p_viewports[i].size.height, 0.0f, 1.0f };
		dkCmdBufSetViewports(cmd->cmd_buf, i, &viewport, 1);
	}
}

void RenderingDeviceDriverDeko3D::command_render_set_scissor(CommandBufferID p_cmd_buffer, VectorView<Rect2i> p_scissors) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	ERR_FAIL_NULL(cmd);
	for (uint32_t i = 0; i < p_scissors.size(); i++) {
		DkScissor scissor = { (uint32_t)p_scissors[i].position.x, (uint32_t)p_scissors[i].position.y,
			(uint32_t)p_scissors[i].size.width, (uint32_t)p_scissors[i].size.height };
		dkCmdBufSetScissors(cmd->cmd_buf, i, &scissor, 1);
	}
}

void RenderingDeviceDriverDeko3D::command_render_clear_attachments(CommandBufferID p_cmd_buffer, VectorView<AttachmentClear> p_attachment_clears, VectorView<Rect2i> p_rects) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	ERR_FAIL_NULL(cmd);
	for (uint32_t clear_index = 0; clear_index < p_attachment_clears.size(); clear_index++) {
		const AttachmentClear &clear = p_attachment_clears[clear_index];
		if (clear.aspect.has_flag(TEXTURE_ASPECT_DEPTH_BIT) || clear.aspect.has_flag(TEXTURE_ASPECT_STENCIL_BIT)) {
			dkCmdBufClearDepthStencil(cmd->cmd_buf, true, clear.value.depth, 0xff, (uint8_t)clear.value.stencil);
		} else {
			dkCmdBufClearColorFloat(cmd->cmd_buf, clear.color_attachment, 0xf,
					clear.value.color.r, clear.value.color.g, clear.value.color.b, clear.value.color.a);
		}
	}
}

void RenderingDeviceDriverDeko3D::command_bind_render_pipeline(CommandBufferID p_cmd_buffer, PipelineID p_pipeline) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	PipelineInfo *pipeline = (PipelineInfo *)p_pipeline.id;
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(pipeline);

	cmd->current_pipeline = pipeline;
	// A draw's descriptor state starts here: the sets that follow accumulate into these masks.
	cmd->texture_mask = 0;
	cmd->sampler_mask = 0;
	cmd->push_fresh = true;

	ShaderInfo *shader = (ShaderInfo *)pipeline->shader.id;
	uint32_t bound_shader_count = 0;
	if (shader) {
		DkShader const *shaders[2] = { nullptr, nullptr };
		uint32_t count = 0;
		for (uint32_t i = 0; i < 5 && count < 2; i++) {
			if (shader->stages[i].valid) {
				shaders[count++] = &shader->stages[i].shader;
			}
		}
		if (count > 0) {
			dkCmdBufBindShaders(cmd->cmd_buf, shader->stage_mask, shaders, count);
		}
		bound_shader_count = count;
		pipeline->has_shaders = shader->stage_mask != 0;
	}

	dkCmdBufBindRasterizerState(cmd->cmd_buf, &pipeline->rasterizer_state);
	dkCmdBufBindMultisampleState(cmd->cmd_buf, &pipeline->multisample_state);
	dkCmdBufBindColorState(cmd->cmd_buf, &pipeline->color_state);
	dkCmdBufBindColorWriteState(cmd->cmd_buf, &pipeline->color_write_state);
	dkCmdBufBindDepthStencilState(cmd->cmd_buf, &pipeline->depth_stencil_state);
	if (!pipeline->blend_states.is_empty()) {
		dkCmdBufBindBlendStates(cmd->cmd_buf, 0, pipeline->blend_states.ptr(), (uint32_t)pipeline->blend_states.size());
	}

	VertexFormatInfo *vertex_format = (VertexFormatInfo *)pipeline->vertex_format.id;
#ifdef DEBUG_ENABLED
	if (pipeline_debug_budget > 0) {
		pipeline_debug_budget--;
		print_line(vformat("Switch: bind pipeline vs_code=%d stage_mask=%d shaders=%d attribs=%d vtxbuffers=%d vertex_format=%d cull=%d front=%d depthtest=%d depthwrite=%d blendmask=%x writes=%x",
				(int)(shader != nullptr ? shader->stages[0].code_size : 0),
				(int)(shader ? shader->stage_mask : 0), (int)bound_shader_count,
				(int)(vertex_format ? vertex_format->attribs.size() : 0),
				(int)(vertex_format ? vertex_format->buffers.size() : 0),
				(int)(vertex_format != nullptr),
				(int)pipeline->rasterizer_state.cullMode, (int)pipeline->rasterizer_state.frontFace,
				(int)pipeline->depth_stencil_state.depthTestEnable, (int)pipeline->depth_stencil_state.depthWriteEnable,
				(unsigned)pipeline->color_state.blendEnableMask, (unsigned)pipeline->color_write_state.masks));
	}
#endif
	if (vertex_format) {
		if (!vertex_format->attribs.is_empty()) {
			dkCmdBufBindVtxAttribState(cmd->cmd_buf, vertex_format->attribs.ptr(), (uint32_t)vertex_format->attribs.size());
		}
		if (!vertex_format->buffers.is_empty()) {
			dkCmdBufBindVtxBufferState(cmd->cmd_buf, vertex_format->buffers.ptr(), (uint32_t)vertex_format->buffers.size());
		}
	}
}

void RenderingDeviceDriverDeko3D::command_bind_render_uniform_sets(CommandBufferID p_cmd_buffer, VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	ERR_FAIL_NULL(cmd);

	// Uniform and storage buffers are bound by GPU address; textures and samplers go through the command
	// buffer's descriptor arrays. Both use the flat slots the baker assigned.
	ShaderInfo *shader = (ShaderInfo *)p_shader.id;
#ifdef DEBUG_ENABLED
	static int bind_trace_budget = 40;
	if (bind_trace_budget > 0) {
		bind_trace_budget--;
		uint32_t images = 0, samplers = 0;
		for (uint32_t i = 0; i < p_uniform_sets.size(); i++) {
			UniformSetInfo *traced = (UniformSetInfo *)p_uniform_sets[i].id;
			if (traced) {
				images += (uint32_t)traced->image_slots.size();
				samplers += (uint32_t)traced->sampler_slots.size();
			}
		}
		print_line(vformat("Switch: bind sets=%d (images=%d samplers=%d) first_set=%d",
				(int)p_uniform_sets.size(), (int)images, (int)samplers, (int)p_first_set_index));
	}
#endif
	for (uint32_t i = 0; i < p_uniform_sets.size(); i++) {
		const uint32_t set_index = p_first_set_index + i;
		if (cmd->descriptor_sets.size() <= set_index) {
			cmd->descriptor_sets.resize(set_index + 1);
		}
		cmd->descriptor_sets[set_index] = p_uniform_sets[i];
	}
	for (uint32_t set = 0; set < p_uniform_sets.size(); set++) {
		UniformSetInfo *uniform_set = (UniformSetInfo *)p_uniform_sets[set].id;
		ERR_CONTINUE(uniform_set == nullptr);

		for (const BoundUniform &uniform : uniform_set->uniforms) {
			if (uniform.ids.is_empty()) {
				continue;
			}
			const uint32_t slot = _flat_slot(shader, p_first_set_index + set, uniform.binding);
			if (slot == UINT32_MAX) {
				continue;
			}

			// The `_DYNAMIC` variants are the same bindings over a per-frame ring buffer, so they take the
			// same path with the frame's slice.
			const bool is_ubo = uniform.type == UNIFORM_TYPE_UNIFORM_BUFFER || uniform.type == UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC;
			const bool is_ssbo = uniform.type == UNIFORM_TYPE_STORAGE_BUFFER || uniform.type == UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC;
			if (is_ubo || is_ssbo) {
				BufferInfo *buffer = buffer_get(BufferID(uniform.ids[0].id));
				if (buffer != nullptr) {
					const uint64_t ring = buffer->dynamic ? (uint64_t)buffer->frame_idx * buffer->size : 0;
					DkBufExtents extents = { buffer->gpu_addr + ring, (uint32_t)buffer->size };
#ifdef DEBUG_ENABLED
					if (is_ubo && bind_trace_budget > 0) {
						bind_trace_budget--;
						String vals;
						if (buffer->cpu_addr != nullptr) {
							const float *f = (const float *)(buffer->cpu_addr + ring);
							for (uint32_t k = 0; k < 4; k++) {
								vals += vformat("%.2f ", f[k]);
							}
							vals += "| screen: ";
							for (uint32_t k = 16; k < 20 && k < buffer->size / 4; k++) {
								vals += vformat("%.4f ", f[k]);
							}
							vals += "| modulation: ";
							for (uint32_t k = 48; k < 52 && k < buffer->size / 4; k++) {
								vals += vformat("%.2f ", f[k]);
							}
						}
						print_line(vformat("Switch: bind ubo set=%d binding=%d slot=%d size=%d ring=%d [%s]",
								(int)set + (int)p_first_set_index, (int)uniform.binding, (int)slot,
								(int)buffer->size, (int)ring, vals.strip_edges()));
					}
#endif
					if (is_ubo) {
						dkCmdBufBindUniformBuffers(cmd->cmd_buf, DkStage_Vertex, slot, &extents, 1);
						dkCmdBufBindUniformBuffers(cmd->cmd_buf, DkStage_Fragment, slot, &extents, 1);
						dkCmdBufBindUniformBuffers(cmd->cmd_buf, DkStage_Compute, slot, &extents, 1);
					} else {
						dkCmdBufBindStorageBuffers(cmd->cmd_buf, DkStage_Vertex, slot, &extents, 1);
						dkCmdBufBindStorageBuffers(cmd->cmd_buf, DkStage_Fragment, slot, &extents, 1);
						dkCmdBufBindStorageBuffers(cmd->cmd_buf, DkStage_Compute, slot, &extents, 1);
					}
				}
			} else if (uniform.type != UNIFORM_TYPE_SAMPLER && uniform.type != UNIFORM_TYPE_SAMPLER_WITH_TEXTURE &&
					uniform.type != UNIFORM_TYPE_TEXTURE && uniform.type != UNIFORM_TYPE_TEXTURE_BUFFER) {
				// Textures and samplers are bound through the descriptor arrays; anything else reaching here is
				// a binding nothing handles.
#ifdef DEBUG_ENABLED
				ERR_PRINT_ONCE(vformat("Switch: uniform type %d is not bound (set %d, binding %d).",
						(int)uniform.type, (int)set, (int)uniform.binding));
#endif
			}
		}
	}
}

void RenderingDeviceDriverDeko3D::command_render_draw(CommandBufferID p_cmd_buffer, uint32_t p_vertex_count, uint32_t p_instance_count, uint32_t p_base_vertex, uint32_t p_first_instance) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	ERR_FAIL_NULL(cmd);
	PipelineInfo *pipeline = cmd->current_pipeline;
	ERR_FAIL_NULL(pipeline);
	if (!pipeline->has_shaders) {
		ERR_PRINT_ONCE("Switch: skipping a draw whose shader was not baked.");
		return;
	}
	_bind_draw_descriptors(cmd);
	_record_op(cmd, vformat("draw %d verts", (int)p_vertex_count));
	dkCmdBufDraw(cmd->cmd_buf, Deko3DCommon::primitive(pipeline->primitive), p_vertex_count, p_instance_count, p_base_vertex, p_first_instance);
	cmd->push_fresh = true;
}

void RenderingDeviceDriverDeko3D::command_render_draw_indexed(CommandBufferID p_cmd_buffer, uint32_t p_index_count, uint32_t p_instance_count, uint32_t p_first_index, int32_t p_vertex_offset, uint32_t p_first_instance) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	ERR_FAIL_NULL(cmd);
	PipelineInfo *pipeline = cmd->current_pipeline;
	ERR_FAIL_NULL(pipeline);
	if (!pipeline->has_shaders) {
		ERR_PRINT_ONCE("Switch: skipping a draw whose shader was not baked.");
		return;
	}
	_bind_draw_descriptors(cmd);
	// Re-establish the pass state right before the draw: a stale viewport or sample mask silently discards
	// every fragment, and the composite hides that because it never needs a vertex buffer.
	if (cmd->current_framebuffer != nullptr) {
		_set_viewport_scissor(cmd, Rect2i(0, 0, (int)cmd->current_framebuffer->width, (int)cmd->current_framebuffer->height),
				cmd->current_framebuffer->width, cmd->current_framebuffer->height);
	}
	dkCmdBufSetSampleMask(cmd->cmd_buf, 0xFFFFu);
	_record_op(cmd, vformat("draw_indexed %d indices", (int)p_index_count));
#ifdef DEBUG_ENABLED
	if (draw_debug_budget > 0) {
		draw_debug_budget--;
		print_line(vformat("Switch: draw_indexed indices=%d instances=%d first_index=%d vertex_offset=%d primitive=%d fb=%d vtx0=%x masks=%x/%x",
				(int)p_index_count, (int)p_instance_count, (int)p_first_index, p_vertex_offset,
				(int)pipeline->primitive,
				(int)(cmd->current_framebuffer != nullptr && cmd->current_framebuffer->swap_chain != nullptr),
				(unsigned)cmd->last_vtx_addr, (unsigned)cmd->texture_mask, (unsigned)cmd->sampler_mask));
	}
#endif
	dkCmdBufDrawIndexed(cmd->cmd_buf, Deko3DCommon::primitive(pipeline->primitive), p_index_count, p_instance_count, p_first_index, p_vertex_offset, p_first_instance);
	cmd->push_fresh = true;
}

void RenderingDeviceDriverDeko3D::command_render_draw_indexed_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	BufferInfo *indirect = buffer_get(p_indirect_buffer);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(cmd->current_pipeline);
	ERR_FAIL_NULL(indirect);
	_bind_draw_descriptors(cmd);
	dkCmdBufDrawIndexedIndirect(cmd->cmd_buf, Deko3DCommon::primitive(cmd->current_pipeline->primitive), indirect->gpu_addr + p_offset);
	cmd->push_fresh = true;
}

void RenderingDeviceDriverDeko3D::command_render_draw_indexed_indirect_count(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) {
	ERR_FAIL_MSG("Switch: indexed indirect draws with a count buffer are not supported.");
}

void RenderingDeviceDriverDeko3D::command_render_draw_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	BufferInfo *indirect = buffer_get(p_indirect_buffer);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(cmd->current_pipeline);
	ERR_FAIL_NULL(indirect);
	_bind_draw_descriptors(cmd);
	dkCmdBufDrawIndirect(cmd->cmd_buf, Deko3DCommon::primitive(cmd->current_pipeline->primitive), indirect->gpu_addr + p_offset);
	cmd->push_fresh = true;
}

void RenderingDeviceDriverDeko3D::command_render_draw_indirect_count(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) {
	ERR_FAIL_MSG("Switch: indirect draws with a count buffer are not supported.");
}

void RenderingDeviceDriverDeko3D::command_render_bind_vertex_buffers(CommandBufferID p_cmd_buffer, uint32_t p_binding_count, const BufferID *p_buffers, const uint64_t *p_offsets, uint64_t p_dynamic_offsets) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	ERR_FAIL_NULL(cmd);
	uint64_t dynamic_bits = p_dynamic_offsets;
	for (uint32_t i = 0; i < p_binding_count; i++) {
		BufferInfo *buffer = buffer_get(p_buffers[i]);
		ERR_CONTINUE(buffer == nullptr);
		// Dynamic buffers are rings of `frame_count` copies. The slot comes from the buffer itself, the same
		// value the upload path uses, so a binding can never read a slice nothing wrote.
		const uint32_t frame_idx = buffer->dynamic ? buffer->frame_idx : (uint32_t)(dynamic_bits & 0x3u);
		dynamic_bits >>= 2;
		const uint64_t ring_offset = buffer->dynamic ? (uint64_t)frame_idx * buffer->size : 0;
		const uint64_t offset = (p_offsets ? p_offsets[i] : 0) + ring_offset;
		if (offset >= buffer->size * (buffer->dynamic ? frame_count : 1)) {
			ERR_PRINT_ONCE("Switch: vertex buffer offset lies past the buffer; the draw would fault.");
			continue;
		}
		// The extent may never reach past the allocation: deko3d reports that as a GPU timeout, not an
		// argument error.
		const uint64_t available = buffer->size * (buffer->dynamic ? frame_count : 1) - offset;
		DkBufExtents extents = { buffer->gpu_addr + offset, (uint32_t)MIN(available, buffer->size - (p_offsets ? p_offsets[i] : 0)) };
		dkCmdBufBindVtxBuffers(cmd->cmd_buf, i, &extents, 1);
		if (i == 0) {
			cmd->last_vtx_addr = extents.addr;
#ifdef DEBUG_ENABLED
			static int vtx_data_budget = 6;
			if (vtx_data_budget > 0 && buffer->cpu_addr != nullptr) {
				vtx_data_budget--;
				const float *f = (const float *)(buffer->cpu_addr + offset);
				String vals;
				for (uint32_t k = 0; k < 32 && (k + 1) * 4 <= buffer->size; k++) {
					vals += vformat("%.2f ", f[k]);
				}
				print_line(vformat("Switch: vtx data [%s] offset=%d stride=%d", vals.strip_edges(),
						(int)offset, (int)buffer->size));
			}
#endif
		}
#ifdef DEBUG_ENABLED
		if (draw_debug_budget > 0) {
			print_line(vformat("Switch: vtx buffer %d addr=%x size=%d offset=%d",
					(int)i, (uint32_t)extents.addr, (int)extents.size, (int)offset));
		}
#endif
	}
}

void RenderingDeviceDriverDeko3D::command_render_bind_index_buffer(CommandBufferID p_cmd_buffer, BufferID p_buffer, IndexBufferFormat p_format, uint64_t p_offset) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	BufferInfo *buffer = buffer_get(p_buffer);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(buffer);
	// A dynamic buffer is a ring of per-frame copies; the index data the engine wrote this frame is in its
	// own slot, exactly as for vertex buffers (Vulkan binds that frame's buffer here).
	const uint64_t ring_offset = buffer->dynamic ? (uint64_t)buffer->frame_idx * buffer->size : 0;
	dkCmdBufBindIdxBuffer(cmd->cmd_buf, p_format == INDEX_BUFFER_FORMAT_UINT16 ? DkIdxFormat_Uint16 : DkIdxFormat_Uint32,
			buffer->gpu_addr + ring_offset + p_offset);
#ifdef DEBUG_ENABLED
	static int index_budget = 6;
	if (index_budget > 0 && buffer->cpu_addr != nullptr) {
		index_budget--;
		const uint8_t *base = buffer->cpu_addr + ring_offset + p_offset;
		String vals;
		if (p_format == INDEX_BUFFER_FORMAT_UINT16) {
			const uint16_t *idx = (const uint16_t *)base;
			for (uint32_t k = 0; k < 6; k++) {
				vals += itos(idx[k]) + " ";
			}
		} else {
			const uint32_t *idx = (const uint32_t *)base;
			for (uint32_t k = 0; k < 6; k++) {
				vals += itos(idx[k]) + " ";
			}
		}
		print_line(vformat("Switch: index data format=%d [%s] offset=%d ring=%d",
				(int)p_format, vals.strip_edges(), (int)p_offset, (int)ring_offset));
	}
#endif
}

void RenderingDeviceDriverDeko3D::command_render_set_blend_constants(CommandBufferID p_cmd_buffer, const Color &p_constants) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	ERR_FAIL_NULL(cmd);
	dkCmdBufSetBlendConst(cmd->cmd_buf, p_constants.r, p_constants.g, p_constants.b, p_constants.a);
}

void RenderingDeviceDriverDeko3D::command_render_set_line_width(CommandBufferID p_cmd_buffer, float p_width) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	ERR_FAIL_NULL(cmd);
	dkCmdBufSetLineWidth(cmd->cmd_buf, p_width);
}

/*****************/
/**** PIPELINE ***/
/*****************/

RDD::PipelineID RenderingDeviceDriverDeko3D::render_pipeline_create(
		ShaderID p_shader,
		VertexFormatID p_vertex_format,
		RenderPrimitive p_render_primitive,
		PipelineRasterizationState p_rasterization_state,
		PipelineMultisampleState p_multisample_state,
		PipelineDepthStencilState p_depth_stencil_state,
		PipelineColorBlendState p_blend_state,
		VectorView<int32_t> p_color_attachments,
		BitField<PipelineDynamicStateFlags> p_dynamic_state,
		RenderPassID p_render_pass,
		uint32_t p_render_subpass,
		VectorView<PipelineSpecializationConstant> p_specialization_constants) {
	_trace_call("render_pipeline_create");
	PipelineInfo *pipeline = pipelines_allocator.alloc();
	memnew_placement(pipeline, PipelineInfo);
	pipeline->shader = p_shader;
	pipeline->vertex_format = p_vertex_format;
	pipeline->primitive = p_render_primitive;

	dkRasterizerStateDefaults(&pipeline->rasterizer_state);
	pipeline->rasterizer_state.cullMode = Deko3DCommon::cull_mode(p_rasterization_state.cull_mode);
	pipeline->rasterizer_state.frontFace = Deko3DCommon::front_face(p_rasterization_state.front_face);
	pipeline->rasterizer_state.depthClampEnable = p_rasterization_state.enable_depth_clamp;
	if (p_rasterization_state.wireframe) {
		pipeline->rasterizer_state.polygonModeFront = DkPolygonMode_Line;
		pipeline->rasterizer_state.polygonModeBack = DkPolygonMode_Line;
	}

	dkMultisampleStateDefaults(&pipeline->multisample_state);
	switch (TEXTURE_SAMPLES_COUNT[p_multisample_state.sample_count]) {
		case 2:
			pipeline->multisample_state.mode = DkMsMode_2x;
			break;
		case 4:
			pipeline->multisample_state.mode = DkMsMode_4x;
			break;
		case 8:
			pipeline->multisample_state.mode = DkMsMode_8x;
			break;
		default:
			pipeline->multisample_state.mode = DkMsMode_1x;
			break;
	}
	pipeline->multisample_state.alphaToCoverageEnable = p_multisample_state.enable_alpha_to_coverage;

	dkColorStateDefaults(&pipeline->color_state);
	// Write masks are a separate state object; leaving deko3d's initial value in place can discard every
	// fragment, which looks like a renderer that draws nothing.
	dkColorWriteStateDefaults(&pipeline->color_write_state);
	for (uint32_t i = 0; i < (uint32_t)p_color_attachments.size() && i < 8; i++) {
		dkColorWriteStateSetMask(&pipeline->color_write_state, i, 0xf);
	}
	pipeline->color_state.logicOp = p_blend_state.enable_logic_op ? Deko3DCommon::logic_op(p_blend_state.logic_op) : DkLogicOp_Copy;

	dkDepthStencilStateDefaults(&pipeline->depth_stencil_state);
	pipeline->depth_stencil_state.depthTestEnable = p_depth_stencil_state.enable_depth_test;
	pipeline->depth_stencil_state.depthWriteEnable = p_depth_stencil_state.enable_depth_write;
	pipeline->depth_stencil_state.depthCompareOp = Deko3DCommon::compare_op(p_depth_stencil_state.depth_compare_operator);
	pipeline->depth_stencil_state.stencilTestEnable = p_depth_stencil_state.enable_stencil;
	if (p_depth_stencil_state.enable_stencil) {
		pipeline->depth_stencil_state.stencilFrontFailOp = Deko3DCommon::stencil_op(p_depth_stencil_state.front_op.fail);
		pipeline->depth_stencil_state.stencilFrontPassOp = Deko3DCommon::stencil_op(p_depth_stencil_state.front_op.pass);
		pipeline->depth_stencil_state.stencilFrontDepthFailOp = Deko3DCommon::stencil_op(p_depth_stencil_state.front_op.depth_fail);
		pipeline->depth_stencil_state.stencilFrontCompareOp = Deko3DCommon::compare_op(p_depth_stencil_state.front_op.compare);
		pipeline->depth_stencil_state.stencilBackFailOp = Deko3DCommon::stencil_op(p_depth_stencil_state.back_op.fail);
		pipeline->depth_stencil_state.stencilBackPassOp = Deko3DCommon::stencil_op(p_depth_stencil_state.back_op.pass);
		pipeline->depth_stencil_state.stencilBackDepthFailOp = Deko3DCommon::stencil_op(p_depth_stencil_state.back_op.depth_fail);
		pipeline->depth_stencil_state.stencilBackCompareOp = Deko3DCommon::compare_op(p_depth_stencil_state.back_op.compare);
	}
	// Per-face stencil masks and references are dynamic state in deko3d (dkCmdBufSetStencil).

	pipeline->attachment_count = p_color_attachments.size();
	pipeline->blend_states.resize(p_color_attachments.size());
	for (uint32_t i = 0; i < pipeline->blend_states.size(); i++) {
		dkBlendStateDefaults(&pipeline->blend_states[i]);
	}
	for (uint32_t i = 0; i < p_blend_state.attachments.size() && i < pipeline->blend_states.size(); i++) {
		const PipelineColorBlendState::Attachment &src = p_blend_state.attachments[i];
		DkBlendState &dst = pipeline->blend_states[i];
		dkBlendStateSetOps(&dst, Deko3DCommon::blend_op(src.color_blend_op), Deko3DCommon::blend_op(src.alpha_blend_op));
		dkBlendStateSetFactors(&dst, Deko3DCommon::blend_factor(src.src_color_blend_factor), Deko3DCommon::blend_factor(src.dst_color_blend_factor),
				Deko3DCommon::blend_factor(src.src_alpha_blend_factor), Deko3DCommon::blend_factor(src.dst_alpha_blend_factor));
		if (src.enable_blend && i < 8) {
			pipeline->color_state.blendEnableMask |= 1u << i;
		}
	}

	return PipelineID(pipeline);
}

void RenderingDeviceDriverDeko3D::pipeline_free(PipelineID p_pipeline) {
	PipelineInfo *pipeline = (PipelineInfo *)p_pipeline.id;
	ERR_FAIL_NULL(pipeline);
	pipeline->~PipelineInfo();
	pipelines_allocator.free(pipeline);
}

void RenderingDeviceDriverDeko3D::command_bind_push_constants(CommandBufferID p_cmd_buffer, ShaderID p_shader, uint32_t p_first_index, VectorView<uint32_t> p_data) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	ERR_FAIL_NULL(cmd);

	// The baker turns push constants into a std430 storage block at a fixed slot. Each draw gets its own
	// slot; several updates before that draw accumulate into it.
	const uint32_t size = (uint32_t)p_data.size() * 4;
	if (size == 0) {
		return;
	}
	// deko3d aligns a uniform buffer address to 256 bytes, so each binding gets a whole 256-byte slot
	// and a partial update lands at its own offset inside it.
	const uint32_t slot_size = DK_UNIFORM_BUF_ALIGNMENT;
	const uint32_t data_offset = p_first_index * 4;
	if (data_offset + size > slot_size) {
		ERR_PRINT_ONCE("Switch: push constant block is larger than one slot; it is truncated.");
		return;
	}

	constexpr uint32_t PUSH_RING_SIZE = 1024 * 1024;
	if (cmd->push_memblock == nullptr) {
		cmd->push_memblock = _mem_block_create(PUSH_RING_SIZE, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
		ERR_FAIL_NULL(cmd->push_memblock);
		cmd->push_gpu_addr = dkMemBlockGetGpuAddr(cmd->push_memblock);
		cmd->push_cpu_addr = (uint8_t *)dkMemBlockGetCpuAddr(cmd->push_memblock);
	}
	// A draw's constants often arrive in several calls (transform, then modulate): they all belong to the
	// same slot, so the later call must not start a new one or the earlier values are lost.
	if (cmd->push_fresh) {
		cmd->push_fresh = false;
		if (cmd->push_offset + slot_size > PUSH_RING_SIZE) {
			ERR_FAIL_MSG("Switch: command buffer exhausted its push-constant arena.");
		}
		cmd->push_current = cmd->push_offset;
		memset(cmd->push_cpu_addr + cmd->push_current, 0, slot_size);
		cmd->push_offset += slot_size;
	}
	memcpy(cmd->push_cpu_addr + cmd->push_current + data_offset, p_data.ptr(), size);
#ifdef DEBUG_ENABLED
	{
		static int push_trace_budget = 40;
		if (push_trace_budget > 0) {
			push_trace_budget--;
			const float *vals = (const float *)p_data.ptr();
			const uint32_t count = MIN((uint32_t)p_data.size(), 6u);
			String text;
			for (uint32_t i = 0; i < count; i++) {
				text += vformat("%.3f ", vals[i]);
			}
			print_line(vformat("Switch: push first=%d words=%d slot=%d [%s]",
					(int)p_first_index, (int)p_data.size(), (int)cmd->push_current, text));
		}
	}
#endif

	DkBufExtents extents = { cmd->push_gpu_addr + cmd->push_current, slot_size };
	// The baker turns the push-constant block into a std430 storage block at this slot, so that std430
	// packing is preserved (a uniform block would have to be std140, which moves every member after the
	// first vec2).
	dkCmdBufBindStorageBuffers(cmd->cmd_buf, DkStage_Vertex, CommandBufferInfo::PUSH_CONSTANT_SLOT, &extents, 1);
	dkCmdBufBindStorageBuffers(cmd->cmd_buf, DkStage_Fragment, CommandBufferInfo::PUSH_CONSTANT_SLOT, &extents, 1);
	dkCmdBufBindStorageBuffers(cmd->cmd_buf, DkStage_Compute, CommandBufferInfo::PUSH_CONSTANT_SLOT, &extents, 1);
}

/****************/
/**** COMPUTE ***/
/****************/

void RenderingDeviceDriverDeko3D::command_bind_compute_pipeline(CommandBufferID p_cmd_buffer, PipelineID p_pipeline) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	PipelineInfo *pipeline = (PipelineInfo *)p_pipeline.id;
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(pipeline);
	cmd->current_pipeline = pipeline;

	ShaderInfo *shader = (ShaderInfo *)pipeline->shader.id;
	if (shader && shader->stages[SHADER_STAGE_COMPUTE].valid) {
		DkShader const *shaders[1] = { &shader->stages[SHADER_STAGE_COMPUTE].shader };
		dkCmdBufBindShaders(cmd->cmd_buf, shader->stage_mask, shaders, 1);
	}
}

void RenderingDeviceDriverDeko3D::command_bind_compute_uniform_sets(CommandBufferID p_cmd_buffer, VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) {
	command_bind_render_uniform_sets(p_cmd_buffer, p_uniform_sets, p_shader, p_first_set_index, p_set_count, p_dynamic_offsets);
}

void RenderingDeviceDriverDeko3D::command_compute_dispatch(CommandBufferID p_cmd_buffer, uint32_t p_x_groups, uint32_t p_y_groups, uint32_t p_z_groups) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	ERR_FAIL_NULL(cmd);
	_bind_draw_descriptors(cmd);
	dkCmdBufDispatchCompute(cmd->cmd_buf, p_x_groups, p_y_groups, p_z_groups);
	cmd->push_fresh = true;
}

void RenderingDeviceDriverDeko3D::command_compute_dispatch_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	BufferInfo *indirect = buffer_get(p_indirect_buffer);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(indirect);
	_bind_draw_descriptors(cmd);
	dkCmdBufDispatchComputeIndirect(cmd->cmd_buf, indirect->gpu_addr + p_offset);
	cmd->push_fresh = true;
}

RDD::PipelineID RenderingDeviceDriverDeko3D::compute_pipeline_create(ShaderID p_shader, VectorView<PipelineSpecializationConstant> p_specialization_constants) {
	PipelineInfo *pipeline = pipelines_allocator.alloc();
	memnew_placement(pipeline, PipelineInfo);
	pipeline->shader = p_shader;
	pipeline->is_compute = true;
	return PipelineID(pipeline);
}

/************/
/**** MISC **/
/************/

void RenderingDeviceDriverDeko3D::begin_segment(uint32_t p_frame_index, uint32_t p_frames_drawn) {
	frames_drawn = p_frames_drawn;
#ifdef DEBUG_ENABLED
	if (segment_count < 12 || (segment_count % 200) == 0) {
		print_line(vformat("Switch: frame %d begins (%d drawn)", (int)p_frame_index, (int)p_frames_drawn));
	}
	segment_count++;
#endif
}

void RenderingDeviceDriverDeko3D::end_segment() {
	_check_queue_error();
	if (!queue_in_error_state) {
		dkQueueFlush(queue);
	}
}

uint64_t RenderingDeviceDriverDeko3D::get_resource_native_handle(DriverResource p_type, ID p_driver_id) {
	return 0;
}

uint64_t RenderingDeviceDriverDeko3D::get_total_memory_used() {
	return 0;
}

uint64_t RenderingDeviceDriverDeko3D::api_trait_get(ApiTrait p_trait) {
	switch (p_trait) {
		// The copy engine requires aligned addresses and row pitches. Reporting it here is what makes
		// RenderingDevice pick aligned staging offsets: without it, an R8 upload can land on an odd
		// offset and the GPU faults (which then looks like an unrelated "GPU timeout").
		case API_TRAIT_TEXTURE_TRANSFER_ALIGNMENT:
			return 16;
		case API_TRAIT_TEXTURE_DATA_ROW_PITCH_STEP:
			// The copy engine rejects narrow source rows; 64-byte pitches keep every staging layout valid.
			return 64;
		// Maxwell has no framebuffer fetch, so the mobile renderer must tonemap by sampling.
		case API_TRAIT_FRAMEBUFFER_FETCH:
			return false;
		default:
			return RenderingDeviceDriver::api_trait_get(p_trait);
	}
}

uint64_t RenderingDeviceDriverDeko3D::limit_get(Limit p_limit) {
	switch (p_limit) {
		case LIMIT_MAX_BOUND_UNIFORM_SETS:
			return 4;
		case LIMIT_MAX_FRAMEBUFFER_COLOR_ATTACHMENTS:
			return 8;
		case LIMIT_MAX_TEXTURES_PER_UNIFORM_SET:
		case LIMIT_MAX_TEXTURES_PER_SHADER_STAGE:
		case LIMIT_MAX_SAMPLERS_PER_UNIFORM_SET:
		case LIMIT_MAX_SAMPLERS_PER_SHADER_STAGE:
			return Deko3DCommon::MAX_TEXTURES;
		case LIMIT_MAX_STORAGE_BUFFERS_PER_UNIFORM_SET:
		case LIMIT_MAX_STORAGE_BUFFERS_PER_SHADER_STAGE:
			return Deko3DCommon::MAX_STORAGE_BUFFERS;
		case LIMIT_MAX_STORAGE_IMAGES_PER_UNIFORM_SET:
		case LIMIT_MAX_STORAGE_IMAGES_PER_SHADER_STAGE:
			return Deko3DCommon::MAX_IMAGES;
		case LIMIT_MAX_UNIFORM_BUFFERS_PER_UNIFORM_SET:
		case LIMIT_MAX_UNIFORM_BUFFERS_PER_SHADER_STAGE:
			return Deko3DCommon::MAX_UNIFORM_BUFFERS;
		case LIMIT_MAX_DRAW_INDEXED_INDEX:
			return 0xFFFFFFFF;
		case LIMIT_MAX_FRAMEBUFFER_HEIGHT:
		case LIMIT_MAX_FRAMEBUFFER_WIDTH:
		case LIMIT_MAX_TEXTURE_SIZE_1D:
		case LIMIT_MAX_TEXTURE_SIZE_2D:
		case LIMIT_MAX_TEXTURE_SIZE_3D:
		case LIMIT_MAX_TEXTURE_SIZE_CUBE:
		case LIMIT_MAX_VIEWPORT_DIMENSIONS_X:
		case LIMIT_MAX_VIEWPORT_DIMENSIONS_Y:
			return 16384;
		case LIMIT_MAX_TEXTURE_ARRAY_LAYERS:
			return 2048;
		case LIMIT_MAX_PUSH_CONSTANT_SIZE:
			return 256;
		case LIMIT_MAX_UNIFORM_BUFFER_SIZE:
			return 65536;
		case LIMIT_MAX_VERTEX_INPUT_ATTRIBUTE_OFFSET:
			return 0x3FFF;
		case LIMIT_MAX_VERTEX_INPUT_ATTRIBUTES:
			return 32;
		case LIMIT_MAX_VERTEX_INPUT_BINDINGS:
			return 16;
		case LIMIT_MAX_VERTEX_INPUT_BINDING_STRIDE:
			return 0xFFFF;
		case LIMIT_MIN_UNIFORM_BUFFER_OFFSET_ALIGNMENT:
			return Deko3DCommon::UNIFORM_BUFFER_ALIGNMENT;
		case LIMIT_MAX_COMPUTE_SHARED_MEMORY_SIZE:
			return 49152;
		case LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_X:
		case LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_Y:
		case LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_Z:
			return 65535;
		case LIMIT_MAX_COMPUTE_WORKGROUP_INVOCATIONS:
		case LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_X:
		case LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_Y:
		case LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_Z:
			return 1024;
		case LIMIT_MAX_SHADER_VARYINGS:
			return 32;
		default:
			return 0;
	}
}

bool RenderingDeviceDriverDeko3D::has_feature(Features p_feature) {
	return p_feature == SUPPORTS_HALF_FLOAT;
}


void RenderingDeviceDriverDeko3D::timestamp_query_pool_get_results(QueryPoolID p_pool_id, uint32_t p_query_count, uint64_t *r_results) {
	// Timestamps are not implemented; report zeros rather than stale memory.
	memset(r_results, 0, sizeof(uint64_t) * p_query_count);
}
