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
#include "core/templates/hashfuncs.h"

#include "core/string/print_string.h"

#include "platform/switch/switch_glue.h"

// Command memory fed to a `DkCmdBuf`. Each command buffer owns a block of its own, so recording a
// buffer never stomps another one that is still in flight.
static constexpr uint32_t COMMAND_MEMORY_SIZE = 64 * 1024;
static constexpr uint32_t COMMAND_MEMORY_GROWTH_SIZE = 256 * 1024;

// Allocation call sites are reported relative to this function, so they can be symbolized against the ELF.
static void _deko3d_code_anchor() {}

__attribute__((noinline)) DkMemBlock RenderingDeviceDriverDeko3D::_mem_block_create(uint32_t p_size, uint32_t p_flags) {
	// deko3d rejects sizes that are not a multiple of DK_MEMBLOCK_ALIGNMENT.
	const uint32_t size = Deko3DCommon::align_up(MAX(p_size, 1u), (uint32_t)DK_MEMBLOCK_ALIGNMENT);
	DkMemBlockMaker maker;
	dkMemBlockMakerDefaults(&maker, device, size);
	maker.flags = p_flags;
	DkMemBlock block = dkMemBlockCreate(&maker);
	if (block != nullptr) {
		MemBlockRecord record;
		record.gpu_address = dkMemBlockGetGpuAddr(block);
		record.size = size;
		record.flags = p_flags;
		record.caller = (uintptr_t)__builtin_return_address(0);
		record.created_submit = submit_count;
		live_mem_blocks.insert(block, record);
	}
	return block;
}

void RenderingDeviceDriverDeko3D::_mem_block_destroy(DkMemBlock p_block) {
	if (p_block == nullptr) {
		return;
	}
	HashMap<DkMemBlock, MemBlockRecord>::Iterator E = live_mem_blocks.find(p_block);
	if (E) {
		MemBlockRecord record = E->value;
		record.destroyed_submit = submit_count;
		if (destroyed_mem_blocks.size() < DESTROYED_MEM_BLOCK_HISTORY) {
			destroyed_mem_blocks.push_back(record);
		} else {
			destroyed_mem_blocks[destroyed_mem_block_next] = record;
		}
		destroyed_mem_block_next = (destroyed_mem_block_next + 1) % DESTROYED_MEM_BLOCK_HISTORY;
		live_mem_blocks.remove(E);
	}
	dkMemBlockDestroy(p_block);
}

void RenderingDeviceDriverDeko3D::_flush_upload_barrier(CommandBufferInfo *p_cmd) {
	if (p_cmd->upload_barrier_pending) {
		p_cmd->upload_barrier_pending = false;
		p_cmd->barrier_since_draw = true;
		dkCmdBufBarrier(p_cmd->cmd_buf, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache | DkInvalidateFlags_Descriptors);
	}
}

uint32_t RenderingDeviceDriverDeko3D::_crumb_slot(CommandBufferInfo *p_cmd) {
	if (!gpu_breadcrumbs) {
		return UINT32_MAX;
	}
	if (crumb_memblock == nullptr) {
		crumb_memblock = _mem_block_create(CRUMB_SLOTS * 16, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
		if (crumb_memblock == nullptr) {
			return UINT32_MAX;
		}
		memset(dkMemBlockGetCpuAddr(crumb_memblock), 0, CRUMB_SLOTS * 16);
	}
	// Two consecutive slots, cleared here: the ring is long enough that the GPU finished with them long ago.
	const uint32_t slot = crumb_next;
	crumb_next = (crumb_next + 2) % CRUMB_SLOTS;
	memset((uint8_t *)dkMemBlockGetCpuAddr(crumb_memblock) + slot * 16, 0, 32);
	return slot;
}

void RenderingDeviceDriverDeko3D::_crumb_report(CommandBufferInfo *p_cmd, uint32_t p_slot) {
	if (p_slot != UINT32_MAX && crumb_memblock != nullptr) {
		dkCmdBufReportCounter(p_cmd->cmd_buf, DkCounter_Timestamp, dkMemBlockGetGpuAddr(crumb_memblock) + p_slot * 16);
	}
}

void RenderingDeviceDriverDeko3D::_crumb_draw(CommandBufferInfo *p_cmd, bool p_indexed, uint32_t p_count, uint32_t p_instances, uint32_t p_first, int32_t p_vertex_offset, uint32_t p_first_instance) {
	if (p_cmd->crumbs.is_empty() || p_cmd->current_framebuffer == nullptr) {
		return;
	}
	const uint32_t slot = _crumb_slot(p_cmd);
	if (slot == UINT32_MAX) {
		return;
	}
	CommandBufferInfo::Crumb::Draw draw;
	draw.slot = slot;
	draw.pipeline = p_cmd->current_pipeline;
	draw.indexed = p_indexed;
	draw.count = p_count;
	draw.instances = p_instances;
	draw.first = p_first;
	draw.vertex_offset = p_vertex_offset;
	draw.first_instance = p_first_instance;
	if (p_cmd->push_cpu_addr != nullptr) {
		memcpy(draw.push, p_cmd->push_cpu_addr + p_cmd->push_current, sizeof(draw.push));
	}
	draw.vtx_addr = p_cmd->last_vtx_addr;
	draw.idx_addr = p_cmd->last_idx_addr;
	draw.idx_32 = p_cmd->last_idx_32;
	draw.viewport = p_cmd->last_viewport;
	draw.scissor = p_cmd->last_scissor;
	_crumb_capture_buffers(draw.buffers, p_cmd);
	{
		const ShaderInfo *shader = p_cmd->current_pipeline != nullptr ? (const ShaderInfo *)p_cmd->current_pipeline->shader.id : nullptr;
		for (uint32_t set_index = 0; set_index < p_cmd->descriptor_sets.size(); set_index++) {
			const UniformSetInfo *set = (const UniformSetInfo *)p_cmd->descriptor_sets[set_index].id;
			if (set == nullptr) {
				continue;
			}
			for (const BoundUniform &uniform : set->uniforms) {
				draw.uniforms.push_back((set_index << 24) | ((uniform.binding & 0xFF) << 16) | ((uint32_t)uniform.type << 8) | (uniform.ids.is_empty() ? 0xFFu : 0u));
				draw.uniform_slots.push_back(_flat_slot(shader, set_index, uniform.binding));
			}
		}
	}
	if (p_cmd->current_pipeline != nullptr && p_cmd->current_pipeline->vertex_format.id != 0) {
		const VertexFormatInfo *format = (const VertexFormatInfo *)p_cmd->current_pipeline->vertex_format.id;
		draw.vertex_attribs = (uint8_t)format->attribs.size();
		draw.vertex_buffers = (uint8_t)format->buffers.size();
	}
	_crumb_capture_bound_textures(draw.textures, p_cmd);
	p_cmd->crumbs[p_cmd->crumbs.size() - 1].draw_crumbs.push_back(draw);
	// Reports are written when the command stream reaches them, not when the work before them is done: wait for the
	// draw's fragments so "finished" means finished (breadcrumbs trade speed for exact attribution).
	if (!gpu_breadcrumbs_lite) {
		dkCmdBufBarrier(p_cmd->cmd_buf, DkBarrier_Fragments, 0);
	}
	_crumb_report(p_cmd, slot);
}

void RenderingDeviceDriverDeko3D::_crumb_capture_texture(LocalVector<CommandBufferInfo::Crumb::Draw::Texture> &r_textures, const TextureInfo *p_texture, uint32_t p_slot, bool p_storage) {
	CommandBufferInfo::Crumb::Draw::Texture record;
	record.slot = (uint8_t)p_slot;
	record.storage = p_storage;
	if (p_texture != nullptr) {
		record.is_view = p_texture->is_view;
		record.image_type = (uint8_t)p_texture->image_type;
		record.view_type = (uint8_t)p_texture->slice_view_type;
		record.format = (uint16_t)p_texture->format;
		record.gpu_addr = dkImageGetGpuAddr(&p_texture->image);
		record.size = dkImageLayoutGetSize(&p_texture->layout);
		record.width = p_texture->width;
		record.height = p_texture->height;
		record.depth = p_texture->depth;
		record.layers = p_texture->layers;
		record.mipmaps = p_texture->mipmaps;
		record.slice_layer = p_texture->slice_layer;
		record.slice_mipmap = p_texture->slice_mipmap;
	}
	r_textures.push_back(record);
}

// Each draw waits for the GPU to finish everything before it (a full barrier).
//
// Without it, Oberon X's level selector crashed the GPU in about two runs out of three: a texture-unit page fault at
// an address that is the heap base plus garbage (once exactly the bit pattern of 1.0f), always in the main pass
// right after the sky draw, and another in the shadow scene as a wild program counter. Waiting before every draw
// made both vanish (0 faults in 20+ runs), as did the breadcrumbs' per-draw barrier, which is why they never showed
// while debugging with those on. Waiting only at a change of shader, only after dispatches, only at pass starts or
// ends, with cache invalidations alone, or with `DkBarrier_Primitives` (a bare wait-for-idle) did not.
//
// The mechanism is not pinned down. The leading suspect is the driver constant buffer: every draw's storage buffer
// addresses, push constants and texture handles are written into one buffer by the command stream, and a shader
// still running (the full-screen sky is the longest) reads them late. deko3d puts a pipeline nop before texture
// handle updates but waits for nothing, and none at all before storage buffer updates (a nop there did not cure it).
// Cost: about 1.6 ms of GPU time per frame on Last Pod Home, about 3 ms on the level selector.
// `--switch-no-draw-barrier` removes it; `--switch-gpu-serialize` and its variants bisect what is needed.
void RenderingDeviceDriverDeko3D::_order_draw(CommandBufferInfo *p_cmd) {
	if (gpu_timing && p_cmd->current_pipeline != nullptr && !p_cmd->current_pipeline->is_compute) {
		_note_pass_shader(p_cmd);
	}
	if (!order_draws || p_cmd->current_pipeline == nullptr || p_cmd->current_pipeline->is_compute) {
		return;
	}
	if (!p_cmd->barrier_since_draw) {
		dkCmdBufBarrier(p_cmd->cmd_buf, DkBarrier_Full, 0);
	}
	p_cmd->barrier_since_draw = false;
}

void RenderingDeviceDriverDeko3D::_note_pass_shader(CommandBufferInfo *p_cmd) {
	const ShaderInfo *shader = p_cmd->current_pipeline != nullptr ? (const ShaderInfo *)p_cmd->current_pipeline->shader.id : nullptr;
	if (shader == nullptr) {
		return;
	}
	const String family = shader->name.trim_suffix("ShaderRD");
	if (!p_cmd->pass_shaders.contains(family) && p_cmd->pass_shaders.length() < 60) {
		p_cmd->pass_shaders += (p_cmd->pass_shaders.is_empty() ? "" : "+") + family;
	}
}

void RenderingDeviceDriverDeko3D::_debug_after_dispatch(CommandBufferInfo *p_cmd) {
	if (gpu_serialize_after_dispatch) {
		dkCmdBufBarrier(p_cmd->cmd_buf, DkBarrier_Full, 0);
	}
}

void RenderingDeviceDriverDeko3D::_trace_draw_geometry(CommandBufferInfo *p_cmd, bool p_indexed, uint32_t p_count, uint32_t p_instances, uint32_t p_first, int32_t p_vertex_offset, uint32_t p_first_instance) {
	if (!trace_draws || p_cmd->current_framebuffer == nullptr || p_cmd->current_framebuffer->width < gpu_serialize_min_width || p_cmd->current_framebuffer->width > gpu_serialize_max_width) {
		return;
	}
	const VertexFormatInfo *format = p_cmd->current_pipeline != nullptr && p_cmd->current_pipeline->vertex_format.id != 0 ? (const VertexFormatInfo *)p_cmd->current_pipeline->vertex_format.id : nullptr;
	print_line(vformat("Switch: draw trace:   %s count %d instances %d first %d vertex offset %d first instance %d, vtx 0x%x idx 0x%x%s, %d attribs, %d buffers, %d sets",
			p_indexed ? "indexed" : "plain", p_count, p_instances, p_first, p_vertex_offset, p_first_instance, p_cmd->last_vtx_addr, p_cmd->last_idx_addr, p_cmd->last_idx_32 ? " (u32)" : " (u16)",
			(int)(format != nullptr ? format->attribs.size() : 0), (int)(format != nullptr ? format->buffers.size() : 0), (int)p_cmd->descriptor_sets.size()));
	// What the draw's shader will read as per-draw data: the push constants, and the start of each bound storage buffer.
	if (p_cmd->push_cpu_addr != nullptr) {
		const uint32_t *push = (const uint32_t *)(p_cmd->push_cpu_addr + p_cmd->push_current);
		print_line(vformat("Switch: draw trace:   push %08x %08x %08x %08x %08x %08x %08x %08x", push[0], push[1], push[2], push[3], push[4], push[5], push[6], push[7]));
	}
	for (uint32_t slot = 0; slot < 16; slot++) {
		const DkBufExtents &extents = p_cmd->bound_ssbo[slot];
		if (extents.addr == 0 || slot == CommandBufferInfo::PUSH_CONSTANT_SLOT) {
			continue;
		}
		const uint32_t *words = (const uint32_t *)_cpu_pointer_for_gpu(extents.addr);
		print_line(vformat("Switch: draw trace:   ssbo %d at 0x%x (%d bytes): %08x %08x %08x %08x", slot, extents.addr, extents.size,
				words != nullptr ? words[0] : 0u, words != nullptr ? words[1] : 0u, words != nullptr ? words[2] : 0u, words != nullptr ? words[3] : 0u));
	}
}

bool RenderingDeviceDriverDeko3D::_debug_skip_draw(CommandBufferInfo *p_cmd) {
	const bool is_compute = p_cmd->current_pipeline != nullptr && p_cmd->current_pipeline->is_compute;
	bool selected = true;
	if (!gpu_serialize_shaders.is_empty()) {
		selected = false;
		const ShaderInfo *current_shader = p_cmd->current_pipeline != nullptr ? (const ShaderInfo *)p_cmd->current_pipeline->shader.id : nullptr;
		for (const String &name : gpu_serialize_shaders) {
			selected = selected || (current_shader != nullptr && current_shader->name.contains(name));
		}
	}
	if (selected && !is_compute && p_cmd->current_framebuffer != nullptr) {
		selected = p_cmd->current_framebuffer->width >= gpu_serialize_min_width && p_cmd->current_framebuffer->width <= gpu_serialize_max_width;
	}
	if (trace_draws && p_cmd->current_pipeline != nullptr && (is_compute || (p_cmd->current_framebuffer != nullptr && p_cmd->current_framebuffer->width >= gpu_serialize_min_width && p_cmd->current_framebuffer->width <= gpu_serialize_max_width))) {
		const ShaderInfo *traced = (const ShaderInfo *)p_cmd->current_pipeline->shader.id;
		const FramebufferInfo *target = p_cmd->current_framebuffer;
		print_line(vformat("Switch: draw trace: pass %d %s %d %s/%x target %dx%d", trace_draw_pass, is_compute ? "dispatch" : "draw", p_cmd->pass_draw_index,
				traced != nullptr ? traced->name : String("?"), (uint64_t)p_cmd->current_pipeline, target != nullptr ? target->width : 0, target != nullptr ? target->height : 0));
	}
	if (!is_compute) {
		const uint32_t draw_index = p_cmd->pass_draw_index++;
		selected = selected && draw_index >= gpu_serialize_first_draw && draw_index <= gpu_serialize_last_draw;
	}
	if (selected && (is_compute ? gpu_serialize_dispatches : gpu_serialize_draws)) {
		dkCmdBufBarrier(p_cmd->cmd_buf, gpu_serialize_barrier ? gpu_serialize_barrier_mode : DkBarrier_None, gpu_serialize_invalidate);
	}
	if (debug_skip_shaders.is_empty() || p_cmd->current_pipeline == nullptr) {
		return false;
	}
	const ShaderInfo *shader = (const ShaderInfo *)p_cmd->current_pipeline->shader.id;
	if (shader == nullptr) {
		return false;
	}
	for (const String &name : debug_skip_shaders) {
		if (shader->name.contains(name)) {
			if (!p_cmd->current_pipeline->debug_skip_reported) {
				p_cmd->current_pipeline->debug_skip_reported = true;
				print_line(vformat("Switch: skipping %s/%x (--switch-debug-skip-shader).", shader->name, (uint64_t)p_cmd->current_pipeline));
			}
			return true;
		}
	}
	return false;
}

bool RenderingDeviceDriverDeko3D::_debug_bind_only(CommandBufferInfo *p_cmd) {
	if (debug_bind_only_shaders.is_empty() || p_cmd->current_pipeline == nullptr) {
		return false;
	}
	const ShaderInfo *shader = (const ShaderInfo *)p_cmd->current_pipeline->shader.id;
	if (shader == nullptr) {
		return false;
	}
	for (const String &name : debug_bind_only_shaders) {
		if (shader->name.contains(name)) {
			return true;
		}
	}
	return false;
}

void RenderingDeviceDriverDeko3D::_crumb_capture_bound_textures(LocalVector<CommandBufferInfo::Crumb::Draw::Texture> &r_textures, const CommandBufferInfo *p_cmd) {
	for (uint32_t i = 0; i < MAX_TEXTURE_SLOTS; i++) {
		if (p_cmd->texture_mask & (1u << i)) {
			_crumb_capture_texture(r_textures, p_cmd->bound_textures[i], i, false);
			CommandBufferInfo::Crumb::Draw::Texture &record = r_textures[r_textures.size() - 1];
			if (p_cmd->descriptor_cpu_addr != nullptr) {
				record.live_descriptor = p_cmd->descriptor_cpu_addr + i * DESCRIPTOR_SIZE;
				memcpy(record.descriptor, record.live_descriptor, DESCRIPTOR_SIZE);
			}
			record.sampler_index = p_cmd->slot_samplers[i];
			if (sampler_pool_memblock != nullptr && record.sampler_index < SAMPLER_POOL_SIZE) {
				memcpy(record.sampler_descriptor, (const uint8_t *)dkMemBlockGetCpuAddr(sampler_pool_memblock) + record.sampler_index * DESCRIPTOR_SIZE, DESCRIPTOR_SIZE);
			}
		}
	}
	for (uint32_t i = 0; i < MAX_STORAGE_IMAGE_SLOTS; i++) {
		if (p_cmd->storage_mask & (1u << i)) {
			_crumb_capture_texture(r_textures, p_cmd->bound_storage[i], i, true);
			CommandBufferInfo::Crumb::Draw::Texture &record = r_textures[r_textures.size() - 1];
			if (p_cmd->descriptor_cpu_addr != nullptr) {
				record.live_descriptor = p_cmd->descriptor_cpu_addr + (MAX_TEXTURE_SLOTS + i) * DESCRIPTOR_SIZE;
				memcpy(record.descriptor, record.live_descriptor, DESCRIPTOR_SIZE);
			}
		}
	}
}

void RenderingDeviceDriverDeko3D::_crumb_capture_buffers(LocalVector<CommandBufferInfo::Crumb::Draw::Buffer> &r_buffers, const CommandBufferInfo *p_cmd) {
	for (uint32_t i = 0; i < 16; i++) {
		if (p_cmd->bound_ubo[i].addr != 0) {
			r_buffers.push_back({ (uint8_t)i, true, p_cmd->bound_ubo[i].addr, p_cmd->bound_ubo[i].size });
		}
		if (p_cmd->bound_ssbo[i].addr != 0) {
			r_buffers.push_back({ (uint8_t)i, false, p_cmd->bound_ssbo[i].addr, p_cmd->bound_ssbo[i].size });
		}
	}
}

bool RenderingDeviceDriverDeko3D::_crumb_op_begin(CommandBufferInfo *p_cmd, const char *p_op, uint32_t p_x, uint32_t p_y, uint32_t p_z) {
	if (!gpu_breadcrumbs || p_cmd->current_framebuffer != nullptr) {
		return false; // Inside a render pass, the pass's own markers bracket it.
	}
	const uint32_t slot = _crumb_slot(p_cmd);
	if (slot == UINT32_MAX) {
		return false;
	}
	CommandBufferInfo::Crumb crumb;
	crumb.slot = slot;
	crumb.compute = true;
	crumb.op = p_op;
	crumb.groups[0] = p_x;
	crumb.groups[1] = p_y;
	crumb.groups[2] = p_z;
	if (p_cmd->current_pipeline != nullptr) {
		crumb.pipelines.push_back(p_cmd->current_pipeline);
	}
	if (strncmp(p_op, "dispatch", 8) == 0 || strncmp(p_op, "indirect dispatch", 17) == 0) {
		_crumb_capture_buffers(crumb.buffers, p_cmd);
		_crumb_capture_bound_textures(crumb.textures, p_cmd);
	}
	p_cmd->crumbs.push_back(crumb);
	_crumb_report(p_cmd, slot);
	return true;
}

void RenderingDeviceDriverDeko3D::_crumb_op_end(CommandBufferInfo *p_cmd) {
	if (p_cmd->crumbs.is_empty() || !p_cmd->crumbs[p_cmd->crumbs.size() - 1].compute) {
		return;
	}
	// The report must wait for the command itself, not just for it to be issued.
	dkCmdBufBarrier(p_cmd->cmd_buf, DkBarrier_Full, 0);
	_crumb_report(p_cmd, p_cmd->crumbs[p_cmd->crumbs.size() - 1].slot + 1);
}

String RenderingDeviceDriverDeko3D::_texture_crumb_detail(const TextureInfo *p_texture) {
	if (p_texture == nullptr) {
		return "(null)";
	}
	return vformat("%x %dx%dx%d fmt %d dk %d type %d mips %d layers %d flags 0x%x%s", (uint64_t)p_texture, p_texture->width, p_texture->height,
			p_texture->depth, (int)p_texture->format, (int)p_texture->dk_format, (int)p_texture->type, p_texture->mipmaps, p_texture->layers,
			p_texture->image_flags, p_texture->is_view ? " view" : "");
}

void RenderingDeviceDriverDeko3D::_print_crumb_texture(const char *p_what, const CommandBufferInfo::Crumb::Draw::Texture &p_texture) {
	if (p_texture.gpu_addr == 0) {
		print_line(vformat("Switch:     %s %d: no texture recorded.", p_what, p_texture.slot));
		return;
	}
	// Also flag an address 4 GiB above the texture: a negative offset computed in 32 bits lands there.
	const uint64_t fault = RenderingContextDriverDeko3D::gpu_fault_address;
	const bool inside = fault >= p_texture.gpu_addr && fault < p_texture.gpu_addr + p_texture.size;
	const bool wrapped = fault >= p_texture.gpu_addr + 0x100000000ULL - 0x40000000ULL && fault < p_texture.gpu_addr + 0x100000000ULL + p_texture.size;
	print_line(vformat("Switch:     %s %d: [0x%x, 0x%x) %dx%dx%d layers %d mips %d fmt %d dk type %d slice type %d slice layer %d mip %d%s%s", p_what,
			p_texture.slot, p_texture.gpu_addr, p_texture.gpu_addr + p_texture.size, p_texture.width, p_texture.height, p_texture.depth, p_texture.layers,
			p_texture.mipmaps, p_texture.format, p_texture.image_type, p_texture.view_type, p_texture.slice_layer, p_texture.slice_mipmap,
			p_texture.is_view ? " view" : "",
			inside ? " <- CONTAINS THE FAULT ADDRESS" : (wrapped ? vformat(" <- fault is %d bytes from base + 4 GiB (a negative 32-bit offset?)", (int64_t)(fault - p_texture.gpu_addr - 0x100000000ULL)) : String())));
	bool any = false;
	String words;
	for (uint32_t i = 0; i < 8; i++) {
		any = any || p_texture.descriptor[i] != 0;
		words += vformat(" %08x", p_texture.descriptor[i]);
	}
	if (any) {
		print_line("Switch:       header words:" + words);
	}
	// What the GPU read: the memory now (written by nothing but the GPU since the recording).
	if (p_texture.live_descriptor != nullptr) {
		const uint32_t *now = (const uint32_t *)p_texture.live_descriptor;
		if (memcmp(now, p_texture.descriptor, sizeof(p_texture.descriptor)) != 0) {
			String now_words;
			for (uint32_t i = 0; i < 8; i++) {
				now_words += vformat(" %08x", now[i]);
			}
			print_line("Switch:       header now:  " + now_words + "  <- CHANGED SINCE IT WAS WRITTEN");
		} else {
			print_line("Switch:       header unchanged in memory.");
		}
	}
	if (p_texture.sampler_index != UINT32_MAX) {
		String sampler_words;
		for (uint32_t i = 0; i < 8; i++) {
			sampler_words += vformat(" %08x", p_texture.sampler_descriptor[i]);
		}
		print_line(vformat("Switch:       sampler %d:%s", p_texture.sampler_index, sampler_words));
	}
}

void RenderingDeviceDriverDeko3D::_report_crumbs() {
	if (crumb_memblock == nullptr) {
		return;
	}
	const uint64_t *reports = (const uint64_t *)dkMemBlockGetCpuAddr(crumb_memblock);
	auto reached = [&](uint32_t p_slot) { return p_slot != UINT32_MAX && reports[p_slot * 2 + 1] != 0; };
	for (const CrumbSubmission &record : crumb_history) {
		if (record.submit == UINT64_MAX || record.submit < completed_submits) {
			continue;
		}
		print_line(vformat("Switch: submission %d had %d render passes; end of recording %s.", record.submit, record.crumbs.size(),
				reached(record.end_slot) ? "reached" : "not reached"));
		// Memory a stray GPU write would corrupt into a texture-unit fault later: the texture headers and samplers.
		const uint64_t pool_gpu = sampler_pool_memblock != nullptr ? dkMemBlockGetGpuAddr(sampler_pool_memblock) : 0;
		const uint64_t pool_size = sampler_pool_memblock != nullptr ? dkMemBlockGetSize(sampler_pool_memblock) : 0;
		print_line(vformat("Switch:   texture headers [0x%x, 0x%x), samplers [0x%x, 0x%x).", record.descriptor_table_gpu,
				record.descriptor_table_gpu + record.descriptor_table_size, pool_gpu, pool_gpu + pool_size));
		auto near_range = [](uint64_t p_addr, uint64_t p_size, uint64_t p_base, uint64_t p_range) {
			// Overlapping, or ending within 1 MiB below (an overrun lands there).
			return p_range != 0 && p_addr < p_base + p_range && p_addr + p_size + 0x100000 > p_base;
		};
		for (uint32_t i = 0; i < record.crumbs.size(); i++) {
			const CommandBufferInfo::Crumb &crumb = record.crumbs[i];
			for (const CommandBufferInfo::Crumb::Draw::Buffer &buffer : crumb.buffers) {
				const bool headers = near_range(buffer.gpu_addr, buffer.size, record.descriptor_table_gpu, record.descriptor_table_size);
				const bool samplers = near_range(buffer.gpu_addr, buffer.size, pool_gpu, pool_size);
				if (headers || samplers) {
					const ShaderInfo *shader = crumb.pipelines.is_empty() ? nullptr : (const ShaderInfo *)crumb.pipelines[0]->shader.id;
					print_line(vformat("Switch:   pass %d (%s) %s buffer %d [0x%x, 0x%x) overlaps or sits just below the %s.", i, shader ? shader->name : String("?"),
							buffer.uniform ? "uniform" : "storage", buffer.slot, buffer.gpu_addr, buffer.gpu_addr + buffer.size, headers ? "texture headers" : "samplers"));
				}
			}
		}
		bool reported_dispatch = false;
		for (uint32_t i = 0; i < record.crumbs.size(); i++) {
			const CommandBufferInfo::Crumb &crumb = record.crumbs[i];
			const bool began = reached(crumb.slot);
			const bool ended = reached(crumb.slot + 1);
			String pipelines;
			for (const PipelineInfo *pipeline : crumb.pipelines) {
				const ShaderInfo *shader = (const ShaderInfo *)pipeline->shader.id;
				pipelines += vformat(" %s/%x", shader ? shader->name : String("?"), (uint64_t)pipeline);
			}
			if (crumb.compute && !ended && !reported_dispatch && !crumb.buffers.is_empty()) {
				// Compute runs in its own pipe: the 3D-side markers can say "not started" while it already ran and faulted.
				reported_dispatch = true;
				print_line(vformat("Switch:   pass %d is the first dispatch not marked finished; what it had bound:", i));
				const uint64_t fault = RenderingContextDriverDeko3D::gpu_fault_address;
				for (const CommandBufferInfo::Crumb::Draw::Buffer &buffer : crumb.buffers) {
					const bool inside = fault >= buffer.gpu_addr && fault < buffer.gpu_addr + buffer.size;
					print_line(vformat("Switch:     %s buffer %d: [0x%x, 0x%x) %d bytes%s", buffer.uniform ? "uniform" : "storage", buffer.slot, buffer.gpu_addr,
							buffer.gpu_addr + buffer.size, buffer.size, inside ? " <- CONTAINS THE FAULT ADDRESS" : ""));
					// The data the shader read (as it is now): counts and indices that drive its loops show up here.
					const uint8_t *contents = _cpu_pointer_for_gpu(buffer.gpu_addr);
					if (contents != nullptr) {
						const uint32_t words = MIN(buffer.size, 256u) / 4;
						for (uint32_t w = 0; w < words; w += 8) {
							String line;
							for (uint32_t k = w; k < MIN(w + 8, words); k++) {
								line += vformat(" %08x", ((const uint32_t *)contents)[k]);
							}
							print_line(vformat("Switch:       +%03x:%s", w * 4, line));
						}
					}
				}
				for (const CommandBufferInfo::Crumb::Draw::Texture &tex : crumb.textures) {
					_print_crumb_texture(tex.storage ? "image" : "texture", tex);
				}
			}
			if (crumb.compute) {
				if (crumb.groups[0] != 0) {
					print_line(vformat("Switch:   pass %d %s: %s %dx%dx%d:%s", i, ended ? "completed" : (began ? "STARTED, NOT FINISHED" : "not started"),
							crumb.op, crumb.groups[0], crumb.groups[1], crumb.groups[2], pipelines));
				} else {
					print_line(vformat("Switch:   pass %d %s: %s%s%s", i, ended ? "completed" : (began ? "STARTED, NOT FINISHED" : "not started"),
							crumb.op, crumb.detail.is_empty() ? "" : " ", crumb.detail));
				}
				continue;
			}
			print_line(vformat("Switch:   pass %d %s: %dx%d%s formats %d %d %d %d, %d draws, pipelines:%s", i,
					ended ? "completed" : (began ? "STARTED, NOT FINISHED" : "not started"), crumb.width, crumb.height,
					crumb.swapchain ? " swapchain" : "", (int)crumb.formats[0], (int)crumb.formats[1], (int)crumb.formats[2], (int)crumb.formats[3],
					crumb.draws, pipelines));
			if (began && !ended) {
				uint32_t finished = 0;
				bool detailed = false;
				for (const CommandBufferInfo::Crumb::Draw &draw : crumb.draw_crumbs) {
					const ShaderInfo *draw_shader = draw.pipeline ? (const ShaderInfo *)draw.pipeline->shader.id : nullptr;
					print_line(vformat("Switch:     draw %s: %x %s count %d instances %d first %d first instance %d, push %08x %08x %08x %08x %08x %08x %08x %08x.",
							reached(draw.slot) ? "finished" : "NOT FINISHED", (uint64_t)draw.pipeline, draw_shader ? draw_shader->name : String("?"), draw.count, draw.instances,
							draw.first, draw.first_instance, draw.push[0], draw.push[1], draw.push[2], draw.push[3], draw.push[4], draw.push[5], draw.push[6], draw.push[7]));
					if (reached(draw.slot)) {
						finished++;
						continue;
					}
					if (detailed) {
						continue;
					}
					detailed = true;
					const ShaderInfo *shader = draw.pipeline ? (const ShaderInfo *)draw.pipeline->shader.id : nullptr;
					print_line(vformat("Switch:     first unfinished draw (after %d finished): %s/%x %s count %d instances %d first %d vertex offset %d first instance %d, vtx 0x%x, idx 0x%x (%s).",
							finished, shader ? shader->name : String("?"), (uint64_t)draw.pipeline, draw.indexed ? "indexed" : "direct", draw.count, draw.instances, draw.first,
							draw.vertex_offset, draw.first_instance, draw.vtx_addr, draw.idx_addr, draw.idx_32 ? "u32" : "u16"));
					String push;
					for (uint32_t w = 0; w < 16; w++) {
						push += vformat(" %08x", draw.push[w]);
					}
					print_line("Switch:     push constants:" + push);
					print_line(vformat("Switch:     vertex format: %d attributes over %d buffers.", draw.vertex_attribs, draw.vertex_buffers));
					print_line(vformat("Switch:     viewport (%d, %d) %dx%d, scissor (%d, %d) %dx%d; pass render area (%d, %d) %dx%d.", draw.viewport.position.x,
							draw.viewport.position.y, draw.viewport.size.x, draw.viewport.size.y, draw.scissor.position.x, draw.scissor.position.y,
							draw.scissor.size.x, draw.scissor.size.y, crumb.render_area.position.x, crumb.render_area.position.y, crumb.render_area.size.x,
							crumb.render_area.size.y));
					for (const CommandBufferInfo::Crumb::Draw::Texture &tex : draw.textures) {
						_print_crumb_texture(tex.storage ? "image" : "texture", tex);
					}
					for (const CommandBufferInfo::Crumb::Draw::Texture &tex : crumb.attachments) {
						_print_crumb_texture("attachment", tex);
					}
					const uint64_t fault = RenderingContextDriverDeko3D::gpu_fault_address;
					for (const CommandBufferInfo::Crumb::Draw::Buffer &buffer : draw.buffers) {
						const bool inside = fault >= buffer.gpu_addr && fault < buffer.gpu_addr + buffer.size;
						print_line(vformat("Switch:     %s buffer %d: [0x%x, 0x%x) %d bytes%s", buffer.uniform ? "uniform" : "storage", buffer.slot, buffer.gpu_addr,
								buffer.gpu_addr + buffer.size, buffer.size, inside ? " <- CONTAINS THE FAULT ADDRESS" : ""));
						// Small buffers (push and specialization constants, per-draw data) as they are now.
						const uint8_t *contents = buffer.size <= 4096 ? _cpu_pointer_for_gpu(buffer.gpu_addr) : nullptr;
						if (contents != nullptr) {
							const uint32_t words = MIN(buffer.size, 256u) / 4;
							for (uint32_t w = 0; w < words; w += 8) {
								String line;
								for (uint32_t k = w; k < MIN(w + 8, words); k++) {
									line += vformat(" %08x", ((const uint32_t *)contents)[k]);
								}
								print_line(vformat("Switch:       +%03x:%s", w * 4, line));
							}
						}
					}
					String uniforms;
					for (uint32_t u = 0; u < draw.uniforms.size(); u++) {
						const uint32_t packed = draw.uniforms[u];
						const uint32_t slot = draw.uniform_slots[u];
						uniforms += vformat(" %d:%d/t%d%s->%s", packed >> 24, (packed >> 16) & 0xFF, (packed >> 8) & 0xFF, (packed & 0xFF) ? "(empty)" : "",
								slot == UINT32_MAX ? String("-") : vformat("%x", slot));
					}
					print_line("Switch:     bound uniforms (set:binding/type->slot):" + uniforms);
				}
			}
		}
	}
}

const uint8_t *RenderingDeviceDriverDeko3D::_cpu_pointer_for_gpu(uint64_t p_address) const {
	for (const KeyValue<DkMemBlock, MemBlockRecord> &E : live_mem_blocks) {
		const MemBlockRecord &record = E.value;
		if (p_address >= record.gpu_address && p_address < record.gpu_address + record.size) {
			const uint8_t *cpu = (const uint8_t *)dkMemBlockGetCpuAddr(E.key);
			return cpu != nullptr ? cpu + (p_address - record.gpu_address) : nullptr;
		}
	}
	return nullptr;
}

void RenderingDeviceDriverDeko3D::_report_gpu_fault() {
	const uint64_t address = RenderingContextDriverDeko3D::gpu_fault_address;
	if (address == 0) {
		return;
	}
	const uintptr_t anchor = (uintptr_t)&_deko3d_code_anchor;
	print_line(vformat("Switch: GPU fault at 0x%x, submission %d (%d completed), %d live memblocks; call sites are relative to _deko3d_code_anchor.",
			address, submit_count, completed_submits, live_mem_blocks.size()));
	auto describe = [&](const char *p_what, const MemBlockRecord &p_record) {
		print_line(vformat("Switch:   %s [0x%x, 0x%x) %d bytes, flags 0x%x, created at submission %d by anchor%+d, destroyed at %d; fault offset %d.",
				p_what, p_record.gpu_address, p_record.gpu_address + p_record.size, p_record.size, p_record.flags, p_record.created_submit,
				(int64_t)(p_record.caller - anchor), p_record.destroyed_submit, (int64_t)(address - p_record.gpu_address)));
	};

	const MemBlockRecord *below = nullptr;
	const MemBlockRecord *above = nullptr;
	bool inside_live = false;
	for (const KeyValue<DkMemBlock, MemBlockRecord> &E : live_mem_blocks) {
		const MemBlockRecord &record = E.value;
		if (address >= record.gpu_address && address < record.gpu_address + record.size) {
			describe("inside live block", record);
			inside_live = true;
		} else if (record.gpu_address + record.size <= address) {
			if (below == nullptr || record.gpu_address > below->gpu_address) {
				below = &record;
			}
		} else if (record.gpu_address > address) {
			if (above == nullptr || record.gpu_address < above->gpu_address) {
				above = &record;
			}
		}
	}
	for (const MemBlockRecord &record : destroyed_mem_blocks) {
		if (address >= record.gpu_address && address < record.gpu_address + record.size) {
			describe("inside destroyed block", record);
		}
	}

	auto describe_image = [&](const char *p_what, const ImageRecord &p_record) {
		print_line(vformat("Switch:   %s [0x%x, 0x%x) %d bytes (memblock 0x%x), %dx%dx%d layers %d mips %d fmt %d dk type %d, created at submission %d, destroyed at %d; fault offset %d.",
				p_what, p_record.gpu_address, p_record.gpu_address + p_record.size, p_record.size, p_record.block_address, p_record.width, p_record.height,
				p_record.depth, p_record.layers, p_record.mipmaps, p_record.format, p_record.image_type, p_record.created_submit, p_record.destroyed_submit,
				(int64_t)(address - p_record.gpu_address)));
	};
	const ImageRecord *image_below = nullptr;
	const ImageRecord *image_above = nullptr;
	bool inside_image = false;
	for (const KeyValue<const void *, ImageRecord> &E : live_images) {
		const ImageRecord &record = E.value;
		if (address >= record.gpu_address && address < record.gpu_address + record.size) {
			describe_image("inside live image", record);
			inside_image = true;
		} else if (record.gpu_address + record.size <= address) {
			if (image_below == nullptr || record.gpu_address > image_below->gpu_address) {
				image_below = &record;
			}
		} else if (image_above == nullptr || record.gpu_address < image_above->gpu_address) {
			image_above = &record;
		}
	}
	for (const ImageRecord &record : destroyed_images) {
		if (address >= record.gpu_address && address < record.gpu_address + record.size) {
			describe_image("inside destroyed image", record);
			inside_image = true;
		}
	}
	if (!inside_image) {
		if (image_below != nullptr) {
			describe_image("nearest live image below", *image_below);
		}
		if (image_above != nullptr) {
			describe_image("nearest live image above", *image_above);
		}
	}
	if (!inside_live) {
		if (below != nullptr) {
			describe("nearest live block below", *below);
		}
		if (above != nullptr) {
			describe("nearest live block above", *above);
		}
	}
}

DkImageView *RenderingDeviceDriverDeko3D::TextureInfo::view_get(uint32_t p_mipmap, uint32_t p_layer, bool p_force_2d) {
	const uint64_t key = ((uint64_t)p_mipmap << 32) | p_layer | (p_force_2d ? (1ULL << 63) : 0);
	for (uint32_t i = 0; i < view_keys.size(); i++) {
		if (view_keys[i] == key) {
			return &views[i];
		}
	}

	// `RenderingDevice` already adds a slice's base mip and layer before calling the driver, so these are
	// absolute within the image.
	DkImageView view;
	dkImageViewDefaults(&view, &image);
	view.format = view_format;
	view.mipLevelOffset = (uint8_t)p_mipmap;
	view.mipLevelCount = 1;
	// deko3d rejects layer ranges on 3D images (the slice is addressed by the image rect's `z`) and on
	// non-layered ones.
	if (is_layered()) {
		view.layerOffset = (uint16_t)p_layer;
		view.layerCount = 1;
	}
	if (p_force_2d) {
		view.type = image_type == DkImageType_2DMSArray ? DkImageType_2DMS : DkImageType_2D;
	}
	view_keys.push_back(key);
	views.push_back(view);
	return &views[views.size() - 1];
}

DkImageView *RenderingDeviceDriverDeko3D::TextureInfo::view_get_sampled() {
	const uint64_t key = 1ULL << 62;
	for (uint32_t i = 0; i < view_keys.size(); i++) {
		if (view_keys[i] == key) {
			return &views[i];
		}
	}

	// Defaults describe the whole image: every mip and every layer.
	DkImageView view;
	dkImageViewDefaults(&view, &image);
	view.format = view_format;
	for (int i = 0; i < 4; i++) {
		view.swizzle[i] = swizzle[i];
	}
	if (is_view) {
		view.mipLevelOffset = (uint8_t)slice_mipmap;
		view.mipLevelCount = (uint8_t)MAX(mipmaps, 1u);
		if (is_layered()) {
			view.layerOffset = (uint16_t)slice_layer;
			view.layerCount = (uint16_t)MAX(layers, 1u);
		}
		if (slice_view_type != DkImageType_None) {
			view.type = slice_view_type;
		}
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
		_mem_block_destroy(p_block);
		return;
	}
	deferred_frees.push_back({ p_block, submit_count });
}

void RenderingDeviceDriverDeko3D::_poll_completed_submits() {
	// Advance over every submission whose fence has signaled. A zero timeout only polls; a recycled record
	// belongs to a submission so old that it has certainly completed.
	while (completed_submits < submit_count) {
		SubmitFence &record = submit_fences[completed_submits % SUBMIT_FENCE_COUNT];
		if (record.submit == completed_submits && dkFenceWait(&record.fence, 0) != DkResult_Success) {
			break;
		}
		completed_submits++;
	}
}

uint32_t RenderingDeviceDriverDeko3D::_timestamp_write(DkCmdBuf p_cmd_buf) {
	if (!gpu_timing) {
		return UINT32_MAX;
	}
	if (timestamp_memblock == nullptr) {
		timestamp_memblock = _mem_block_create(TIMESTAMP_SLOTS * 16, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
		if (timestamp_memblock == nullptr) {
			return UINT32_MAX;
		}
	}
	const uint32_t slot = timestamp_next;
	timestamp_next = (timestamp_next + 1) % TIMESTAMP_SLOTS;
	dkCmdBufReportCounter(p_cmd_buf, DkCounter_Timestamp, dkMemBlockGetGpuAddr(timestamp_memblock) + slot * 16);
	return slot;
}

void RenderingDeviceDriverDeko3D::_collect_timestamps() {
	if (timestamp_memblock == nullptr) {
		return;
	}
	// A report is 16 bytes: the counter value, then the GPU timestamp. GPU ticks run at 614.4 MHz
	// (deko3d's `dkTimestampToNs`: ticks * 625 / 384), not one per nanosecond.
	const uint64_t *reports = (const uint64_t *)dkMemBlockGetCpuAddr(timestamp_memblock);
	uint32_t kept = 0;
	for (uint32_t i = 0; i < timestamp_pending.size(); i++) {
		const TimestampSpan &span = timestamp_pending[i];
		if (span.submit < completed_submits) {
			const uint64_t start = reports[span.start * 2 + 1];
			const uint64_t end = reports[span.end * 2 + 1];
			if (end > start) {
				const uint64_t ns = (end - start) * 625 / 384;
				if (span.pass < 0) {
					timing_gpu_busy_ns += ns;
				} else if (span.pass < (int32_t)TIMED_PASSES) {
					timing_pass_ns[span.pass] += ns;
				}
			}
		} else {
			timestamp_pending[kept++] = span;
		}
	}
	timestamp_pending.resize(kept);
}

void RenderingDeviceDriverDeko3D::_release_deferred_frees() {
	if (deferred_frees.is_empty()) {
		return;
	}
	// A block freed while submission N was being recorded may be used by N itself, so it waits for N.
	_poll_completed_submits();
	uint32_t kept = 0;
	for (uint32_t i = 0; i < deferred_frees.size(); i++) {
		if (deferred_frees[i].submit < completed_submits) {
			_mem_block_destroy(deferred_frees[i].block);
		} else {
			deferred_frees[kept++] = deferred_frees[i];
		}
	}
	deferred_frees.resize(kept);
}

void RenderingDeviceDriverDeko3D::_check_queue_error() {
	if (!queue_in_error_state && dkQueueIsInErrorState(queue)) {
		queue_in_error_state = true;
		WARN_PRINT("Switch: the deko3d queue entered an error state; GPU work is no longer submitted.");
		_report_gpu_fault();
		_report_crumbs();
	}
}

// Long enough that a slow frame is never mistaken for a hang, short enough to surface a real one.
static constexpr int64_t FENCE_TIMEOUT_NS = 2'000'000'000;

RenderingDeviceDriverDeko3D::RenderingDeviceDriverDeko3D(RenderingContextDriverDeko3D *p_context_driver) {
	context_driver = p_context_driver;
}

RenderingDeviceDriverDeko3D::~RenderingDeviceDriverDeko3D() {
	// The engine frees its resources before deleting the driver, but those frees are deferred until the
	// next submission, which never comes: release them now, once the GPU is done with them.
	if (queue != nullptr && !dkQueueIsInErrorState(queue)) {
		dkQueueWaitIdle(queue);
	}
	for (const DeferredFree &free : deferred_frees) {
		_mem_block_destroy(free.block);
	}
	deferred_frees.clear();
	if (spec_zero_memblock != nullptr) {
		_mem_block_destroy(spec_zero_memblock);
		spec_zero_memblock = nullptr;
	}
	if (timestamp_memblock != nullptr) {
		_mem_block_destroy(timestamp_memblock);
		timestamp_memblock = nullptr;
	}
	if (crumb_memblock != nullptr) {
		_mem_block_destroy(crumb_memblock);
		crumb_memblock = nullptr;
	}
	if (descriptor_ring != nullptr) {
		_mem_block_destroy(descriptor_ring);
		descriptor_ring = nullptr;
	}
	if (sampler_pool_memblock != nullptr) {
		_mem_block_destroy(sampler_pool_memblock);
		sampler_pool_memblock = nullptr;
	}
}

Error RenderingDeviceDriverDeko3D::initialize(uint32_t p_device_index, uint32_t p_frame_count) {
	ERR_FAIL_COND_V(p_device_index != 0, ERR_INVALID_PARAMETER);

	device = context_driver->get_device();
	queue = context_driver->get_queue();

	frame_count = CLAMP(p_frame_count, 1u, (uint32_t)Deko3DCommon::MAX_FRAMES);
	gpu_timing = OS::get_singleton()->get_cmdline_args().find("--switch-gpu-timing") != nullptr;
	for (const String &arg : OS::get_singleton()->get_cmdline_args()) {
		if (arg.begins_with("--switch-gpu-timing-passes=")) {
			timing_pass_report_count = (uint32_t)arg.trim_prefix("--switch-gpu-timing-passes=").to_int();
		}
	}
	gpu_breadcrumbs_lite = OS::get_singleton()->get_cmdline_args().find("--switch-gpu-breadcrumbs=lite") != nullptr;
	gpu_breadcrumbs = gpu_breadcrumbs_lite || OS::get_singleton()->get_cmdline_args().find("--switch-gpu-breadcrumbs") != nullptr;
	for (const String &arg : OS::get_singleton()->get_cmdline_args()) {
		if (arg.begins_with("--switch-gpu-serialize-draw=")) {
			const String range = arg.trim_prefix("--switch-gpu-serialize-draw=");
			gpu_serialize_first_draw = range.get_slice("-", 0).to_int();
			gpu_serialize_last_draw = range.get_slice_count("-") > 1 ? (uint32_t)range.get_slice("-", 1).to_int() : gpu_serialize_first_draw;
			continue;
		}
		if (arg.begins_with("--switch-gpu-serialize-size=")) {
			const String range = arg.trim_prefix("--switch-gpu-serialize-size=");
			gpu_serialize_min_width = range.get_slice("-", 0).to_int();
			gpu_serialize_max_width = range.get_slice_count("-") > 1 ? (uint32_t)range.get_slice("-", 1).to_int() : UINT32_MAX;
			continue;
		}
		if (arg.begins_with("--switch-gpu-serialize-shader=")) {
			gpu_serialize_shaders = arg.trim_prefix("--switch-gpu-serialize-shader=").split(",", false);
			continue;
		}
		if (arg.begins_with("--switch-gpu-serialize")) {
			// --switch-gpu-serialize[=draw|compute][:BLDIS]
			String mode = arg.trim_prefix("--switch-gpu-serialize").trim_prefix("=");
			if (mode.contains(":")) {
				const String letters = mode.get_slice(":", 1);
				mode = mode.get_slice(":", 0);
				gpu_serialize_barrier = letters.contains("B") || letters.contains("F") || letters.contains("P");
				gpu_serialize_barrier_mode = letters.contains("F") ? DkBarrier_Fragments : (letters.contains("P") ? DkBarrier_Primitives : DkBarrier_Full);
				gpu_serialize_invalidate = (letters.contains("L") ? DkInvalidateFlags_L2Cache : 0) | (letters.contains("D") ? DkInvalidateFlags_Descriptors : 0) | (letters.contains("I") ? DkInvalidateFlags_Image : 0) | (letters.contains("S") ? DkInvalidateFlags_Shader : 0);
			}
			if (mode == "pass") {
				gpu_serialize_pass_begin = true;
				continue;
			}
			if (mode == "after-compute") {
				gpu_serialize_after_dispatch = true;
				continue;
			}
			gpu_serialize_draws = gpu_serialize_draws || mode != "compute";
			gpu_serialize_dispatches = gpu_serialize_dispatches || mode != "draw";
		}
	}
	trace_draws = OS::get_singleton()->get_cmdline_args().find("--switch-trace-draws") != nullptr;
	order_draws = OS::get_singleton()->get_cmdline_args().find("--switch-no-draw-barrier") == nullptr;
	gpu_serialize = gpu_serialize_draws || gpu_serialize_dispatches || gpu_serialize_after_dispatch || gpu_serialize_pass_begin;
	debug_compute_texture_override = OS::get_singleton()->get_cmdline_args().find("--switch-debug-compute-texture-override") != nullptr;
	if (debug_compute_texture_override) {
		print_line("Switch: compute texture bindings all point at one 2D texture (--switch-debug-compute-texture-override).");
	}
	for (const String &arg : OS::get_singleton()->get_cmdline_args()) {
		if (arg.begins_with("--switch-debug-skip-shader=")) {
			debug_skip_shaders = arg.trim_prefix("--switch-debug-skip-shader=").split(",", false);
			print_line(vformat("Switch: skipping draws and dispatches of shaders matching %s (--switch-debug-skip-shader).", String(", ").join(debug_skip_shaders)));
		}
		if (arg.begins_with("--switch-debug-bind-only=")) {
			debug_bind_only_shaders = arg.trim_prefix("--switch-debug-bind-only=").split(",", false);
			print_line(vformat("Switch: draws and dispatches of shaders matching %s bind everything but do not launch (--switch-debug-bind-only).", String(", ").join(debug_bind_only_shaders)));
		}
	}
	if (gpu_serialize) {
		print_line("Switch: every draw and dispatch waits for the previous one, with all GPU caches invalidated (--switch-gpu-serialize).");
	}

	capabilities.device_family = DEVICE_UNKNOWN;
	capabilities.version_major = 1;
	capabilities.version_minor = 0;

	return OK;
}

/****************/
/**** MEMORY ****/
/****************/

RDD::BufferID RenderingDeviceDriverDeko3D::buffer_create(uint64_t p_size, BitField<BufferUsageBits> p_usage, MemoryAllocationType p_allocation_type, uint64_t p_frames_drawn) {
	const bool dynamic = p_usage.has_flag(BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT);
	// A dynamic buffer is a ring of per-frame slices, and a uniform binding must start on a
	// `DK_UNIFORM_BUF_ALIGNMENT` boundary: any slice whose size is not a multiple of it leaves every
	// later frame's slice misaligned, which deko3d reports as a GPU timeout rather than as an error.
	const uint64_t slice_size = dynamic ? Deko3DCommon::align_up(p_size, Deko3DCommon::UNIFORM_BUFFER_ALIGNMENT) : p_size;
	const uint64_t total_size = dynamic ? slice_size * frame_count : p_size;

	// Buffers live in GPU-visible memory; the CPU side is mapped when the buffer is host-writable.
	uint32_t flags = DkMemBlockFlags_GpuCached;
	// Every buffer stays CPU-mapped: the engine writes small buffers (uniforms, vertex data) through the CPU
	// as often as through the copy engine, and a GPU-only buffer cannot be inspected when something is wrong.
	flags |= DkMemBlockFlags_CpuUncached;

	BufferInfo *buffer = buffers_allocator.alloc();
	buffer->size = slice_size;
	buffer->dynamic = dynamic;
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
	buffer->cpu_addr = (flags & DkMemBlockFlags_CpuUncached) ? (uint8_t *)dkMemBlockGetCpuAddr(buffer->memblock) : nullptr;
	// The engine creates buffers without data and relies on them starting zeroed, which desktop drivers do
	// by handing out fresh pages. deko3d memory comes from the reused heap: a particle buffer left with
	// whatever was there before (loaded code, freed shaders) sends the particle shader through garbage
	// indices, and the GPU faults on the resulting reads.
	if (buffer->cpu_addr != nullptr) {
		memset(buffer->cpu_addr, 0, total_size);
	}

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
	ERR_FAIL_COND_V_MSG(buffer->last_frame_mapped == p_frames_drawn, nullptr, "Switch: a dynamic buffer must only be mapped once per frame.");
	buffer->last_frame_mapped = p_frames_drawn;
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

// deko3d picks a block-linear tile size from 1.5x the image's height (or depth), and its storage size
// then shrinks that tile to fit each level. Image views only apply the shrink for `mipLevelOffset != 0`,
// so for mip 0 of a short image (heights 6-8, or small depths) copies, blits and render targets use a tile
// twice as tall as the storage: the copy engine then writes past the end of the image, into whatever the
// heap holds next. Passing the already-shrunk size as a custom tile size makes every path agree.
static uint32_t _deko3d_tile_shift_for(uint32_t p_rows_or_slices, uint32_t p_unit) {
	const uint32_t with_half = p_rows_or_slices + p_rows_or_slices / 2;
	const uint32_t units = p_unit == 8 ? (with_half + 7) / 8 : with_half;
	uint32_t shift = units >= 16 ? 4 : units >= 8 ? 3 : units >= 4 ? 2 : units >= 2 ? 1 : 0;
	// Mirror of deko3d's adjustTileSize(): shrink while half the tile already covers the level.
	if (shift != 0) {
		uint32_t covered = p_unit << (shift - 1);
		if (covered >= p_rows_or_slices) {
			while (--shift) {
				covered >>= 1;
				if (covered < p_rows_or_slices) {
					break;
				}
			}
		}
	}
	return shift;
}

void RenderingDeviceDriverDeko3D::_texture_apply_view(TextureInfo *p_texture, const TextureView &p_view) {
	if (p_view.format != DATA_FORMAT_MAX) {
		const DkImageFormat dk_format = Deko3DCommon::image_format(p_view.format);
		p_texture->view_format = dk_format != p_texture->dk_format ? dk_format : DkImageFormat_None;
	}
	const TextureSwizzle components[4] = { p_view.swizzle_r, p_view.swizzle_g, p_view.swizzle_b, p_view.swizzle_a };
	const DkImageSwizzle identity[4] = { DkImageSwizzle_Red, DkImageSwizzle_Green, DkImageSwizzle_Blue, DkImageSwizzle_Alpha };
	for (int i = 0; i < 4; i++) {
		switch (components[i]) {
			case TEXTURE_SWIZZLE_ZERO:
				p_texture->swizzle[i] = DkImageSwizzle_Zero;
				break;
			case TEXTURE_SWIZZLE_ONE:
				p_texture->swizzle[i] = DkImageSwizzle_One;
				break;
			case TEXTURE_SWIZZLE_R:
				p_texture->swizzle[i] = DkImageSwizzle_Red;
				break;
			case TEXTURE_SWIZZLE_G:
				p_texture->swizzle[i] = DkImageSwizzle_Green;
				break;
			case TEXTURE_SWIZZLE_B:
				p_texture->swizzle[i] = DkImageSwizzle_Blue;
				break;
			case TEXTURE_SWIZZLE_A:
				p_texture->swizzle[i] = DkImageSwizzle_Alpha;
				break;
			default:
				p_texture->swizzle[i] = identity[i];
				break;
		}
	}
}

RDD::TextureSamples RenderingDeviceDriverDeko3D::texture_get_nearest_supported_samples(const TextureFormat &p_format) {
	// deko3d's multisample modes stop at 8x (`DkMsMode_8x`).
	return MIN(p_format.samples, TEXTURE_SAMPLES_8);
}

RDD::TextureID RenderingDeviceDriverDeko3D::texture_create(const TextureFormat &p_format, const TextureView &p_view) {
	const DkImageFormat dk_format = Deko3DCommon::image_format(p_format.format);
	ERR_FAIL_COND_V_MSG(dk_format == DkImageFormat_None, TextureID(), vformat("Switch: unsupported texture format %s.", FORMAT_NAMES[p_format.format]));

	TextureInfo *texture = textures_allocator.alloc();
	texture->dk_format = dk_format;
	texture->format = p_format.format;
	_texture_apply_view(texture, p_view);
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

	// The image type decides what deko3d allocates: a plain 2D type keeps a single layer and a single
	// sample whatever `dimensions[2]` and `msMode` say, so arrays and multisampled targets need their own
	// types, or writes to later layers (and every sample but the first) land past the image.
	const bool multisampled = p_format.samples != TEXTURE_SAMPLES_1;
	const uint32_t layers = MAX(p_format.array_layers, 1u);
	layout_maker.dimensions[0] = p_format.width;
	switch (p_format.texture_type) {
		case TEXTURE_TYPE_1D:
			layout_maker.type = DkImageType_1D;
			break;
		case TEXTURE_TYPE_1D_ARRAY:
			// deko3d reads a 1D array's layer count from the second dimension.
			layout_maker.type = DkImageType_1DArray;
			layout_maker.dimensions[1] = layers;
			break;
		case TEXTURE_TYPE_3D:
			layout_maker.type = DkImageType_3D;
			layout_maker.dimensions[1] = p_format.height;
			layout_maker.dimensions[2] = p_format.depth;
			break;
		case TEXTURE_TYPE_CUBE:
			layout_maker.type = DkImageType_Cubemap;
			layout_maker.dimensions[1] = p_format.height;
			break;
		case TEXTURE_TYPE_CUBE_ARRAY:
			// deko3d multiplies a cube array's count by six itself; Godot counts faces.
			layout_maker.type = DkImageType_CubemapArray;
			layout_maker.dimensions[1] = p_format.height;
			layout_maker.dimensions[2] = MAX(layers / 6, 1u);
			break;
		case TEXTURE_TYPE_2D_ARRAY:
			layout_maker.type = multisampled ? DkImageType_2DMSArray : DkImageType_2DArray;
			layout_maker.dimensions[1] = p_format.height;
			layout_maker.dimensions[2] = layers;
			break;
		default:
			layout_maker.type = multisampled ? DkImageType_2DMS : DkImageType_2D;
			layout_maker.dimensions[1] = p_format.height;
			break;
	}
	if (multisampled) {
		layout_maker.mipLevels = 1;
	}

	// The engine clears textures by binding them as render targets, so every image is created renderable
	// (binding one that lacks DkImageFlags_UsageRender faults the GPU instead of failing cleanly).
	// Formats that cannot be render targets (block-compressed, RGB9E5, 4/5-bit packed, ...) never are: deko3d
	// rejects the flag on them even in release builds.
	if (Deko3DCommon::format_can_render(texture->dk_format)) {
		layout_maker.flags |= DkImageFlags_UsageRender;
	}
	// Likewise for uploads: any texture can be the destination of a buffer copy (the engine does not
	// advertise which ones will be), and a copy into an image without this flag faults the queue. The
	// flag is invalid for 3D images, which are uploaded another way.
	if (p_format.texture_type != TEXTURE_TYPE_3D && Deko3DCommon::format_can_use_2d_engine(texture->dk_format)) {
		layout_maker.flags |= DkImageFlags_Usage2DEngine;
	}
	if ((p_format.usage_bits & TEXTURE_USAGE_STORAGE_BIT) && Deko3DCommon::format_can_load_store(texture->dk_format)) {
		layout_maker.flags |= DkImageFlags_UsageLoadStore;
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

	if (layout_maker.type != DkImageType_1D && layout_maker.type != DkImageType_1DArray) {
		const bool is_3d = layout_maker.type == DkImageType_3D;
		uint32_t extent;
		if (is_3d) {
			extent = layout_maker.dimensions[2];
		} else {
			// Height in format blocks, times the vertical sample count, as deko3d measures it.
			uint32_t block_w = 1, block_h = 1;
			get_compressed_image_format_block_dimensions(p_format.format, block_w, block_h);
			const uint32_t samples = TEXTURE_SAMPLES_COUNT[p_format.samples];
			const uint32_t samples_y = samples >= 4 ? 2 : 1;
			extent = ((p_format.height + block_h - 1) / block_h) * samples_y;
		}
		layout_maker.flags |= DkImageFlags_CustomTileSize;
		layout_maker.tileSize = (DkTileSize)_deko3d_tile_shift_for(MAX(extent, 1u), is_3d ? 1 : 8);
	}

	dkImageLayoutInitialize(&texture->layout, &layout_maker);
	texture->image_flags = layout_maker.flags;
	texture->image_type = layout_maker.type;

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
	// Fresh memory holds whatever the heap held before; a render target sampled before its first render (a
	// viewport texture during the first frames) would show it as garbage. Zero is black in every format.
	memset(dkMemBlockGetCpuAddr(texture->memblock), 0, Deko3DCommon::align_up(texture->allocation_size, DK_MEMBLOCK_ALIGNMENT));

	const uint32_t block_base = (uint32_t)dkMemBlockGetGpuAddr(texture->memblock);
	const uint32_t image_offset = Deko3DCommon::align_up(block_base, image_alignment) - block_base;
	dkImageInitialize(&texture->image, &texture->layout, texture->memblock, image_offset);
	{
		ImageRecord record;
		record.gpu_address = dkImageGetGpuAddr(&texture->image);
		record.size = dkImageLayoutGetSize(&texture->layout);
		record.block_address = dkMemBlockGetGpuAddr(texture->memblock);
		record.width = texture->width;
		record.height = texture->height;
		record.depth = texture->depth;
		record.layers = texture->layers;
		record.mipmaps = texture->mipmaps;
		record.format = (uint32_t)texture->format;
		record.image_type = (uint32_t)texture->image_type;
		record.created_submit = submit_count;
		live_images.insert(texture, record);
	}

	return TextureID(texture);
}

RDD::TextureID RenderingDeviceDriverDeko3D::texture_create_from_extension(uint64_t p_native_texture, TextureType p_type, DataFormat p_format, uint32_t p_array_layers, bool p_depth_stencil, uint32_t p_mipmaps) {
	ERR_FAIL_V_MSG(TextureID(), "Switch: wrapping native textures is not implemented.");
}

RDD::TextureID RenderingDeviceDriverDeko3D::texture_create_shared(TextureID p_original_texture, const TextureView &p_view) {
	TextureInfo *original = texture_get(p_original_texture);
	ERR_FAIL_NULL_V(original, TextureID());

	TextureInfo *texture = textures_allocator.alloc();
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
	texture->image_flags = original->image_flags;
	texture->image_type = original->image_type;
	_texture_apply_view(texture, p_view);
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
	switch (p_slice_type) {
		case TEXTURE_SLICE_2D:
			info->slice_view_type = info->image_type == DkImageType_2DMSArray || info->image_type == DkImageType_2DMS ? DkImageType_2DMS : DkImageType_2D;
			break;
		case TEXTURE_SLICE_CUBEMAP:
			info->slice_view_type = DkImageType_Cubemap;
			break;
		case TEXTURE_SLICE_2D_ARRAY:
			info->slice_view_type = info->image_type == DkImageType_2DMSArray ? DkImageType_2DMSArray : DkImageType_2DArray;
			break;
		default:
			break;
	}
	return texture;
}

void RenderingDeviceDriverDeko3D::_texture_free(TextureInfo *p_texture) {
	if (!p_texture->is_view) {
		_defer_mem_block_free(p_texture->memblock);
		HashMap<const void *, ImageRecord>::Iterator E = live_images.find(p_texture);
		if (E) {
			ImageRecord record = E->value;
			record.destroyed_submit = submit_count;
			if (destroyed_images.size() < DESTROYED_MEM_BLOCK_HISTORY) {
				destroyed_images.push_back(record);
			} else {
				destroyed_images[destroyed_image_next] = record;
				destroyed_image_next = (destroyed_image_next + 1) % DESTROYED_MEM_BLOCK_HISTORY;
			}
			live_images.remove(E);
		}
	}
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
		usages.set_flag(TEXTURE_USAGE_CAN_UPDATE_BIT); // Uploads are buffer-to-image copies.
		usages.set_flag(TEXTURE_USAGE_CAN_COPY_FROM_BIT);
		usages.set_flag(TEXTURE_USAGE_CAN_COPY_TO_BIT);
		const DkImageFormat dk_format = Deko3DCommon::image_format(p_format);
		if (Deko3DCommon::format_can_render(dk_format)) {
			usages.set_flag(TEXTURE_USAGE_COLOR_ATTACHMENT_BIT);
		}
		if (Deko3DCommon::format_can_load_store(dk_format)) {
			usages.set_flag(TEXTURE_USAGE_STORAGE_BIT);
		}
		if (p_cpu_readable) {
			usages.set_flag(TEXTURE_USAGE_CPU_READ_BIT);
		}
	}
	return usages;
}

bool RenderingDeviceDriverDeko3D::texture_can_make_shared_with_format(TextureID p_texture, DataFormat p_format, bool &r_raw_reinterpretation) {
	r_raw_reinterpretation = false;
	const TextureInfo *texture = texture_get(p_texture);
	ERR_FAIL_NULL_V(texture, false);
	if (texture->format == p_format) {
		return true;
	}
	// An image view can reinterpret the texels as any format of the same size (Vulkan's compatibility classes),
	// so Godot's sRGB/UNORM and integer views need no shared fallback, which copies every mip after each change.
	// Depth/stencil data cannot be reinterpreted as colour.
	if (Deko3DCommon::is_depth_format(texture->format) || Deko3DCommon::is_stencil_format(texture->format) ||
			Deko3DCommon::is_depth_format(p_format) || Deko3DCommon::is_stencil_format(p_format) ||
			Deko3DCommon::image_format(p_format) == DkImageFormat_None) {
		return false;
	}
	uint32_t block_w = 1, block_h = 1, view_block_w = 1, view_block_h = 1;
	get_compressed_image_format_block_dimensions(texture->format, block_w, block_h);
	get_compressed_image_format_block_dimensions(p_format, view_block_w, view_block_h);
	if (block_w != view_block_w || block_h != view_block_h) {
		return false;
	}
	return get_image_format_required_size(texture->format, block_w, block_h, 1, 1) == get_image_format_required_size(p_format, block_w, block_h, 1, 1);
}

/*****************/
/**** SAMPLER ****/
/*****************/

RDD::SamplerID RenderingDeviceDriverDeko3D::sampler_create(const SamplerState &p_state) {
	SamplerInfo *sampler = samplers_allocator.alloc();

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
	// Depth comparison is done in the shader (the baker rewrites shadow lookups into plain samples and a
	// compare), so a hardware compare here would compare a second time and return garbage.
	sampler->sampler.compareEnable = false;
	sampler->sampler.compareOp = Deko3DCommon::compare_op(p_state.compare_op);
	sampler->sampler.borderColor[0].value_f = 0.0f;
	sampler->sampler.borderColor[1].value_f = 0.0f;
	sampler->sampler.borderColor[2].value_f = 0.0f;
	sampler->sampler.borderColor[3].value_f = 1.0f;

	return SamplerID(sampler);
}

void RenderingDeviceDriverDeko3D::sampler_free(SamplerID p_sampler) {
	SamplerInfo *sampler = (SamplerInfo *)p_sampler.id;
	samplers_allocator.free(sampler);
}

bool RenderingDeviceDriverDeko3D::sampler_is_format_supported_for_filter(DataFormat p_format, SamplerFilter p_filter) {
	return Deko3DCommon::image_format(p_format) != DkImageFormat_None;
}

/**********************/
/**** VERTEX ARRAY ****/
/**********************/

RDD::VertexFormatID RenderingDeviceDriverDeko3D::vertex_format_create(Span<VertexAttribute> p_vertex_attribs, const VertexAttributeBindingsMap &p_vertex_bindings) {
	VertexFormatInfo *vertex_format = vertex_formats_allocator.alloc();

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
			case DATA_FORMAT_R8G8B8A8_SNORM:
				state.size = DkVtxAttribSize_4x8;
				state.type = DkVtxAttribType_Snorm;
				break;
			case DATA_FORMAT_R8G8_UNORM:
				state.size = DkVtxAttribSize_2x8;
				state.type = DkVtxAttribType_Unorm;
				break;
			case DATA_FORMAT_R8G8_SNORM:
				state.size = DkVtxAttribSize_2x8;
				state.type = DkVtxAttribType_Snorm;
				break;
			case DATA_FORMAT_R16G16B16A16_UNORM:
				state.size = DkVtxAttribSize_4x16;
				state.type = DkVtxAttribType_Unorm;
				break;
			case DATA_FORMAT_R16G16B16A16_SNORM:
				state.size = DkVtxAttribSize_4x16;
				state.type = DkVtxAttribType_Snorm;
				break;
			case DATA_FORMAT_R16G16_UNORM:
				state.size = DkVtxAttribSize_2x16;
				state.type = DkVtxAttribType_Unorm;
				break;
			case DATA_FORMAT_R16G16_SNORM:
				state.size = DkVtxAttribSize_2x16;
				state.type = DkVtxAttribType_Snorm;
				break;
			case DATA_FORMAT_R16_UNORM:
				state.size = DkVtxAttribSize_1x16;
				state.type = DkVtxAttribType_Unorm;
				break;
			case DATA_FORMAT_R16_SNORM:
				state.size = DkVtxAttribSize_1x16;
				state.type = DkVtxAttribType_Snorm;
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

	}

	return VertexFormatID(vertex_format);
}

void RenderingDeviceDriverDeko3D::vertex_format_free(VertexFormatID p_vertex_format) {
	VertexFormatInfo *vertex_format = (VertexFormatInfo *)p_vertex_format.id;
	ERR_FAIL_NULL(vertex_format);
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
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	OpCrumb crumb_op(this, cmd, "pipeline_barrier");
	ERR_FAIL_NULL(cmd);
	// deko3d does NOT track cross-engine hazards by itself: without a barrier the copy engine can read an
	// image before the 3D engine's writes land, and sampling a freshly rendered texture sees nothing. A full
	// barrier is heavy but correct; narrowing it is an optimization for later.
	if (cmd->upload_barrier_pending) {
		_flush_upload_barrier(cmd);
	} else if (p_texture_barriers.size() != 0) {
		dkCmdBufBarrier(cmd->cmd_buf, DkBarrier_Full, DkInvalidateFlags_Image);
	} else if (p_buffer_barriers.size() != 0 || p_memory_barriers.size() != 0) {
		dkCmdBufBarrier(cmd->cmd_buf, DkBarrier_Primitives, 0);
	}
}

/****************/
/**** FENCES ****/
/****************/

RDD::FenceID RenderingDeviceDriverDeko3D::fence_create() {
	FenceInfo *fence = fences_allocator.alloc();
	fence->fence = {};
	fence->signaled = false;
	return FenceID(fence);
}

Error RenderingDeviceDriverDeko3D::fence_wait(FenceID p_fence) {
	FenceInfo *fence = (FenceInfo *)p_fence.id;
	ERR_FAIL_NULL_V(fence, ERR_INVALID_PARAMETER);
	// The engine frees what it submitted as soon as this returns, so giving up early hands it memory the
	// GPU is still reading. Retry a few bounded waits before declaring the submission lost.
	const uint64_t wait_start = OS::get_singleton()->get_ticks_usec();
	for (int attempt = 0; attempt < 3; attempt++) {
		if (dkFenceWait(&fence->fence, FENCE_TIMEOUT_NS) == 0) {
			fence->signaled = true;
			timing_gpu_wait_usec += OS::get_singleton()->get_ticks_usec() - wait_start;
			return OK;
		}
	}
	WARN_PRINT_ONCE("Switch: fence wait timed out; the submission never signaled.");
	_check_queue_error();
	return OK;
}

void RenderingDeviceDriverDeko3D::fence_free(FenceID p_fence) {
	FenceInfo *fence = (FenceInfo *)p_fence.id;
	ERR_FAIL_NULL(fence);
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
	_check_queue_error();
	if (queue_in_error_state) {
		return OK; // Nothing can be submitted any more; keep running instead of throwing.
	}
	_release_deferred_frees();

	for (uint32_t i = 0; i < p_cmd_buffers.size(); i++) {
		CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffers[i]);
		ERR_CONTINUE(cmd == nullptr);
		if (cmd->timestamp_start != UINT32_MAX) {
			const uint32_t end = _timestamp_write(cmd->cmd_buf);
			if (end != UINT32_MAX) {
				timestamp_pending.push_back({ submit_count, cmd->timestamp_start, end, -1 });
			}
			cmd->timestamp_start = UINT32_MAX;
		}
		for (const CommandBufferInfo::PassSpan &span : cmd->pass_spans) {
			timestamp_pending.push_back({ submit_count, span.start, span.end, span.pass });
		}
		cmd->pass_spans.clear();
		if (!cmd->crumbs.is_empty() || cmd->end_crumb_slot != UINT32_MAX) {
			CrumbSubmission &record = crumb_history[submit_count % 4];
			if (record.submit != submit_count) {
				record.submit = submit_count;
				record.crumbs.clear();
			}
			for (const CommandBufferInfo::Crumb &crumb : cmd->crumbs) {
				record.crumbs.push_back(crumb);
			}
			record.end_slot = cmd->end_crumb_slot;
			if (descriptor_ring != nullptr) {
				record.descriptor_table_gpu = dkMemBlockGetGpuAddr(descriptor_ring);
				record.descriptor_table_size = dkMemBlockGetSize(descriptor_ring);
			}
		}
		if (descriptor_ring_next != cmd->descriptor_ring_start) {
			descriptor_ring_marks.push_back({ submit_count, cmd->descriptor_ring_start });
		}
		DkCmdList list = dkCmdBufFinishList(cmd->cmd_buf);
		if (list != 0) {
			dkQueueSubmitCommands(queue, list);
		}
	}

	if (p_cmd_fence) {
		FenceInfo *fence = (FenceInfo *)p_cmd_fence.id;
		if (fence) {
			// Flushing is part of signaling: without it the GPU never runs these commands and
			// `fence_wait` blocks forever (which shows up as a silent hang, not an error).
			dkQueueSignalFence(queue, &fence->fence, true);
		}
	}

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
			if (true) {
				dkQueuePresentImage(queue, swap_chain->swapchain, (int)slot);
			}
			swap_chain->presented_count++;
			swap_chain->acquired = false;
		}
	}

	SubmitFence &record = submit_fences[submit_count % SUBMIT_FENCE_COUNT];
	record.submit = submit_count;
	record.fence = {};
	dkQueueSignalFence(queue, &record.fence, true);
	last_submit_fence = record.fence;
	has_submit_fence = true;
	dkQueueFlush(queue);
	submit_count++;

	_poll_completed_submits();
	_collect_timestamps();
	if (gpu_timing && p_swap_chains.size() > 0) {
		timing_pass_ordinal = 0;
		const uint64_t now = OS::get_singleton()->get_ticks_usec();
		if (timing_frame_start_usec != 0) {
			timing_frames++;
			if (timing_frames == 120) {
				const double frame_ms = (now - timing_frame_start_usec) / 1000.0 / timing_frames;
				print_line(vformat("Switch: %.1f ms per frame: GPU busy %.1f ms, CPU blocked on fences %.1f ms, on swapchain acquire %.1f ms.",
						frame_ms, timing_gpu_busy_ns / 1000000.0 / timing_frames, timing_gpu_wait_usec / 1000.0 / timing_frames,
						timing_acquire_usec / 1000.0 / timing_frames));
				// The most expensive render passes, by their position in the frame (all of them, in order, with
				// `--switch-gpu-timing-passes=0`).
				if (timing_pass_report_count == 0) {
					double total = 0;
					for (uint32_t p = 0; p < TIMED_PASSES; p++) {
						if (timing_pass_ns[p] > 0) {
							total += timing_pass_ns[p] / 1000000.0 / timing_frames;
							print_line(vformat("Switch:   pass %d (%s): %.2f ms", p, timing_pass_label[p], timing_pass_ns[p] / 1000000.0 / timing_frames));
						}
					}
					print_line(vformat("Switch:   passes total %.2f ms", total));
				}
				for (uint32_t rank = 0; timing_pass_report_count != 0 && rank < timing_pass_report_count; rank++) {
					int best = -1;
					for (uint32_t p = 0; p < TIMED_PASSES; p++) {
						if (timing_pass_ns[p] > 0 && (best < 0 || timing_pass_ns[p] > timing_pass_ns[best])) {
							best = (int)p;
						}
					}
					if (best < 0) {
						break;
					}
					print_line(vformat("Switch:   pass %d (%s): %.2f ms", best, timing_pass_label[best], timing_pass_ns[best] / 1000000.0 / timing_frames));
					timing_pass_ns[best] = 0;
				}
				for (uint32_t p = 0; p < TIMED_PASSES; p++) {
					timing_pass_ns[p] = 0;
				}
				timing_frames = 0;
				timing_gpu_wait_usec = 0;
				timing_acquire_usec = 0;
				timing_gpu_busy_ns = 0;
				timing_frame_start_usec = now;
			}
		} else {
			timing_frame_start_usec = now;
		}
	}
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
		// A submitted command list lives in this memory, so it can only go back once the GPU is done.
		_defer_mem_block_free(cmd->memblock);
		for (DkMemBlock &extra : cmd->extra_memblocks) {
			_defer_mem_block_free(extra);
		}
		_defer_mem_block_free(cmd->push_memblock);
		command_buffers_allocator.free(cmd);
	}
	command_pools_allocator.free(pool);
}

/******************/
/**** BUFFER ****/
/******************/

RDD::CommandBufferID RenderingDeviceDriverDeko3D::command_buffer_create(CommandPoolID p_cmd_pool) {
	CommandPoolInfo *pool = (CommandPoolInfo *)p_cmd_pool.id;
	ERR_FAIL_NULL_V(pool, CommandBufferID());

	CommandBufferInfo *cmd = command_buffers_allocator.alloc();
	cmd->owner = this;
	cmd->pool = p_cmd_pool;
	cmd->is_compute = pool->type == COMMAND_BUFFER_TYPE_SECONDARY;

	cmd->memblock = _mem_block_create(COMMAND_MEMORY_SIZE, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
	ERR_FAIL_NULL_V(cmd->memblock, CommandBufferID());
	pool->command_buffers.push_back(CommandBufferID(cmd));

	// A scene frame records far more commands than one block holds, and deko3d aborts the recording
	// outright when it runs out unless it can ask for more.
	DkCmdBufMaker maker;
	dkCmdBufMakerDefaults(&maker, device);
	maker.cbAddMem = &RenderingDeviceDriverDeko3D::_cmd_buf_add_memory;
	maker.userData = cmd;
	cmd->cmd_buf = dkCmdBufCreate(&maker);
	dkCmdBufAddMemory(cmd->cmd_buf, cmd->memblock, 0, COMMAND_MEMORY_SIZE);

	return CommandBufferID(cmd);
}

void RenderingDeviceDriverDeko3D::_cmd_buf_add_memory(void *p_userdata, DkCmdBuf p_cmd_buf, size_t p_min_size) {
	CommandBufferInfo *cmd = (CommandBufferInfo *)p_userdata;
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(cmd->owner);

	const uint32_t size = (uint32_t)Deko3DCommon::align_up(MAX(p_min_size, (size_t)COMMAND_MEMORY_GROWTH_SIZE),
			(uint64_t)DK_MEMBLOCK_ALIGNMENT);
	DkMemBlock block = cmd->owner->_mem_block_create(size, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
	ERR_FAIL_NULL_MSG(block, "Switch: failed to grow command memory.");
	cmd->extra_memblocks.push_back(block);
	dkCmdBufAddMemory(p_cmd_buf, block, 0, size);
}

bool RenderingDeviceDriverDeko3D::command_buffer_begin(CommandBufferID p_cmd_buffer) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	ERR_FAIL_NULL_V(cmd, false);
	dkCmdBufClear(cmd->cmd_buf);
	cmd->timestamp_start = _timestamp_write(cmd->cmd_buf);
	cmd->descriptor_sets.clear();
	cmd->descriptor_ring_start = descriptor_ring_next;
	cmd->descriptors_bound = false;
	cmd->descriptor_pools_bound = false;
	cmd->push_offset = 0;
	cmd->push_fresh = true;
	cmd->upload_barrier_pending = false;
	cmd->crumbs.clear();
	cmd->end_crumb_slot = UINT32_MAX;

	return true;
}

bool RenderingDeviceDriverDeko3D::command_buffer_begin_secondary(CommandBufferID p_cmd_buffer, RenderPassID p_render_pass, uint32_t p_subpass, FramebufferID p_framebuffer) {
	return command_buffer_begin(p_cmd_buffer);
}

void RenderingDeviceDriverDeko3D::command_buffer_end(CommandBufferID p_cmd_buffer) {
	// An upload at the very end must still be visible to the next command buffer.
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	ERR_FAIL_NULL(cmd);
	_flush_upload_barrier(cmd);
	cmd->end_crumb_slot = _crumb_slot(cmd);
	_crumb_report(cmd, cmd->end_crumb_slot);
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
	SwapChainInfo *swap_chain = swap_chains_allocator.alloc();
	swap_chain->surface = p_surface;
	swap_chain->render_pass = RenderPassID();
	return SwapChainID(swap_chain);
}

Error RenderingDeviceDriverDeko3D::swap_chain_resize(CommandQueueID p_cmd_queue, SwapChainID p_swap_chain, uint32_t p_desired_framebuffer_count) {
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
	surface->needs_resize = false;
	// The native window has to advertise the new size before buffers of that size are queued to it.
	switch_glue_window_set_dimensions(surface->window, swap_chain->width, swap_chain->height);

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
		_mem_block_destroy(swap_chain->image_memory[i]);
			swap_chain->image_memory[i] = nullptr;
		}
	}
	swap_chain->acquired = false;
	swap_chain->pending_count = 0;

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
	swap_chain->swapchain = dkSwapchainCreate(&maker);
	ERR_FAIL_NULL_V_MSG(swap_chain->swapchain, ERR_CANT_CREATE, "Switch: failed to create the deko3d swapchain.");
	dkSwapchainSetSwapInterval(swap_chain->swapchain, surface->vsync_mode == DisplayServerEnums::VSyncMode::VSYNC_ENABLED ? 1 : 0);
	// The window flip is deliberately NOT applied now: with it, every frame that lands the right way up
	// ends up mirrored, which is what put a bottom-left rectangle where a top-left one belongs.

	return OK;
}

RDD::FramebufferID RenderingDeviceDriverDeko3D::swap_chain_acquire_framebuffer(CommandQueueID p_cmd_queue, SwapChainID p_swap_chain, bool &r_resize_required) {
	SwapChainInfo *swap_chain = (SwapChainInfo *)p_swap_chain.id;
	ERR_FAIL_NULL_V(swap_chain, FramebufferID());

	r_resize_required = false;
	if (swap_chain->swapchain == nullptr) {
		r_resize_required = true;
		return FramebufferID();
	}

	RenderingContextDriverDeko3D::Surface *surface = context_driver->surface_get(swap_chain->surface);
	ERR_FAIL_NULL_V(surface, FramebufferID());
	if (surface->needs_resize) {
		// The window changed size (dock, TV resolution): resize before acquiring, so no image is held.
		r_resize_required = true;
		return FramebufferID();
	}
	int32_t slot = -1;
	// The blocking libnx acquire waits for the compositor to release a buffer and for its fence. Both
	// deko3d acquire entry points dequeue without waiting for buffer availability, which starves when
	// the renderer runs ahead of presentation.
	const uint64_t acquire_start = gpu_timing ? OS::get_singleton()->get_ticks_usec() : 0;
	const uint32_t acquire_result = switch_glue_window_acquire_image(surface->window, &slot);
	if (gpu_timing) {
		timing_acquire_usec += OS::get_singleton()->get_ticks_usec() - acquire_start;
	}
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
	// pass binds `swap_chain->image_views[slot]` instead. The size can change between acquires (resize).
	if (!swap_chain->framebuffers[slot]) {
		swap_chain->framebuffers[slot] = FramebufferID(framebuffers_allocator.alloc());
	}
	FramebufferInfo *framebuffer = (FramebufferInfo *)swap_chain->framebuffers[slot].id;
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
			_mem_block_destroy(swap_chain->image_memory[i]);
		}
		if (swap_chain->framebuffers[i]) {
			framebuffers_allocator.free((FramebufferInfo *)swap_chain->framebuffers[i].id);
		}
	}
	if (swap_chain->render_pass) {
		render_pass_free(swap_chain->render_pass);
	}
	swap_chains_allocator.free(swap_chain);
}

/**********************/
/**** FRAMEBUFFER ****/
/**********************/

RDD::FramebufferID RenderingDeviceDriverDeko3D::framebuffer_create(RenderPassID p_render_pass, VectorView<TextureID> p_attachments, uint32_t p_width, uint32_t p_height) {
	FramebufferInfo *framebuffer = framebuffers_allocator.alloc();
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
	framebuffers_allocator.free(framebuffer);
}

/*****************/
/**** SHADER ****/
/*****************/

RDD::ShaderID RenderingDeviceDriverDeko3D::shader_create_from_container(const Ref<RenderingShaderContainer> &p_shader_container, const Vector<ImmutableSampler> &p_immutable_samplers) {
	ERR_FAIL_COND_V(p_shader_container.is_null(), ShaderID());

	const RenderingShaderContainerDeko3D *container = Object::cast_to<RenderingShaderContainerDeko3D>(p_shader_container.ptr());
	ERR_FAIL_NULL_V_MSG(container, ShaderID(), "Switch: shader container is not in deko3d format (shaders must be baked at export time).");

	ShaderInfo *shader = shaders_allocator.alloc();
	shader->name = String::utf8(container->shader_name.get_data());
	shader->reflection = p_shader_container->get_shader_reflection();
	shader->binding_layout = container->binding_layout;
	for (const RenderingShaderContainerDeko3D::SlotBinding &binding : shader->binding_layout.slots) {
		shader->used_sets |= binding.set < 32 ? (1u << binding.set) : 0u;
	}
	shader->push_constant_size = shader->reflection.push_constant_size;

	const Vector<RenderingShaderContainer::Shader> &shaders = p_shader_container->shaders;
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
	for (uint32_t i = 0; i < 5; i++) {
		_defer_mem_block_free(shader->stages[i].memblock);
		shader->stages[i].memblock = nullptr;
	}
	shaders_allocator.free(shader);
}

void RenderingDeviceDriverDeko3D::shader_destroy_modules(ShaderID p_shader) {
	// Vulkan pipelines keep their own copy of the code, so modules can go once the pipelines exist. A deko3d
	// pipeline binds the shader's code memory directly: it lives until `shader_free`.
	ERR_FAIL_NULL((ShaderInfo *)p_shader.id);
}

/*********************/
/**** UNIFORM SET ****/
/*********************/

uint32_t RenderingDeviceDriverDeko3D::_sampler_pool_index(const void *p_descriptor) {
	if (sampler_pool_memblock == nullptr) {
		sampler_pool_memblock = _mem_block_create(SAMPLER_POOL_SIZE * DESCRIPTOR_SIZE, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
		ERR_FAIL_NULL_V(sampler_pool_memblock, 0);
		memset(dkMemBlockGetCpuAddr(sampler_pool_memblock), 0, SAMPLER_POOL_SIZE * DESCRIPTOR_SIZE);
	}
	uint8_t *pool = (uint8_t *)dkMemBlockGetCpuAddr(sampler_pool_memblock);
	const uint64_t key = hash_murmur3_buffer(p_descriptor, DESCRIPTOR_SIZE);
	const uint32_t *found = sampler_pool_lookup.getptr(key);
	if (found != nullptr && memcmp(pool + *found * DESCRIPTOR_SIZE, p_descriptor, DESCRIPTOR_SIZE) == 0) {
		return *found;
	}
	ERR_FAIL_COND_V_MSG(sampler_pool_count >= SAMPLER_POOL_SIZE, 0, "Switch: the sampler pool is full.");
	const uint32_t index = sampler_pool_count++;
	memcpy(pool + index * DESCRIPTOR_SIZE, p_descriptor, DESCRIPTOR_SIZE);
	sampler_pool_lookup[key] = index;
	sampler_pool_grew = true;
	return index;
}

void RenderingDeviceDriverDeko3D::_bind_descriptor_arrays(CommandBufferInfo *p_cmd, UniformSetInfo *p_set) {
	// Each draw writes its image descriptors into a fresh range of this command buffer's arena, which is bound
	// once as the image pool; texture handles then point the shader's units at that range. Indices are never
	// rewritten while the recording is in flight, so the descriptor cache needs invalidating once per
	// recording rather than (with a full barrier) once per draw.
	// A table holds the texture descriptors, then the storage image ones (see `DESCRIPTOR_RING_TABLES`).
	if (descriptor_ring == nullptr) {
		descriptor_ring = _mem_block_create(DESCRIPTOR_RING_TABLES * DESCRIPTOR_TABLE_SIZE, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
		ERR_FAIL_NULL(descriptor_ring);
		memset(dkMemBlockGetCpuAddr(descriptor_ring), 0, DESCRIPTOR_RING_TABLES * DESCRIPTOR_TABLE_SIZE);
	}
	if (!default_sampler_ready) {
		default_sampler_ready = true;
		dkSamplerDefaults(&default_sampler);
		// ClampToEdge, not the default Repeat: a uv that drifts outside [0,1] must land on a texel, never on a
		// transparent border.
		default_sampler.wrapMode[0] = DkWrapMode_ClampToEdge;
		default_sampler.wrapMode[1] = DkWrapMode_ClampToEdge;
		default_sampler.wrapMode[2] = DkWrapMode_ClampToEdge;
	}
	DkSamplerDescriptor default_descriptor;
	dkSamplerDescriptorInitialize(&default_descriptor, &default_sampler);
	const uint32_t default_index = _sampler_pool_index(&default_descriptor);

	if (!p_cmd->descriptor_pools_bound) {
		p_cmd->descriptor_pools_bound = true;
		dkCmdBufBindImageDescriptorSet(p_cmd->cmd_buf, dkMemBlockGetGpuAddr(descriptor_ring), DESCRIPTOR_RING_TABLES * DESCRIPTOR_TABLE_ENTRIES);
		dkCmdBufBindSamplerDescriptorSet(p_cmd->cmd_buf, dkMemBlockGetGpuAddr(sampler_pool_memblock), SAMPLER_POOL_SIZE);
		// Everything this recording reads that the CPU wrote (descriptor tables and sets, push constants, spec
		// constants, new shader code) lives in GPU-cached memory, and the arena is reused every few frames. The GPU
		// L2 and its descriptor, texture and shader caches can still hold the old contents: a stale texture header
		// then points at a texture freed since (texture-unit page faults at a fixed address). The CPU has written
		// all of it before the submission starts, so invalidating once here is enough.
		dkCmdBufBarrier(p_cmd->cmd_buf, DkBarrier_Full,
				DkInvalidateFlags_L2Cache | DkInvalidateFlags_Descriptors | DkInvalidateFlags_Image | DkInvalidateFlags_Shader);
		sampler_pool_grew = false;
	}
	if (!p_cmd->descriptors_bound) {
		// The table must not still be in use by a submission the GPU has not finished.
		while (!descriptor_ring_marks.is_empty() && descriptor_ring_marks[0].submit < completed_submits) {
			descriptor_ring_marks.remove_at(0);
		}
		if (!descriptor_ring_marks.is_empty() && descriptor_ring_next + 1 - descriptor_ring_marks[0].start > DESCRIPTOR_RING_TABLES) {
			ERR_PRINT_ONCE(vformat("Switch: the descriptor ring wrapped onto submission %d, still in flight; a draw may read another draw's textures.", descriptor_ring_marks[0].submit));
		}
		const uint32_t table = (uint32_t)(descriptor_ring_next % DESCRIPTOR_RING_TABLES);
		descriptor_ring_next++;
		p_cmd->descriptor_table_base = table * DESCRIPTOR_TABLE_ENTRIES;
		p_cmd->descriptor_cpu_addr = (uint8_t *)dkMemBlockGetCpuAddr(descriptor_ring) + table * DESCRIPTOR_TABLE_SIZE;
		memset(p_cmd->descriptor_cpu_addr, 0, DESCRIPTOR_TABLE_SIZE);
		for (uint32_t slot = 0; slot < MAX_TEXTURE_SLOTS; slot++) {
			p_cmd->slot_samplers[slot] = (uint16_t)default_index;
		}
		p_cmd->descriptors_bound = true;
	}

	if (p_set->cpu_addr != nullptr) {
		const uint8_t *source = p_set->cpu_addr;
		for (uint32_t i = 0; i < p_set->image_slots.size(); i++) {
			const uint32_t slot = p_set->image_slots[i];
			memcpy(p_cmd->descriptor_cpu_addr + slot * DESCRIPTOR_SIZE, source + slot * DESCRIPTOR_SIZE, DESCRIPTOR_SIZE);
			p_cmd->texture_mask |= 1u << slot;
			p_cmd->bound_textures[slot] = p_set->slot_textures[slot];
		}
		const uint32_t sampler_base = MAX_TEXTURE_SLOTS * DESCRIPTOR_SIZE;
		for (const uint32_t slot : p_set->sampler_slots) {
			if (slot < MAX_TEXTURE_SLOTS) {
				p_cmd->slot_samplers[slot] = (uint16_t)_sampler_pool_index(source + sampler_base + slot * DESCRIPTOR_SIZE);
				p_cmd->sampler_mask |= 1u << slot;
			}
		}
		for (const uint32_t slot : p_set->storage_slots) {
			memcpy(p_cmd->descriptor_cpu_addr + (MAX_TEXTURE_SLOTS + slot) * DESCRIPTOR_SIZE, source + STORAGE_DESCRIPTOR_OFFSET + slot * DESCRIPTOR_SIZE, DESCRIPTOR_SIZE);
			p_cmd->storage_mask |= 1u << slot;
			p_cmd->bound_storage[slot] = p_set->storage_textures[slot];
		}
	}

	if (sampler_pool_grew) {
		// A sampler added after the pool was bound must be fetched fresh, not from the descriptor cache. This
		// happens a handful of times per session.
		sampler_pool_grew = false;
		dkCmdBufBarrier(p_cmd->cmd_buf, DkBarrier_Full, DkInvalidateFlags_Descriptors);
	}

	// Descriptor sets only provide the descriptor memory. The texture units also need resource handles,
	// which select one image descriptor and one sampler descriptor for each shader binding.
	DkResHandle handles[MAX_TEXTURE_SLOTS];
	for (uint32_t slot = 0; slot < MAX_TEXTURE_SLOTS; slot++) {
		handles[slot] = dkMakeTextureHandle(p_cmd->descriptor_table_base + slot, p_cmd->slot_samplers[slot]);
	}
	dkCmdBufBindTextures(p_cmd->cmd_buf, DkStage_Vertex, 0, handles, MAX_TEXTURE_SLOTS);
	dkCmdBufBindTextures(p_cmd->cmd_buf, DkStage_Fragment, 0, handles, MAX_TEXTURE_SLOTS);
	if (debug_compute_texture_override) {
		// Experiment: every compute texture binding samples one known-good 2D texture, to tell texture sampling apart
		// from everything else a compute shader does.
		for (uint32_t slot = 0; slot < MAX_TEXTURE_SLOTS; slot++) {
			const TextureInfo *texture = p_cmd->bound_textures[slot];
			if ((p_cmd->texture_mask & (1u << slot)) && texture != nullptr && texture->image_type == DkImageType_2D) {
				for (uint32_t i = 0; i < MAX_TEXTURE_SLOTS; i++) {
					handles[i] = handles[slot];
				}
				break;
			}
		}
	}
	dkCmdBufBindTextures(p_cmd->cmd_buf, DkStage_Compute, 0, handles, MAX_TEXTURE_SLOTS);

	// Storage images (`imageXX`) have their own units, pointed at the table's image entries.
	DkResHandle image_handles[MAX_STORAGE_IMAGE_SLOTS];
	for (uint32_t slot = 0; slot < MAX_STORAGE_IMAGE_SLOTS; slot++) {
		image_handles[slot] = dkMakeImageHandle(p_cmd->descriptor_table_base + MAX_TEXTURE_SLOTS + slot);
	}
	dkCmdBufBindImages(p_cmd->cmd_buf, DkStage_Vertex, 0, image_handles, MAX_STORAGE_IMAGE_SLOTS);
	dkCmdBufBindImages(p_cmd->cmd_buf, DkStage_Fragment, 0, image_handles, MAX_STORAGE_IMAGE_SLOTS);
	dkCmdBufBindImages(p_cmd->cmd_buf, DkStage_Compute, 0, image_handles, MAX_STORAGE_IMAGE_SLOTS);
}

void RenderingDeviceDriverDeko3D::_bind_draw_descriptors(CommandBufferInfo *p_cmd) {
	p_cmd->texture_mask = 0;
	p_cmd->sampler_mask = 0;
	p_cmd->storage_mask = 0;
	p_cmd->descriptors_bound = false;
	// Sets stay bound across pipelines, as in Vulkan, but here every set's descriptors land in one flat table: a set
	// left over from an earlier pipeline at an index this shader does not use would overwrite its slots (the shadow
	// cubemap of `CubeToDp` was replaced by the tonemapper's 3D LUT that way). Only the shader's own sets go in.
	const ShaderInfo *shader = p_cmd->current_pipeline != nullptr ? (const ShaderInfo *)p_cmd->current_pipeline->shader.id : nullptr;
	for (uint32_t i = 0; i < p_cmd->descriptor_sets.size(); i++) {
		UniformSetInfo *set = (UniformSetInfo *)p_cmd->descriptor_sets[i].id;
		if (set != nullptr && (shader == nullptr || i >= 32 || (shader->used_sets & (1u << i)))) {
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
	UniformSetInfo *uniform_set = uniform_sets_allocator.alloc();
	uniform_set->shader = p_shader;
	uniform_set->created_submit = submit_count;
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
	uniform_set->descriptor_count = MAX_TEXTURE_SLOTS + MAX_SAMPLER_SLOTS + MAX_STORAGE_IMAGE_SLOTS;

	DkImageDescriptor *images = (DkImageDescriptor *)uniform_set->cpu_addr;
	DkSamplerDescriptor *samplers = (DkSamplerDescriptor *)(uniform_set->cpu_addr + MAX_TEXTURE_SLOTS * DESCRIPTOR_SIZE);
	DkImageDescriptor *storage_images = (DkImageDescriptor *)(uniform_set->cpu_addr + STORAGE_DESCRIPTOR_OFFSET);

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
				continue;
			}
		}

		switch (uniform.type) {
			case UNIFORM_TYPE_TEXTURE: {
				if (slot >= MAX_TEXTURE_SLOTS) {
					break;
				}
				// An array (`texture3D sdf_vec_textures[7]` in particles) takes consecutive slots, as the baker numbers
				// them; leaving the later elements out made the shader sample empty descriptors.
				for (uint32_t j = 1; j < uniform.ids.size() && slot + j < MAX_TEXTURE_SLOTS; j++) {
					TextureInfo *element = texture_get(TextureID(uniform.ids[j].id));
					if (element != nullptr) {
						dkImageDescriptorInitialize(&images[slot + j], element->view_get_sampled(), false, false);
						uniform_set->image_slots.push_back(slot + j);
						uniform_set->slot_textures[slot + j] = element;
					}
				}
				TextureInfo *texture = texture_get(TextureID(uniform.ids[0].id));
				if (texture == nullptr) {
					break;
				}
				dkImageDescriptorInitialize(&images[slot], texture->view_get_sampled(), false, false);
				uniform_set->image_slots.push_back(slot);
				uniform_set->slot_textures[slot] = texture;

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
			case UNIFORM_TYPE_TEXTURE_BUFFER:
			case UNIFORM_TYPE_SAMPLER_WITH_TEXTURE_BUFFER:
			case UNIFORM_TYPE_IMAGE_BUFFER:
				// The id is a buffer: reading it as a texture would build a descriptor out of a BufferInfo.
				ERR_PRINT_ONCE(vformat("Switch: uniform type %d (texel buffer) is not supported; set %d binding %d left unbound.", (int)uniform.type, p_set_index, uniform.binding));
				break;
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
					if (texture != nullptr) {
						dkImageDescriptorInitialize(&images[combined_slot], texture->view_get_sampled(), false, false);
						uniform_set->image_slots.push_back(combined_slot);
						uniform_set->slot_textures[combined_slot] = texture;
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
			case UNIFORM_TYPE_IMAGE: {
				// An array binding takes consecutive slots, as the baker numbers them.
				for (uint32_t j = 0; j < uniform.ids.size() && slot + j < MAX_STORAGE_IMAGE_SLOTS; j++) {
					TextureInfo *texture = texture_get(TextureID(uniform.ids[j].id));
					if (texture == nullptr) {
						continue;
					}
					ERR_CONTINUE_MSG(!(texture->image_flags & DkImageFlags_UsageLoadStore), "Switch: a storage image was not created with TEXTURE_USAGE_STORAGE_BIT.");
					// The view's base level is the one load/store addresses.
					dkImageDescriptorInitialize(&storage_images[slot + j], texture->view_get_sampled(), true, false);
					uniform_set->storage_slots.push_back(slot + j);
					uniform_set->storage_textures[slot + j] = texture;
				}
			} break;
			default:
				// Uniform and storage buffers are bound by GPU address at draw time.
				break;
		}
	}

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
		_defer_mem_block_free(uniform_set->memblock);
	}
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
	OpCrumb crumb_op(this, cmd, "clear_buffer");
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
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	OpCrumb crumb_op(this, cmd, "copy_buffer");
	BufferInfo *src = buffer_get(p_src_buffer);
	BufferInfo *dst = buffer_get(p_dst_buffer);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(src);
	ERR_FAIL_NULL(dst);
	for (uint32_t region_index = 0; region_index < p_regions.size(); region_index++) {
		const BufferCopyRegion &region = p_regions[region_index];
		const uint32_t size = Deko3DCommon::align_up((uint32_t)region.size, 16);
		const bool skipped = false;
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
	OpCrumb crumb_op(this, cmd, "copy_texture");
	TextureInfo *src = texture_get(p_src_texture);
	TextureInfo *dst = texture_get(p_dst_texture);
	if (crumb_op.active) {
		String regions;
		for (uint32_t i = 0; i < p_regions.size(); i++) {
			const TextureCopyRegion &r = p_regions[i];
			regions += vformat(" [mip %d->%d layer %d->%d x%d, %dx%dx%d]", r.src_subresources.mipmap, r.dst_subresources.mipmap, r.src_subresources.base_layer,
					r.dst_subresources.base_layer, r.src_subresources.layer_count, r.size.x, r.size.y, r.size.z);
		}
		crumb_op.set_detail("src " + _texture_crumb_detail(src) + " -> dst " + _texture_crumb_detail(dst) + regions);
	}
	ERR_FAIL_NULL(cmd);
	_flush_upload_barrier(cmd);
	ERR_FAIL_NULL(src);
	ERR_FAIL_NULL(dst);

	for (uint32_t region_index = 0; region_index < p_regions.size(); region_index++) {
		const TextureCopyRegion &region = p_regions[region_index];
		// One copy per layer: a view addresses a single layer, and `layer_count` may be more (cubemaps, arrays).
		for (uint32_t layer = 0; layer < MAX(region.src_subresources.layer_count, 1u); layer++) {
			DkImageView *src_view = src->view_get(region.src_subresources.mipmap, region.src_subresources.base_layer + layer);
			DkImageView *dst_view = dst->view_get(region.dst_subresources.mipmap, region.dst_subresources.base_layer + layer);
			DkImageRect src_rect = { (uint32_t)region.src_offset.x, (uint32_t)region.src_offset.y, (uint32_t)region.src_offset.z,
				(uint32_t)region.size.x, (uint32_t)region.size.y, (uint32_t)region.size.z };
			DkImageRect dst_rect = { (uint32_t)region.dst_offset.x, (uint32_t)region.dst_offset.y, (uint32_t)region.dst_offset.z,
				(uint32_t)region.size.x, (uint32_t)region.size.y, (uint32_t)region.size.z };
			// Like uploads, image copies are not clipped by the copy engine: keep both rects inside their mips.
			const uint32_t dst_w = MAX(dst->width >> region.dst_subresources.mipmap, 1u);
			const uint32_t dst_h = MAX(dst->height >> region.dst_subresources.mipmap, 1u);
			const uint32_t src_w = MAX(src->width >> region.src_subresources.mipmap, 1u);
			const uint32_t src_h = MAX(src->height >> region.src_subresources.mipmap, 1u);
			if (dst_rect.x >= dst_w || dst_rect.y >= dst_h || src_rect.x >= src_w || src_rect.y >= src_h) {
				continue;
			}
			const uint32_t width = MIN(MIN(dst_rect.width, dst_w - dst_rect.x), src_w - src_rect.x);
			const uint32_t height = MIN(MIN(dst_rect.height, dst_h - dst_rect.y), src_h - src_rect.y);
			if (width != dst_rect.width || height != dst_rect.height) {
				ERR_PRINT_ONCE(vformat("Switch: an image copy of %dx%d was clipped to %dx%d to stay inside its images.",
						dst_rect.width, dst_rect.height, width, height));
			}
			src_rect.width = dst_rect.width = width;
			src_rect.height = dst_rect.height = height;
			dkCmdBufCopyImage(cmd->cmd_buf, src_view, &src_rect, dst_view, &dst_rect, 0);
		}
	}
}

void RenderingDeviceDriverDeko3D::command_resolve_texture(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, uint32_t p_src_layer, uint32_t p_src_mipmap, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, uint32_t p_dst_layer, uint32_t p_dst_mipmap) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	OpCrumb crumb_op(this, cmd, "resolve_texture");
	TextureInfo *src = texture_get(p_src_texture);
	TextureInfo *dst = texture_get(p_dst_texture);
	ERR_FAIL_NULL(cmd);
	_flush_upload_barrier(cmd);
	ERR_FAIL_NULL(src);
	ERR_FAIL_NULL(dst);
	dkCmdBufResolveImage(cmd->cmd_buf, src->view_get(p_src_mipmap, p_src_layer), dst->view_get(p_dst_mipmap, p_dst_layer));
}

void RenderingDeviceDriverDeko3D::command_clear_color_texture(CommandBufferID p_cmd_buffer, TextureID p_texture, TextureLayout p_texture_layout, const Color &p_color, const TextureSubresourceRange &p_subresources) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	OpCrumb crumb_op(this, cmd, "clear_color_texture");
	if (crumb_op.active) {
		crumb_op.set_detail(_texture_crumb_detail(texture_get(p_texture)));
	}
	TextureInfo *texture = texture_get(p_texture);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(texture);

	const uint32_t layer_count = p_subresources.layer_count != 0 ? p_subresources.layer_count : 1;
	const uint32_t mipmap_count = p_subresources.mipmap_count != 0 ? p_subresources.mipmap_count : 1;
	for (uint32_t layer = 0; layer < layer_count; layer++) {
		for (uint32_t mipmap = 0; mipmap < mipmap_count; mipmap++) {
			DkImageView *view = texture->view_get(p_subresources.base_mipmap + mipmap, p_subresources.base_layer + layer, true);
			dkCmdBufBindRenderTarget(cmd->cmd_buf, view, nullptr);
			dkCmdBufClearColorFloat(cmd->cmd_buf, 0, 0xf, p_color.r, p_color.g, p_color.b, p_color.a);
		}
	}
}

void RenderingDeviceDriverDeko3D::command_clear_depth_stencil_texture(CommandBufferID p_cmd_buffer, TextureID p_texture, TextureLayout p_texture_layout, float p_depth, uint8_t p_stencil, const TextureSubresourceRange &p_subresources) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	OpCrumb crumb_op(this, cmd, "clear_depth_stencil_texture");
	if (crumb_op.active) {
		crumb_op.set_detail(_texture_crumb_detail(texture_get(p_texture)));
	}
	TextureInfo *texture = texture_get(p_texture);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(texture);
	DkImageView *view = texture->view_get(p_subresources.base_mipmap, p_subresources.base_layer, true);
	// A depth-only pass has zero colour targets; a null colour view is rejected outright.
	dkCmdBufBindRenderTargets(cmd->cmd_buf, nullptr, 0, view);
	dkCmdBufClearDepthStencil(cmd->cmd_buf, true, p_depth, 0xff, p_stencil);
}

// Rows of blocks covering `p_height` pixels (rows of pixels for uncompressed formats).
uint32_t RenderingDeviceDriverDeko3D::_block_rows(DataFormat p_format, uint32_t p_height) {
	uint32_t block_w = 1;
	uint32_t block_h = 1;
	RenderingDeviceCommons::get_compressed_image_format_block_dimensions(p_format, block_w, block_h);
	return (p_height + block_h - 1) / block_h;
}

// Bytes a buffer<->image copy touches past `p_copy.addr`, with `rowLength` and `imageHeight` (the layer stride) in
// bytes. The copy engine does not check the buffer side, and a fault there kills the channel without any error report.
uint64_t RenderingDeviceDriverDeko3D::_copy_buffer_extent(const DkCopyBuf &p_copy, DataFormat p_format, uint32_t p_bytes_per_pixel, uint32_t p_width, uint32_t p_height, uint32_t p_depth) {
	uint32_t block_w = 1;
	uint32_t block_h = 1;
	RenderingDeviceCommons::get_compressed_image_format_block_dimensions(p_format, block_w, block_h);
	const uint64_t rows = (p_height + block_h - 1) / block_h;
	const uint64_t row_bytes = RenderingDeviceCommons::get_image_format_required_size(p_format, p_width, block_h, 1, 1);
	if (rows == 0 || p_depth == 0) {
		return 0;
	}
	const uint64_t layer_stride = p_copy.imageHeight != 0 ? (uint64_t)p_copy.imageHeight : (uint64_t)p_copy.rowLength * rows;
	return layer_stride * (p_depth - 1) + (uint64_t)p_copy.rowLength * (rows - 1) + MAX(row_bytes, (uint64_t)p_bytes_per_pixel * p_width / block_w);
}

uint64_t RenderingDeviceDriverDeko3D::_buffer_allocation_size(const BufferInfo *p_buffer) const {
	return Deko3DCommon::align_up(p_buffer->size * (p_buffer->dynamic ? frame_count : 1u), (uint64_t)DK_MEMBLOCK_ALIGNMENT);
}

void RenderingDeviceDriverDeko3D::command_copy_buffer_to_texture(CommandBufferID p_cmd_buffer, BufferID p_src_buffer, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, VectorView<BufferTextureCopyRegion> p_regions) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	OpCrumb crumb_op(this, cmd, "copy_buffer_to_texture");
	if (crumb_op.active) {
		crumb_op.set_detail(_texture_crumb_detail(texture_get(p_dst_texture)));
	}
	BufferInfo *buffer = buffer_get(p_src_buffer);
	TextureInfo *texture = texture_get(p_dst_texture);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(buffer);
	ERR_FAIL_NULL(texture);

	for (uint32_t region_index = 0; region_index < p_regions.size(); region_index++) {
		const BufferTextureCopyRegion &region = p_regions[region_index];

		DkCopyBuf copy;
		copy.addr = buffer->gpu_addr + region.buffer_offset;
		const uint32_t copy_width = (uint32_t)region.texture_region_size.x;
		// DkCopyBuf describes a linear buffer in bytes: rowLength goes directly to the copy engine's
		// pitch-in register. Godot has already padded each staging row to our reported pitch step.
		copy.rowLength = region.row_pitch != 0 ? (uint32_t)region.row_pitch : copy_width * texture->bytes_per_pixel;
		// Despite its name, `imageHeight` is the layer stride in bytes; Godot packs slices at `row_pitch` x block rows.
		copy.imageHeight = copy.rowLength * _block_rows(texture->format, (uint32_t)region.texture_region_size.y);

		DkImageView *view = texture->view_get(region.texture_subresource.mipmap, region.texture_subresource.layer);
		DkImageRect rect = { (uint32_t)region.texture_offset.x, (uint32_t)region.texture_offset.y, (uint32_t)region.texture_offset.z,
			(uint32_t)region.texture_region_size.x, (uint32_t)region.texture_region_size.y, (uint32_t)region.texture_region_size.z };

		// The copy engine does not clip against the image: a rect larger than its mip writes past the end of
		// the image, into whatever the heap put after it.
		const uint32_t mip = region.texture_subresource.mipmap;
		const uint32_t mip_w = MAX(texture->width >> mip, 1u);
		const uint32_t mip_h = MAX(texture->height >> mip, 1u);
		const uint32_t mip_d = texture->type == TEXTURE_TYPE_3D ? MAX(texture->depth >> mip, 1u) : 1u;
		if (rect.x + rect.width > mip_w || rect.y + rect.height > mip_h || rect.z + rect.depth > mip_d) {
			static int reports = 0;
			if (reports++ < 16) {
				ERR_PRINT(vformat("Switch: upload exceeds mip %d of a %dx%dx%d fmt=%d texture (type %d, %d layers): rect %d,%d,%d %dx%dx%d, mip is %dx%dx%d, row=%d h=%d",
						(int)mip, (int)texture->width, (int)texture->height, (int)texture->depth, (int)texture->format,
						(int)texture->type, (int)texture->layers, rect.x, rect.y, rect.z, rect.width, rect.height, rect.depth,
						(int)mip_w, (int)mip_h, (int)mip_d, (int)copy.rowLength, (int)copy.imageHeight));
			}
			rect.width = rect.x < mip_w ? MIN(rect.width, mip_w - rect.x) : 0;
			rect.height = rect.y < mip_h ? MIN(rect.height, mip_h - rect.y) : 0;
			rect.depth = rect.z < mip_d ? MIN(rect.depth, mip_d - rect.z) : 0;
			if (rect.width == 0 || rect.height == 0 || rect.depth == 0) {
				continue;
			}
		}
		if (region.texture_subresource.layer >= MAX(texture->layers, 1u) && texture->type != TEXTURE_TYPE_3D) {
			ERR_PRINT_ONCE(vformat("Switch: upload into layer %d of a %d-layer texture skipped.", (int)region.texture_subresource.layer, (int)texture->layers));
			continue;
		}
		const uint64_t extent = region.buffer_offset + _copy_buffer_extent(copy, texture->format, texture->bytes_per_pixel, rect.width, rect.height, rect.depth);
		if (extent > _buffer_allocation_size(buffer)) {
			ERR_PRINT(vformat("Switch: an upload would read past its %d-byte staging buffer (offset %d, row %d bytes, %dx%dx%d fmt %d); skipped.",
					_buffer_allocation_size(buffer), region.buffer_offset, copy.rowLength, rect.width, rect.height, rect.depth, (int)texture->format));
			continue;
		}

		dkCmdBufCopyBufferToImage(cmd->cmd_buf, &copy, view, &rect, 0);
		// deko3d only invalidates the image cache at flush boundaries, so a texture uploaded and sampled within
		// the same batch would read stale memory. The invalidating barrier goes before the next reader, once
		// for all the regions in between (Godot splits uploads into many small regions).
		cmd->upload_barrier_pending = true;
	}
}

void RenderingDeviceDriverDeko3D::command_copy_texture_to_buffer(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, BufferID p_dst_buffer, VectorView<BufferTextureCopyRegion> p_regions) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	OpCrumb crumb_op(this, cmd, "copy_texture_to_buffer");
	if (crumb_op.active) {
		crumb_op.set_detail(_texture_crumb_detail(texture_get(p_src_texture)));
	}
	TextureInfo *texture = texture_get(p_src_texture);
	BufferInfo *buffer = buffer_get(p_dst_buffer);
	ERR_FAIL_NULL(cmd);
	_flush_upload_barrier(cmd);
	ERR_FAIL_NULL(texture);
	ERR_FAIL_NULL(buffer);

	for (uint32_t region_index = 0; region_index < p_regions.size(); region_index++) {
		const BufferTextureCopyRegion &region = p_regions[region_index];

		DkCopyBuf copy;
		copy.addr = buffer->gpu_addr + region.buffer_offset;
		// In bytes, as for uploads: the value goes straight to the copy engine's pitch register.
		copy.rowLength = region.row_pitch != 0 ? (uint32_t)region.row_pitch : (uint32_t)region.texture_region_size.x * texture->bytes_per_pixel;
		// Despite its name, `imageHeight` is the layer stride in bytes; Godot packs slices at `row_pitch` x block rows.
		copy.imageHeight = copy.rowLength * _block_rows(texture->format, (uint32_t)region.texture_region_size.y);

		DkImageView *view = texture->view_get(region.texture_subresource.mipmap, region.texture_subresource.layer);
		DkImageRect rect = { (uint32_t)region.texture_offset.x, (uint32_t)region.texture_offset.y, (uint32_t)region.texture_offset.z,
			(uint32_t)region.texture_region_size.x, (uint32_t)region.texture_region_size.y, (uint32_t)region.texture_region_size.z };
		const uint64_t extent = region.buffer_offset + _copy_buffer_extent(copy, texture->format, texture->bytes_per_pixel, rect.width, rect.height, rect.depth);
		if (extent > _buffer_allocation_size(buffer)) {
			ERR_PRINT(vformat("Switch: a readback would write past its %d-byte buffer (offset %d, row %d bytes, %dx%dx%d fmt %d); skipped.",
					_buffer_allocation_size(buffer), region.buffer_offset, copy.rowLength, rect.width, rect.height, rect.depth, (int)texture->format));
			continue;
		}
		dkCmdBufCopyImageToBuffer(cmd->cmd_buf, view, &rect, &copy, 0);
	}
}

/*******************/
/**** RENDERING ****/
/*******************/

RDD::RenderPassID RenderingDeviceDriverDeko3D::render_pass_create(VectorView<Attachment> p_attachments, VectorView<Subpass> p_subpasses, VectorView<SubpassDependency> p_subpass_dependencies, uint32_t p_view_count, AttachmentReference p_fragment_density_map_attachment) {
	RenderPassInfo *render_pass = render_passes_allocator.alloc();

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
}

void RenderingDeviceDriverDeko3D::command_begin_render_pass(CommandBufferID p_cmd_buffer, RenderPassID p_render_pass, FramebufferID p_framebuffer, CommandBufferType p_cmd_buffer_type, const Rect2i &p_rect, VectorView<RenderPassClearValue> p_clear_values) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	FramebufferInfo *framebuffer = (FramebufferInfo *)p_framebuffer.id;
	RenderPassInfo *render_pass = (RenderPassInfo *)p_render_pass.id;
	ERR_FAIL_NULL(cmd);
	_flush_upload_barrier(cmd);
	cmd->pass_draw_index = 0;
	cmd->pass_shaders = String();
	trace_draw_pass++;
	if (gpu_serialize_pass_begin) {
		dkCmdBufBarrier(cmd->cmd_buf, gpu_serialize_barrier ? DkBarrier_Full : DkBarrier_None, gpu_serialize_invalidate);
	}
	ERR_FAIL_NULL(framebuffer);
	ERR_FAIL_NULL(render_pass);
	{
		const uint32_t slot = _crumb_slot(cmd);
		if (slot != UINT32_MAX) {
			CommandBufferInfo::Crumb crumb;
			crumb.slot = slot;
			crumb.width = framebuffer->width;
			crumb.height = framebuffer->height;
			crumb.swapchain = framebuffer->swap_chain != nullptr;
			for (uint32_t i = 0; i < MIN(render_pass->attachments.size(), 4u); i++) {
				crumb.formats[i] = render_pass->attachments[i].format;
			}
			for (uint32_t i = 0; i < framebuffer->attachments.size(); i++) {
				_crumb_capture_texture(crumb.attachments, texture_get(framebuffer->attachments[i]), i, false);
			}
			crumb.render_area = p_rect;
			cmd->crumbs.push_back(crumb);
			_crumb_report(cmd, slot);
		}
	}

	cmd->current_framebuffer = framebuffer;

	if (gpu_timing && timing_pass_ordinal < TIMED_PASSES) {
		cmd->pass_ordinal = (int32_t)timing_pass_ordinal++;
		cmd->pass_timestamp_start = _timestamp_write(cmd->cmd_buf);
		{
			uint32_t colors = 0, depth = 0;
			for (const RenderPassInfo::Attachment &attachment : render_pass->attachments) {
				(attachment.is_depth ? depth : colors)++;
			}
			timing_pass_label[cmd->pass_ordinal] = vformat("%s%dx%d c%d d%d fmt%d", framebuffer->swap_chain ? "swapchain " : "",
					(int)framebuffer->width, (int)framebuffer->height, (int)colors, (int)depth,
					render_pass->attachments.is_empty() ? -1 : (int)render_pass->attachments[0].format);
		}
	}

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

	cmd->current_render_pass = render_pass;
	cmd->current_subpass = 0;

	// Clears happen with every target bound on its own and the scissor opened to the whole framebuffer:
	// a pass's attachments are not all targets of its first subpass (resolve targets never are), and a
	// scissor left by an earlier, smaller pass would clip the clear.
	_set_viewport_scissor(cmd, Rect2i(0, 0, (int)framebuffer->width, (int)framebuffer->height), framebuffer->width, framebuffer->height);
	for (uint32_t i = 0; i < render_pass->attachments.size() && i < p_clear_values.size(); i++) {
		const RenderPassInfo::Attachment &attachment = render_pass->attachments[i];
		const bool clear_color = !attachment.is_depth && attachment.load_op == ATTACHMENT_LOAD_OP_CLEAR;
		const bool clear_depth = attachment.is_depth && (attachment.load_op == ATTACHMENT_LOAD_OP_CLEAR || attachment.stencil_load_op == ATTACHMENT_LOAD_OP_CLEAR);
		if (!clear_color && !clear_depth) {
			continue;
		}
		DkImageView *view = _attachment_view(framebuffer, i);
		if (view == nullptr) {
			continue;
		}
		if (clear_color) {
			dkCmdBufBindRenderTarget(cmd->cmd_buf, view, nullptr);
			dkCmdBufClearColorFloat(cmd->cmd_buf, 0, 0xf, p_clear_values[i].color.r, p_clear_values[i].color.g,
					p_clear_values[i].color.b, p_clear_values[i].color.a);
		} else {
			dkCmdBufBindRenderTargets(cmd->cmd_buf, nullptr, 0, view);
			dkCmdBufClearDepthStencil(cmd->cmd_buf, attachment.load_op == ATTACHMENT_LOAD_OP_CLEAR, p_clear_values[i].depth,
					attachment.stencil_load_op == ATTACHMENT_LOAD_OP_CLEAR ? 0xff : 0, (uint8_t)p_clear_values[i].stencil);
		}
	}

	_bind_subpass_targets(cmd);
	_set_viewport_scissor(cmd, p_rect, framebuffer->width, framebuffer->height);
}

DkImageView *RenderingDeviceDriverDeko3D::_attachment_view(FramebufferInfo *p_framebuffer, uint32_t p_attachment) {
	if (p_framebuffer == nullptr || p_attachment == AttachmentReference::UNUSED || p_attachment >= p_framebuffer->attachments.size()) {
		return nullptr;
	}
	// A framebuffer attachment carries no subresource: a slice is bound at its own base mip and layer.
	TextureInfo *texture = texture_get(p_framebuffer->attachments[p_attachment]);
	return texture != nullptr ? texture->view_get(texture->slice_mipmap, texture->slice_layer) : nullptr;
}

void RenderingDeviceDriverDeko3D::_bind_subpass_targets(CommandBufferInfo *p_cmd) {
	// Only the subpass's own references are targets: binding every attachment would put a multisampled
	// target and its single-sampled resolve target side by side, and the shader writes the first.
	FramebufferInfo *framebuffer = p_cmd->current_framebuffer;
	RenderPassInfo *render_pass = p_cmd->current_render_pass;
	DkImageView *color_views[8] = {};
	uint32_t color_count = 0;
	DkImageView *depth_view = nullptr;
	if (p_cmd->current_subpass < render_pass->subpasses.size()) {
		const Subpass &subpass = render_pass->subpasses[p_cmd->current_subpass];
		for (const AttachmentReference &reference : subpass.color_references) {
			DkImageView *view = _attachment_view(framebuffer, reference.attachment);
			if (view == nullptr || color_count >= 8) {
				break; // deko3d binds a dense array; an unused slot ends it.
			}
			color_views[color_count++] = view;
		}
		depth_view = _attachment_view(framebuffer, subpass.depth_stencil_reference.attachment);
	} else {
		for (uint32_t i = 0; i < framebuffer->attachments.size() && i < render_pass->attachments.size(); i++) {
			DkImageView *view = _attachment_view(framebuffer, i);
			if (render_pass->attachments[i].is_depth) {
				depth_view = view;
			} else if (view != nullptr && color_count < 8) {
				color_views[color_count++] = view;
			}
		}
	}
	// A depth-only pass (shadow maps) has zero colour targets; deko3d rejects a null colour view.
	dkCmdBufBindRenderTargets(p_cmd->cmd_buf, color_count > 0 ? color_views : nullptr, color_count, depth_view);
}

void RenderingDeviceDriverDeko3D::_resolve_subpass(CommandBufferInfo *p_cmd) {
	RenderPassInfo *render_pass = p_cmd->current_render_pass;
	if (render_pass == nullptr || p_cmd->current_subpass >= render_pass->subpasses.size()) {
		return;
	}
	const Subpass &subpass = render_pass->subpasses[p_cmd->current_subpass];
	bool barrier_issued = false;
	for (uint32_t i = 0; i < subpass.resolve_references.size() && i < subpass.color_references.size(); i++) {
		DkImageView *source = _attachment_view(p_cmd->current_framebuffer, subpass.color_references[i].attachment);
		DkImageView *destination = _attachment_view(p_cmd->current_framebuffer, subpass.resolve_references[i].attachment);
		if (source == nullptr || destination == nullptr) {
			continue;
		}
		if (!barrier_issued) {
			// The resolve reads what this subpass rendered.
			dkCmdBufBarrier(p_cmd->cmd_buf, DkBarrier_Fragments, 0);
			barrier_issued = true;
		}
		dkCmdBufResolveImage(p_cmd->cmd_buf, source, destination);
	}
	if (barrier_issued) {
		dkCmdBufBarrier(p_cmd->cmd_buf, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
	}
}

void RenderingDeviceDriverDeko3D::command_next_render_subpass(CommandBufferID p_cmd_buffer, CommandBufferType p_cmd_buffer_type) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	ERR_FAIL_NULL(cmd);
	if (cmd->current_render_pass == nullptr || cmd->current_framebuffer == nullptr) {
		return;
	}
	_resolve_subpass(cmd);
	cmd->current_subpass++;
	_bind_subpass_targets(cmd);
}

void RenderingDeviceDriverDeko3D::command_end_render_pass(CommandBufferID p_cmd_buffer) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	ERR_FAIL_NULL(cmd);
	if (cmd->current_render_pass != nullptr && cmd->current_framebuffer != nullptr && cmd->current_framebuffer->swap_chain == nullptr) {
		_resolve_subpass(cmd);
	}

	if (cmd->pass_timestamp_start != UINT32_MAX) {
		if (!cmd->pass_shaders.is_empty() && cmd->pass_ordinal < TIMED_PASSES) {
			timing_pass_label[cmd->pass_ordinal] += " " + cmd->pass_shaders;
		}
		const uint32_t end = _timestamp_write(cmd->cmd_buf);
		if (end != UINT32_MAX) {
			cmd->pass_spans.push_back({ cmd->pass_timestamp_start, end, cmd->pass_ordinal });
		}
		cmd->pass_timestamp_start = UINT32_MAX;
	}

	if (!cmd->crumbs.is_empty()) {
		if (!gpu_breadcrumbs_lite) {
			dkCmdBufBarrier(cmd->cmd_buf, DkBarrier_Fragments, 0); // As for draws: the pass is done when its fragments are.
		}
		_crumb_report(cmd, cmd->crumbs[cmd->crumbs.size() - 1].slot + 1);
	}

	// deko3d ends a pass implicitly when the next render target is bound; there is no explicit end.
	cmd->current_framebuffer = nullptr;
	cmd->current_render_pass = nullptr;
	cmd->current_subpass = 0;
}

void RenderingDeviceDriverDeko3D::command_render_set_viewport(CommandBufferID p_cmd_buffer, VectorView<Rect2i> p_viewports) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	ERR_FAIL_NULL(cmd);
	if (p_viewports.size() > 0) {
		cmd->last_viewport = p_viewports[0];
	}
	for (uint32_t i = 0; i < p_viewports.size(); i++) {
		DkViewport viewport = { (float)p_viewports[i].position.x, (float)p_viewports[i].position.y,
			(float)p_viewports[i].size.width, (float)p_viewports[i].size.height, 0.0f, 1.0f };
		dkCmdBufSetViewports(cmd->cmd_buf, i, &viewport, 1);
	}
}

void RenderingDeviceDriverDeko3D::command_render_set_scissor(CommandBufferID p_cmd_buffer, VectorView<Rect2i> p_scissors) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	ERR_FAIL_NULL(cmd);
	if (p_scissors.size() > 0) {
		cmd->last_scissor = p_scissors[0];
	}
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
	if (cmd->current_framebuffer != nullptr && !cmd->crumbs.is_empty()) {
		LocalVector<PipelineInfo *> &pipelines = cmd->crumbs[cmd->crumbs.size() - 1].pipelines;
		if (pipelines.find(pipeline) < 0) {
			pipelines.push_back(pipeline);
		}
	}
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
	_bind_spec_constants(cmd, pipeline, false);

	dkCmdBufBindRasterizerState(cmd->cmd_buf, &pipeline->rasterizer_state);
	dkCmdBufBindMultisampleState(cmd->cmd_buf, &pipeline->multisample_state);
	dkCmdBufBindColorState(cmd->cmd_buf, &pipeline->color_state);
	dkCmdBufBindColorWriteState(cmd->cmd_buf, &pipeline->color_write_state);
	dkCmdBufBindDepthStencilState(cmd->cmd_buf, &pipeline->depth_stencil_state);
	if (!pipeline->blend_states.is_empty()) {
		dkCmdBufBindBlendStates(cmd->cmd_buf, 0, pipeline->blend_states.ptr(), (uint32_t)pipeline->blend_states.size());
	}

	VertexFormatInfo *vertex_format = (VertexFormatInfo *)pipeline->vertex_format.id;
	// Always rebind both states: a pipeline without vertex inputs (fullscreen passes, `CubeToDp`) would otherwise inherit
	// the previous pipeline's attributes, and the hardware keeps fetching them through whatever buffers are bound.
	const bool has_attribs = vertex_format != nullptr && !vertex_format->attribs.is_empty();
	const bool has_buffers = vertex_format != nullptr && !vertex_format->buffers.is_empty();
	dkCmdBufBindVtxAttribState(cmd->cmd_buf, has_attribs ? vertex_format->attribs.ptr() : nullptr, has_attribs ? (uint32_t)vertex_format->attribs.size() : 0);
	dkCmdBufBindVtxBufferState(cmd->cmd_buf, has_buffers ? vertex_format->buffers.ptr() : nullptr, has_buffers ? (uint32_t)vertex_format->buffers.size() : 0);
}

void RenderingDeviceDriverDeko3D::command_bind_render_uniform_sets(CommandBufferID p_cmd_buffer, VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	ERR_FAIL_NULL(cmd);

	// Uniform and storage buffers are bound by GPU address; textures and samplers go through the command
	// buffer's descriptor arrays. Both use the flat slots the baker assigned.
	ShaderInfo *shader = (ShaderInfo *)p_shader.id;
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
			// The baker promotes some read-only storage buffers to uniform blocks (constant-cache reads instead of
			// uncached global loads) and flags their slot; those bind as uniform buffers, capped at 64 KiB.
			const bool promoted = (slot & RenderingShaderContainerDeko3D::PROMOTED_SLOT_FLAG) != 0;
			const uint32_t bind_slot = slot & ~RenderingShaderContainerDeko3D::PROMOTED_SLOT_FLAG;
			const bool is_ssbo_type = uniform.type == UNIFORM_TYPE_STORAGE_BUFFER || uniform.type == UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC;
			const bool is_ubo = uniform.type == UNIFORM_TYPE_UNIFORM_BUFFER || uniform.type == UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC || (is_ssbo_type && promoted);
			const bool is_ssbo = is_ssbo_type && !promoted;
			if (is_ubo || is_ssbo) {
				BufferInfo *buffer = buffer_get(BufferID(uniform.ids[0].id));
				if (buffer != nullptr) {
					const uint64_t ring = buffer->dynamic ? (uint64_t)buffer->frame_idx * buffer->size : 0;
					DkBufExtents extents = { buffer->gpu_addr + ring, (uint32_t)buffer->size };
					if (is_ubo) {
						extents.size = CLAMP(extents.size, (uint32_t)DK_UNIFORM_BUF_ALIGNMENT, (uint32_t)DK_UNIFORM_BUF_MAX_SIZE);
						ERR_CONTINUE_MSG((uint32_t)extents.addr % (uint32_t)DK_UNIFORM_BUF_ALIGNMENT != 0, "Switch: a uniform buffer is not 256-byte aligned.");
						if (bind_slot < 16) {
							cmd->bound_ubo[bind_slot] = extents;
						}
						dkCmdBufBindUniformBuffers(cmd->cmd_buf, DkStage_Vertex, bind_slot, &extents, 1);
						dkCmdBufBindUniformBuffers(cmd->cmd_buf, DkStage_Fragment, bind_slot, &extents, 1);
						dkCmdBufBindUniformBuffers(cmd->cmd_buf, DkStage_Compute, bind_slot, &extents, 1);
					} else {
						if (bind_slot < 16) {
							cmd->bound_ssbo[bind_slot] = extents;
						}
						dkCmdBufBindStorageBuffers(cmd->cmd_buf, DkStage_Vertex, bind_slot, &extents, 1);
						dkCmdBufBindStorageBuffers(cmd->cmd_buf, DkStage_Fragment, bind_slot, &extents, 1);
						dkCmdBufBindStorageBuffers(cmd->cmd_buf, DkStage_Compute, bind_slot, &extents, 1);
					}
				}
			} else if (uniform.type != UNIFORM_TYPE_SAMPLER && uniform.type != UNIFORM_TYPE_SAMPLER_WITH_TEXTURE &&
					uniform.type != UNIFORM_TYPE_TEXTURE && uniform.type != UNIFORM_TYPE_TEXTURE_BUFFER && uniform.type != UNIFORM_TYPE_IMAGE) {
				// Textures and samplers are bound through the descriptor arrays; anything else reaching here is
				// a binding nothing handles.
				ERR_PRINT_ONCE(vformat("Switch: uniform type %d is not bound (set %d, binding %d).",
						(int)uniform.type, (int)set, (int)uniform.binding));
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
	if (_debug_skip_draw(cmd)) {
		return;
	}
	_order_draw(cmd);
	_bind_draw_descriptors(cmd);
	dkCmdBufDraw(cmd->cmd_buf, Deko3DCommon::primitive(pipeline->primitive), p_vertex_count, p_instance_count, p_base_vertex, p_first_instance);
	_trace_draw_geometry(cmd, false, p_vertex_count, p_instance_count, 0, (int32_t)p_base_vertex, p_first_instance);
	_crumb_draw(cmd, false, p_vertex_count, p_instance_count, p_base_vertex, 0, p_first_instance);
	if (!cmd->crumbs.is_empty()) {
		cmd->crumbs[cmd->crumbs.size() - 1].draws++;
	}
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
	if (_debug_skip_draw(cmd)) {
		return;
	}
	_order_draw(cmd);
	_bind_draw_descriptors(cmd);
	// The viewport and scissor are the engine's: it sets them per draw list and per region (shadow atlas
	// quadrants, cube faces), so resetting them to the whole framebuffer here would draw every region
	// over the full target. A stale sample mask, on the other hand, silently discards every fragment.
	dkCmdBufSetSampleMask(cmd->cmd_buf, 0xFFFFu);
	dkCmdBufDrawIndexed(cmd->cmd_buf, Deko3DCommon::primitive(pipeline->primitive), p_index_count, p_instance_count, p_first_index, p_vertex_offset, p_first_instance);
	_trace_draw_geometry(cmd, true, p_index_count, p_instance_count, p_first_index, p_vertex_offset, p_first_instance);
	_crumb_draw(cmd, true, p_index_count, p_instance_count, p_first_index, p_vertex_offset, p_first_instance);
	if (!cmd->crumbs.is_empty()) {
		cmd->crumbs[cmd->crumbs.size() - 1].draws++;
	}
	cmd->push_fresh = true;
}

void RenderingDeviceDriverDeko3D::command_render_draw_indexed_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	BufferInfo *indirect = buffer_get(p_indirect_buffer);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(cmd->current_pipeline);
	ERR_FAIL_NULL(indirect);
	if (_debug_skip_draw(cmd)) {
		return;
	}
	_order_draw(cmd);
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
	if (_debug_skip_draw(cmd)) {
		return;
	}
	_order_draw(cmd);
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
		}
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
	cmd->last_idx_addr = buffer->gpu_addr + ring_offset + p_offset;
	cmd->last_idx_32 = p_format != INDEX_BUFFER_FORMAT_UINT16;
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
	PipelineInfo *pipeline = pipelines_allocator.alloc();
	pipeline->spec_memblock = _spec_constants_create(p_specialization_constants);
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
	_defer_mem_block_free(pipeline->spec_memblock);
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

	DkBufExtents extents = { cmd->push_gpu_addr + cmd->push_current, slot_size };
	// The baker turns the push-constant block into a std430 storage block at this slot, so that std430
	// packing is preserved (a uniform block would have to be std140, which moves every member after the
	// first vec2).
	cmd->bound_ssbo[CommandBufferInfo::PUSH_CONSTANT_SLOT] = extents;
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
	_bind_spec_constants(cmd, pipeline, true);
}

void RenderingDeviceDriverDeko3D::command_bind_compute_uniform_sets(CommandBufferID p_cmd_buffer, VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) {
	command_bind_render_uniform_sets(p_cmd_buffer, p_uniform_sets, p_shader, p_first_set_index, p_set_count, p_dynamic_offsets);
}

void RenderingDeviceDriverDeko3D::command_compute_dispatch(CommandBufferID p_cmd_buffer, uint32_t p_x_groups, uint32_t p_y_groups, uint32_t p_z_groups) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	ERR_FAIL_NULL(cmd);
	_flush_upload_barrier(cmd);
	if (_debug_skip_draw(cmd)) {
		return;
	}
	_order_draw(cmd);
	_bind_draw_descriptors(cmd);
	if (_debug_bind_only(cmd)) {
		cmd->push_fresh = true;
		return;
	}
	const bool crumb = _crumb_op_begin(cmd, "dispatch", p_x_groups, p_y_groups, p_z_groups);
	dkCmdBufDispatchCompute(cmd->cmd_buf, p_x_groups, p_y_groups, p_z_groups);
	_debug_after_dispatch(cmd);
	if (crumb) {
		_crumb_op_end(cmd);
	}
	cmd->push_fresh = true;
}

void RenderingDeviceDriverDeko3D::command_compute_dispatch_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset) {
	CommandBufferInfo *cmd = cmd_buf_get(p_cmd_buffer);
	BufferInfo *indirect = buffer_get(p_indirect_buffer);
	ERR_FAIL_NULL(cmd);
	_flush_upload_barrier(cmd);
	ERR_FAIL_NULL(indirect);
	if (_debug_skip_draw(cmd)) {
		return;
	}
	_order_draw(cmd);
	_bind_draw_descriptors(cmd);
	const bool crumb = _crumb_op_begin(cmd, "indirect dispatch");
	dkCmdBufDispatchComputeIndirect(cmd->cmd_buf, indirect->gpu_addr + p_offset);
	_debug_after_dispatch(cmd);
	if (crumb) {
		_crumb_op_end(cmd);
	}
	cmd->push_fresh = true;
}

DkMemBlock RenderingDeviceDriverDeko3D::_spec_constants_create(VectorView<PipelineSpecializationConstant> p_constants) {
	if (p_constants.size() == 0) {
		return nullptr;
	}
	DkMemBlock block = _mem_block_create(SPEC_CONSTANT_BLOCK_SIZE, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
	ERR_FAIL_NULL_V(block, nullptr);
	uint32_t *words = (uint32_t *)dkMemBlockGetCpuAddr(block);
	memset(words, 0, SPEC_CONSTANT_BLOCK_SIZE);
	// std140 `uvec4 values[8]` packs the 32 words contiguously; the mask follows at offset 128.
	uint32_t mask = 0;
	for (uint32_t i = 0; i < p_constants.size(); i++) {
		const PipelineSpecializationConstant &constant = p_constants[i];
		if (constant.constant_id >= SPEC_CONSTANT_COUNT) {
			ERR_PRINT_ONCE(vformat("Switch: specialization constant %d is beyond the %d the baker supports.", (int)constant.constant_id, (int)SPEC_CONSTANT_COUNT));
			continue;
		}
		words[constant.constant_id] = constant.type == PIPELINE_SPECIALIZATION_CONSTANT_TYPE_BOOL ? (constant.bool_value ? 1u : 0u) : constant.int_value;
		mask |= 1u << constant.constant_id;
	}
	words[SPEC_CONSTANT_COUNT] = mask;
	return block;
}

void RenderingDeviceDriverDeko3D::_bind_spec_constants(CommandBufferInfo *p_cmd, PipelineInfo *p_pipeline, bool p_compute) {
	if (spec_zero_memblock == nullptr) {
		spec_zero_memblock = _mem_block_create(SPEC_CONSTANT_BLOCK_SIZE, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
		ERR_FAIL_NULL(spec_zero_memblock);
		memset(dkMemBlockGetCpuAddr(spec_zero_memblock), 0, SPEC_CONSTANT_BLOCK_SIZE);
	}
	DkMemBlock block = p_pipeline->spec_memblock != nullptr ? p_pipeline->spec_memblock : spec_zero_memblock;
	const DkBufExtents extents = { dkMemBlockGetGpuAddr(block), SPEC_CONSTANT_BLOCK_SIZE };
	if (SPEC_CONSTANT_SLOT < 16) {
		p_cmd->bound_ubo[SPEC_CONSTANT_SLOT] = extents;
	}
	if (p_compute) {
		dkCmdBufBindUniformBuffers(p_cmd->cmd_buf, DkStage_Compute, SPEC_CONSTANT_SLOT, &extents, 1);
	} else {
		dkCmdBufBindUniformBuffers(p_cmd->cmd_buf, DkStage_Vertex, SPEC_CONSTANT_SLOT, &extents, 1);
		dkCmdBufBindUniformBuffers(p_cmd->cmd_buf, DkStage_Fragment, SPEC_CONSTANT_SLOT, &extents, 1);
	}
}

RDD::PipelineID RenderingDeviceDriverDeko3D::compute_pipeline_create(ShaderID p_shader, VectorView<PipelineSpecializationConstant> p_specialization_constants) {
	PipelineInfo *pipeline = pipelines_allocator.alloc();
	pipeline->shader = p_shader;
	pipeline->is_compute = true;
	pipeline->spec_memblock = _spec_constants_create(p_specialization_constants);
	return PipelineID(pipeline);
}

/************/
/**** MISC **/
/************/

void RenderingDeviceDriverDeko3D::begin_segment(uint32_t p_frame_index, uint32_t p_frames_drawn) {
	frames_drawn = p_frames_drawn;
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
