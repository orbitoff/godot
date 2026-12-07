/**************************************************************************/
/*  rendering_device_driver_deko3d.h                                      */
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

#include "core/templates/hash_map.h"
#include "rendering_context_driver_deko3d.h"
#include "rendering_shader_container_deko3d.h"

#include <deko3d.h>

class RenderingDeviceDriverDeko3D : public RenderingDeviceDriver {
	struct BufferInfo {
		DkMemBlock memblock = nullptr;
		DkGpuAddr gpu_addr = 0;
		uint8_t *cpu_addr = nullptr;
		uint64_t size = 0;
		bool dynamic = false;
		uint32_t frame_idx = 0;
		uint64_t last_frame_mapped = UINT64_MAX;
	};

	struct TextureInfo {
		DkMemBlock memblock = nullptr;
		DkImage image = {};
		DkImageLayout layout = {};
		DkImageFormat dk_format = DkImageFormat_None;
		uint32_t image_flags = 0; // DkImageFlags the layout was made with.
		DataFormat format = DATA_FORMAT_MAX;
		TextureType type = TEXTURE_TYPE_2D;
		uint32_t width = 0;
		uint32_t height = 0;
		uint32_t depth = 0;
		uint32_t layers = 0;
		uint32_t mipmaps = 0;
		uint32_t bytes_per_pixel = 0;
		uint64_t allocation_size = 0;
		bool cpu_readable = false;
		bool is_view = false;
		TextureInfo *original = nullptr;
		uint32_t slice_layer = 0;
		uint32_t slice_mipmap = 0;
		// Views are created on demand and kept alive until the texture is freed.
		LocalVector<DkImageView> views;
		LocalVector<uint64_t> view_keys;

		// `p_force_2d` is used when binding a single face/layer as a render target: deko3d wants a 2D view
		// there, while sampling a cubemap needs the cubemap view.
		// deko3d type the image was laid out with, and the type a slice is seen as (None: the image's own).
		DkImageType image_type = DkImageType_2D;
		DkImageType slice_view_type = DkImageType_None;
		// From the engine's texture view: the format the texture is seen as (None: its own) and the component
		// swizzle sampling applies (fonts store luminance-alpha as RG and read it as RRRG).
		DkImageFormat view_format = DkImageFormat_None;
		DkImageSwizzle swizzle[4] = { DkImageSwizzle_Red, DkImageSwizzle_Green, DkImageSwizzle_Blue, DkImageSwizzle_Alpha };
		bool is_layered() const {
			return image_type == DkImageType_1DArray || image_type == DkImageType_2DArray || image_type == DkImageType_2DMSArray ||
					image_type == DkImageType_Cubemap || image_type == DkImageType_CubemapArray;
		}
		// One mip and one layer of the texture (slice offsets applied), for render targets and copies.
		DkImageView *view_get(uint32_t p_mipmap, uint32_t p_layer, bool p_force_2d = false);
		// Every mip and layer the texture (or slice) exposes, for shader sampling.
		DkImageView *view_get_sampled();
	};

	struct SamplerInfo {
		DkSampler sampler = {};
	};

	struct VertexFormatInfo {
		LocalVector<DkVtxAttribState> attribs;
		LocalVector<DkVtxBufferState> buffers;
	};

	struct ShaderInfo {
		// One DKSH module per stage actually present in the container.
		struct Stage {
			DkMemBlock memblock = nullptr;
			DkShader shader = {};
			DkStage dk_stage = DkStage_Vertex;
			bool valid = false;
			uint32_t code_size = 0;
		};
		Stage stages[5];
		String name;
		uint32_t stage_mask = 0;
		uint32_t push_constant_size = 0;
		ShaderReflection reflection;
		// Flattened `layout(set, binding) -> slot` map produced by the shader baker.
		RenderingShaderContainerDeko3D::BindingLayout binding_layout;
		// Set indices the shader declares bindings in; sets bound at other indices are left out of its draws.
		uint32_t used_sets = 0;
	};

	struct RenderPassInfo {
		struct Attachment {
			DataFormat format = DATA_FORMAT_MAX;
			TextureSamples samples = TEXTURE_SAMPLES_1;
			AttachmentLoadOp load_op = ATTACHMENT_LOAD_OP_DONT_CARE;
			AttachmentStoreOp store_op = ATTACHMENT_STORE_OP_DONT_CARE;
			AttachmentLoadOp stencil_load_op = ATTACHMENT_LOAD_OP_DONT_CARE;
			AttachmentStoreOp stencil_store_op = ATTACHMENT_STORE_OP_DONT_CARE;
			bool is_depth = false;
		};
		LocalVector<Attachment> attachments;
		LocalVector<Subpass> subpasses;
	};

	struct SwapChainInfo {
		RenderingContextDriver::SurfaceID surface = 0;
		uint32_t width = 0;
		uint32_t height = 0;
		DataFormat format = DATA_FORMAT_R8G8B8A8_UNORM;
		// Three images: with two, the CPU cannot start recording a frame until the previous one is on screen,
		// so CPU and GPU time add up instead of overlapping. The native window supports triple buffering.
		static constexpr uint32_t IMAGE_COUNT = 3;
		DkImageLayout image_layout = {};
		DkMemBlock image_memory[IMAGE_COUNT] = {};
		DkImage images[IMAGE_COUNT] = {};
		DkImageView image_views[IMAGE_COUNT] = {};
		DkSwapchain swapchain = nullptr;
		uint32_t current_slot = 0;
		bool acquired = false;
		// Images acquired but not yet presented, oldest first: the engine can acquire more than one
		// image before presenting, and deko3d blocks the next acquire until each is handed back.
		static constexpr uint32_t MAX_PENDING = 4;
		uint32_t pending_slots[MAX_PENDING] = {};
		uint32_t pending_count = 0;
		uint32_t presented_count = 0;
		uint32_t acquired_count = 0;
		RenderPassID render_pass;
		// One framebuffer per image, made on first acquire: the engine never frees swapchain framebuffers.
		FramebufferID framebuffers[IMAGE_COUNT];
	};

	struct FramebufferInfo {
		RenderPassID render_pass;
		LocalVector<TextureID> attachments;
		uint32_t width = 0;
		uint32_t height = 0;
		// Set when the framebuffer wraps a swapchain image instead of render target textures.
		struct SwapChainInfo *swap_chain = nullptr;
		int swapchain_slot = -1;
	};

	struct PipelineInfo {
		ShaderID shader;
		bool debug_skip_reported = false; // `--switch-debug-skip-shader` logs each skipped pipeline once.
		VertexFormatID vertex_format;
		RenderPrimitive primitive = RENDER_PRIMITIVE_TRIANGLES;
		DkRasterizerState rasterizer_state = {};
		DkMultisampleState multisample_state = {};
		DkColorState color_state = {};
		DkColorWriteState color_write_state = {};
		DkDepthStencilState depth_stencil_state = {};
		LocalVector<DkBlendState> blend_states;
		uint32_t attachment_count = 0;
		bool is_compute = false;
		// False when the shader container had no code for this pipeline's stages, which happens for a
		// variant the export did not bake: drawing with it faults the GPU, so the draw is skipped.
		bool has_shaders = false;
		// Uniform buffer the baker reads specialization constants from (slot 15): 32 values, then the mask of
		// the ones this pipeline sets. Null when the pipeline sets none, so the shared zero block is bound.
		DkMemBlock spec_memblock = nullptr;
	};
	static constexpr uint32_t SPEC_CONSTANT_SLOT = 15;
	static constexpr uint32_t SPEC_CONSTANT_COUNT = 32;
	static constexpr uint32_t SPEC_CONSTANT_BLOCK_SIZE = 0x100;
	DkMemBlock spec_zero_memblock = nullptr;
	// Every distinct sampler descriptor gets a permanent index in one pool (texture handles carry a 12-bit
	// sampler index). Godot uses few distinct samplers, so draws never rewrite sampler descriptors.
	static constexpr uint32_t SAMPLER_POOL_SIZE = 4096;
	DkMemBlock sampler_pool_memblock = nullptr;
	uint32_t sampler_pool_count = 0;
	HashMap<uint64_t, uint32_t> sampler_pool_lookup;
	bool sampler_pool_grew = false;
	uint32_t _sampler_pool_index(const void *p_descriptor);

	struct UniformSetInfo {
		ShaderID shader;
		uint32_t set_index = 0;
		// Descriptor memory holding the image/sampler descriptors this set binds.
		DkMemBlock memblock = nullptr;
		DkGpuAddr gpu_addr = 0;
		uint8_t *cpu_addr = nullptr;
		uint32_t descriptor_count = 0;
		LocalVector<BoundUniform> uniforms;
		// Slots this set actually fills, so binding it copies only those and leaves the rest of the
		// command buffer's descriptor arrays intact.
		LocalVector<uint32_t> image_slots;
		LocalVector<uint32_t> sampler_slots;
		LocalVector<uint32_t> storage_slots; // Storage images (`imageXX`), a slot space of their own.
		// The texture behind each filled slot, for breadcrumbs (pointers only, never dereferenced after a free).
		struct TextureInfo *slot_textures[DK_NUM_TEXTURE_BINDINGS] = {};
		struct TextureInfo *storage_textures[DK_NUM_IMAGE_BINDINGS] = {};
		uint64_t created_submit = 0;
	};

	// deko3d binds one image and one sampler descriptor array per command buffer, shared by every stage,
	// so a set's descriptors are copied into the command buffer's own array when it is bound.
	static constexpr uint32_t MAX_TEXTURE_SLOTS = 32;
	static constexpr uint32_t MAX_SAMPLER_SLOTS = 32;
	static constexpr uint32_t DESCRIPTOR_SIZE = 0x20; // DK_IMAGE_DESCRIPTOR_ALIGNMENT
	static constexpr uint32_t MAX_STORAGE_IMAGE_SLOTS = DK_NUM_IMAGE_BINDINGS;
	// Every draw and dispatch gets a fresh table of texture then storage image descriptors, claimed in order from one
	// ring shared by all recordings. Indices must not come back quickly with other contents: deko3d never invalidates
	// the compute side's texture header cache (the QMD invalidate bits stay clear), so a compute shader can sample a
	// header cached for the same index in an earlier recording, for a texture freed since. Here an index returns only
	// after RING_TABLES tables (~10 frames), long after any cache has let it go.
	static constexpr uint32_t DESCRIPTOR_TABLE_ENTRIES = DK_NUM_TEXTURE_BINDINGS + DK_NUM_IMAGE_BINDINGS;
	static constexpr uint32_t DESCRIPTOR_TABLE_SIZE = DESCRIPTOR_TABLE_ENTRIES * 0x20;
	static constexpr uint32_t DESCRIPTOR_RING_TABLES = 16384; // 20 MiB; 16384 * 40 indices stay below the 2^20 handle limit.
	DkMemBlock descriptor_ring = nullptr;
	uint64_t descriptor_ring_next = 0; // Tables claimed so far; the next table is `descriptor_ring_next % DESCRIPTOR_RING_TABLES`.
	struct DescriptorRingMark {
		uint64_t submit = 0;
		uint64_t start = 0;
	};
	LocalVector<DescriptorRingMark> descriptor_ring_marks; // Submitted recordings not known complete, oldest first.
	// A uniform set's block: texture descriptors, then samplers, then storage image descriptors.
	static constexpr uint32_t STORAGE_DESCRIPTOR_OFFSET = (MAX_TEXTURE_SLOTS + MAX_SAMPLER_SLOTS) * DESCRIPTOR_SIZE;
	static constexpr uint32_t DESCRIPTOR_BLOCK_SIZE = STORAGE_DESCRIPTOR_OFFSET + MAX_STORAGE_IMAGE_SLOTS * DESCRIPTOR_SIZE;

	struct CommandPoolInfo {
		CommandBufferType type = COMMAND_BUFFER_TYPE_PRIMARY;
		LocalVector<CommandBufferID> command_buffers;
	};

	struct CommandBufferInfo {
		RenderingDeviceDriverDeko3D *owner = nullptr;
		DkCmdBuf cmd_buf = nullptr;
		DkMemBlock memblock = nullptr;
		uint32_t timestamp_start = UINT32_MAX;
		uint32_t pass_timestamp_start = UINT32_MAX;
		int32_t pass_ordinal = -1;
		struct PassSpan {
			uint32_t start = 0;
			uint32_t end = 0;
			int32_t pass = 0;
		};
		LocalVector<PassSpan> pass_spans; // Recorded here, given a submission index when submitted.
		// Chunks appended on demand while recording, so a busy frame is not bounded by one block.
		LocalVector<DkMemBlock> extra_memblocks;
		CommandPoolID pool;
		bool is_compute = false;
		FramebufferInfo *current_framebuffer = nullptr;
		// Breadcrumbs (see `_crumb_slot`): one entry per render pass, plus the end of the recording.
		struct Crumb {
			uint32_t slot = 0; // Two report slots: begin, end.
			bool compute = false; // A command outside any render pass (dispatch, copy, clear, barrier) rather than a pass.
			const char *op = nullptr; // Its label; `groups` holds the dispatch size.
			String detail; // What the command touched (sizes, formats), filled only while breadcrumbs are on.
			uint32_t groups[3] = {};
			uint32_t width = 0;
			uint32_t height = 0;
			bool swapchain = false;
			DataFormat formats[4] = { DATA_FORMAT_MAX, DATA_FORMAT_MAX, DATA_FORMAT_MAX, DATA_FORMAT_MAX };
			uint32_t draws = 0;
			LocalVector<struct PipelineInfo *> pipelines;
			// One report per draw, written when the draw has finished; the first missing one is the draw that faulted.
			struct Draw {
				uint32_t slot = 0;
				struct PipelineInfo *pipeline = nullptr;
				bool indexed = false;
				uint32_t count = 0;
				uint32_t instances = 0;
				uint32_t first = 0;
				int32_t vertex_offset = 0;
				uint32_t first_instance = 0;
				uint32_t push[16] = {};
				uint64_t vtx_addr = 0;
				uint64_t idx_addr = 0;
				bool idx_32 = false;
				// The textures and storage images the draw could read, captured when it was recorded.
				struct Texture {
					uint8_t slot = 0;
					bool storage = false;
					bool is_view = false;
					uint8_t image_type = 0;
					uint8_t view_type = 0;
					uint16_t format = 0;
					uint64_t gpu_addr = 0;
					uint64_t size = 0;
					uint32_t width = 0;
					uint32_t height = 0;
					uint32_t depth = 0;
					uint32_t layers = 0;
					uint32_t mipmaps = 0;
					uint32_t slice_layer = 0;
					uint32_t slice_mipmap = 0;
					uint32_t descriptor[8] = {}; // The texture header as written into the draw's table.
					// Where that header lives, to read back what the GPU saw after a fault (a GPU write can corrupt it).
					const uint8_t *live_descriptor = nullptr;
					uint32_t sampler_index = UINT32_MAX;
					uint32_t sampler_descriptor[8] = {}; // The sampler entry as it was in the pool.
				};
				LocalVector<Texture> textures;
				Rect2i viewport;
				Rect2i scissor;
				uint8_t vertex_attribs = 0; // Enabled by the pipeline's vertex format.
				uint8_t vertex_buffers = 0;
				// Uniform and storage buffers bound when the draw was recorded (push constants are storage slot 14).
				struct Buffer {
					uint8_t slot = 0;
					bool uniform = false;
					uint64_t gpu_addr = 0;
					uint32_t size = 0;
				};
				LocalVector<Buffer> buffers;
				// Every uniform of every bound set: set << 24 | binding << 16 | type << 8, and the slot it resolves to
				// in the draw's shader (UINT32_MAX: the shader declares no such binding).
				LocalVector<uint32_t> uniforms;
				LocalVector<uint32_t> uniform_slots;
			};
			LocalVector<Draw> draw_crumbs;
			LocalVector<Draw::Texture> attachments; // The pass's render targets, recorded like draw textures.
			Rect2i render_area;
			LocalVector<Draw::Buffer> buffers; // For a dispatch: the buffers it could read and write.
			LocalVector<Draw::Texture> textures; // For a dispatch: its textures and storage images.
		};
		uint64_t last_idx_addr = 0;
		bool last_idx_32 = false;
		Rect2i last_viewport;
		Rect2i last_scissor;
		// The buffers bound to each slot, for breadcrumbs (all graphics stages get the same bindings).
		DkBufExtents bound_ubo[16] = {};
		DkBufExtents bound_ssbo[16] = {};
		LocalVector<Crumb> crumbs;
		uint32_t end_crumb_slot = UINT32_MAX;
		// Uploads leave the texture cache stale; one invalidating barrier before the next reader covers all of them.
		bool upload_barrier_pending = false;
		RenderPassInfo *current_render_pass = nullptr;
		uint32_t current_subpass = 0;
		String pass_shaders; // Shader families drawn in the current pass, for the timing report.
		bool barrier_since_draw = false; // A full barrier was recorded since the last draw, so `_order_draw` has nothing to add.
		uint32_t pass_draw_index = 0; // Draws so far in the current render pass (`--switch-gpu-serialize-draw`).
		PipelineInfo *current_pipeline = nullptr;
		// Uniform sets referenced by the next draw. Their descriptors are materialised into a fresh table
		// at draw time, because Godot may issue consecutive draws without rebinding the pipeline.
		LocalVector<UniformSetID> descriptor_sets;
		DkGpuAddr last_vtx_addr = 0;
		uint32_t texture_mask = 0;
		uint32_t sampler_mask = 0;
		// Ring holding this command buffer's push constants, which the baker turns into a std140 UBO at a
		// fixed slot: each bind bumps along it so one binding does not overwrite another's data.
		static constexpr uint32_t PUSH_CONSTANT_SLOT = 14;
		DkMemBlock push_memblock = nullptr;
		DkGpuAddr push_gpu_addr = 0;
		uint8_t *push_cpu_addr = nullptr;
		uint32_t push_offset = 0;
		uint32_t push_current = 0;
		bool push_fresh = true;
		uint8_t *descriptor_cpu_addr = nullptr; // The current draw's table in the descriptor ring.
		uint64_t descriptor_ring_start = 0; // Ring position when the recording began (see `descriptor_ring_next`).
		bool descriptors_bound = false;
		// The image pool (the driver's descriptor ring) and the sampler pool are bound once per recording.
		bool descriptor_pools_bound = false;
		uint32_t descriptor_table_base = 0; // First image index of the current draw's table.
		uint16_t slot_samplers[32] = {};
		// What the current descriptor table holds, for breadcrumbs.
		TextureInfo *bound_textures[DK_NUM_TEXTURE_BINDINGS] = {};
		TextureInfo *bound_storage[DK_NUM_IMAGE_BINDINGS] = {};
		uint32_t storage_mask = 0;
	};

	struct FenceInfo {
		DkFence fence = {};
		bool signaled = false;
	};

	RenderingContextDriverDeko3D *context_driver = nullptr;
	DkDevice device = nullptr;
	DkQueue queue = nullptr;

	PagedAllocator<BufferInfo, true> buffers_allocator;
	PagedAllocator<TextureInfo, true> textures_allocator;
	PagedAllocator<SamplerInfo, true> samplers_allocator;
	PagedAllocator<VertexFormatInfo, true> vertex_formats_allocator;
	PagedAllocator<ShaderInfo, true> shaders_allocator;
	PagedAllocator<RenderPassInfo, true> render_passes_allocator;
	PagedAllocator<FramebufferInfo, true> framebuffers_allocator;
	PagedAllocator<PipelineInfo, true> pipelines_allocator;
	PagedAllocator<UniformSetInfo, true> uniform_sets_allocator;
	PagedAllocator<CommandPoolInfo, true> command_pools_allocator;
	PagedAllocator<CommandBufferInfo, true> command_buffers_allocator;
	PagedAllocator<SwapChainInfo, true> swap_chains_allocator;
	PagedAllocator<FenceInfo, true> fences_allocator;

	uint32_t frame_count = 1;
	uint64_t frames_drawn = 0;

	// A GPU fault puts the queue in a permanent error state; every later flush throws.
	bool queue_in_error_state = false;
	void _check_queue_error();
	uint64_t submit_count = 0;
	uint32_t present_count = 0;
	uint32_t segment_count = 0;

	Capabilities capabilities;
	MultiviewCapabilities multiview_capabilities;
	FragmentShadingRateCapabilities fragment_shading_rate_capabilities;
	FragmentDensityMapCapabilities fragment_density_map_capabilities;
	RenderingShaderContainerFormatDeko3D shader_container_format;
	String pipeline_cache_uuid = "deko3d";

	_FORCE_INLINE_ BufferInfo *buffer_get(BufferID p_buffer) { return (BufferInfo *)p_buffer.id; }
	_FORCE_INLINE_ TextureInfo *texture_get(TextureID p_texture) { return (TextureInfo *)p_texture.id; }
	_FORCE_INLINE_ SamplerInfo *sampler_get(SamplerID p_sampler) { return (SamplerInfo *)p_sampler.id; }
	_FORCE_INLINE_ CommandBufferInfo *cmd_buf_get(CommandBufferID p_cmd_buffer) { return (CommandBufferInfo *)p_cmd_buffer.id; }

	// Allocates a memblock whose contents are visible to both CPU and GPU.
	DkMemBlock _mem_block_create(uint32_t p_size, uint32_t p_flags);
	void _mem_block_destroy(DkMemBlock p_block);
	// Every live memblock and the most recently destroyed ones, so that a GPU page fault can be traced to
	// the allocation it hit (see `_report_gpu_fault`).
	struct MemBlockRecord {
		uint64_t gpu_address = 0;
		uint32_t size = 0;
		uint32_t flags = 0;
		uintptr_t caller = 0;
		uint64_t created_submit = 0;
		uint64_t destroyed_submit = 0;
	};
	HashMap<DkMemBlock, MemBlockRecord> live_mem_blocks;
	static constexpr uint32_t DESTROYED_MEM_BLOCK_HISTORY = 1024;
	LocalVector<MemBlockRecord> destroyed_mem_blocks;
	uint32_t destroyed_mem_block_next = 0;
	// Images live at their own GPU addresses: deko3d maps an image memblock several times (pitch, generic, and a
	// per-image memory kind such as depth), and textures use the latter two, which the memblock records above do not
	// show. Root textures are recorded here as well, live and recently freed.
	struct ImageRecord {
		uint64_t gpu_address = 0;
		uint64_t size = 0;
		uint64_t block_address = 0; // The memblock's pitch address, as in `MemBlockRecord`.
		uint32_t width = 0;
		uint32_t height = 0;
		uint32_t depth = 0;
		uint32_t layers = 0;
		uint32_t mipmaps = 0;
		uint32_t format = 0;
		uint32_t image_type = 0;
		uint64_t created_submit = 0;
		uint64_t destroyed_submit = 0;
	};
	HashMap<const void *, ImageRecord> live_images;
	LocalVector<ImageRecord> destroyed_images;
	uint32_t destroyed_image_next = 0;
	void _report_gpu_fault();
	// The CPU mapping of a GPU address inside a live memblock (null if none or not CPU-visible), for dumping contents.
	const uint8_t *_cpu_pointer_for_gpu(uint64_t p_address) const;
	// GPU breadcrumbs (`--switch-gpu-breadcrumbs`): timestamps reported at the start and end of each render pass and
	// after each draw into CPU-visible memory, so a fault can be traced to the draw that started and never finished.
	bool gpu_breadcrumbs = false;
	bool gpu_breadcrumbs_lite = false;
	// `--switch-gpu-breadcrumbs=lite`: markers without the fragment barriers around draws and passes, so the GPU
	// overlaps work as in a normal run. Hazards that exact breadcrumbs hide show up, with a start-only trail.
	// Experiment switches for bisecting GPU faults: `--switch-gpu-serialize` puts a full barrier (all caches invalidated)
	// before every draw and dispatch; `--switch-debug-skip-shader=A,B` drops the draws and dispatches of shaders whose
	// name contains one of the strings.
	bool gpu_serialize = false; // Either of the two below (`--switch-gpu-serialize[=draw|compute]`).
	bool gpu_serialize_draws = false;
	bool gpu_serialize_dispatches = false;
	// `--switch-gpu-serialize-shader=A,B`: only draws and dispatches of shaders whose name contains A or B wait.
	Vector<String> gpu_serialize_shaders;
	// `--switch-gpu-serialize-size=MIN-MAX`: only draws in passes whose framebuffer width is in the range wait.
	// `--switch-gpu-serialize-draw=A-B`: only the draws with this per-pass index (counting from 0) wait.
	uint32_t gpu_serialize_first_draw = 0;
	uint32_t gpu_serialize_last_draw = UINT32_MAX;
	uint32_t gpu_serialize_min_width = 0;
	uint32_t gpu_serialize_max_width = UINT32_MAX;
	// `--switch-trace-draws`: one log line per draw and dispatch: pass, index in the pass, shader, pipeline, target.
	bool trace_draws = false;
	uint32_t trace_draw_pass = 0;
	bool gpu_serialize_pass_begin = false; // `--switch-gpu-serialize=pass`: a full barrier at the start of every render pass.
	bool gpu_serialize_after_dispatch = false; // `--switch-gpu-serialize=after-compute`: a full barrier after each dispatch.
	void _debug_after_dispatch(CommandBufferInfo *p_cmd);
	void _order_draw(CommandBufferInfo *p_cmd);
	void _note_pass_shader(CommandBufferInfo *p_cmd);
	bool order_draws = true; // `--switch-no-draw-barrier` turns it off, for A/B runs.
	// What the serializing barrier does (`--switch-gpu-serialize=draw:BLDIS`): B a full barrier, then the L2, descriptor,
	// image and shader cache invalidations. Default: all of them.
	bool gpu_serialize_barrier = true;
	DkBarrier gpu_serialize_barrier_mode = DkBarrier_Full; // `F` fragments or `P` primitives instead of `B`.
	uint32_t gpu_serialize_invalidate = DkInvalidateFlags_L2Cache | DkInvalidateFlags_Descriptors | DkInvalidateFlags_Image | DkInvalidateFlags_Shader;
	bool debug_compute_texture_override = false; // `--switch-debug-compute-texture-override`, see `_bind_descriptor_arrays`.
	Vector<String> debug_skip_shaders;
	// `--switch-debug-bind-only=A,B`: matching draws and dispatches bind everything, then skip only the launch.
	Vector<String> debug_bind_only_shaders;
	bool _debug_bind_only(CommandBufferInfo *p_cmd);
	bool _debug_skip_draw(CommandBufferInfo *p_cmd);
	void _trace_draw_geometry(CommandBufferInfo *p_cmd, bool p_indexed, uint32_t p_count, uint32_t p_instances, uint32_t p_first, int32_t p_vertex_offset, uint32_t p_first_instance);
	static constexpr uint32_t CRUMB_SLOTS = 8192;
	DkMemBlock crumb_memblock = nullptr;
	uint32_t crumb_next = 0;
	struct CrumbSubmission {
		uint64_t submit = UINT64_MAX;
		LocalVector<CommandBufferInfo::Crumb> crumbs;
		uint32_t end_slot = UINT32_MAX;
		uint64_t descriptor_table_gpu = 0; // The recording's texture-header arena.
		uint64_t descriptor_table_size = 0;
	};
	void _crumb_capture_bound_textures(LocalVector<CommandBufferInfo::Crumb::Draw::Texture> &r_textures, const CommandBufferInfo *p_cmd);
	static void _crumb_capture_buffers(LocalVector<CommandBufferInfo::Crumb::Draw::Buffer> &r_buffers, const CommandBufferInfo *p_cmd);
	CrumbSubmission crumb_history[4];
	uint32_t _crumb_slot(CommandBufferInfo *p_cmd);
	void _crumb_report(CommandBufferInfo *p_cmd, uint32_t p_slot);
	void _report_crumbs();
	bool _crumb_op_begin(CommandBufferInfo *p_cmd, const char *p_op, uint32_t p_x = 0, uint32_t p_y = 0, uint32_t p_z = 0);
	void _crumb_op_end(CommandBufferInfo *p_cmd);
	// Brackets one command outside a render pass with breadcrumbs.
	struct OpCrumb {
		RenderingDeviceDriverDeko3D *driver = nullptr;
		CommandBufferInfo *cmd = nullptr;
		bool active = false;
		OpCrumb(RenderingDeviceDriverDeko3D *p_driver, CommandBufferInfo *p_cmd, const char *p_op) :
				driver(p_driver), cmd(p_cmd) { active = p_cmd != nullptr && p_driver->_crumb_op_begin(p_cmd, p_op); }
		~OpCrumb() {
			if (active) {
				driver->_crumb_op_end(cmd);
			}
		}
		// Records what the command touched; callers check `active` first so the string is only built when needed.
		void set_detail(const String &p_detail) {
			if (active) {
				cmd->crumbs[cmd->crumbs.size() - 1].detail = p_detail;
			}
		}
	};
	static String _texture_crumb_detail(const struct TextureInfo *p_texture);
	static void _print_crumb_texture(const char *p_what, const CommandBufferInfo::Crumb::Draw::Texture &p_texture);
	static void _crumb_capture_texture(LocalVector<CommandBufferInfo::Crumb::Draw::Texture> &r_textures, const TextureInfo *p_texture, uint32_t p_slot, bool p_storage);
	void _crumb_draw(CommandBufferInfo *p_cmd, bool p_indexed, uint32_t p_count, uint32_t p_instances, uint32_t p_first, int32_t p_vertex_offset, uint32_t p_first_instance);
	static void _texture_apply_view(TextureInfo *p_texture, const TextureView &p_view);
	void _flush_upload_barrier(CommandBufferInfo *p_cmd);
	uint64_t _buffer_allocation_size(const BufferInfo *p_buffer) const;
	static uint32_t _block_rows(DataFormat p_format, uint32_t p_height);
	static uint64_t _copy_buffer_extent(const DkCopyBuf &p_copy, DataFormat p_format, uint32_t p_bytes_per_pixel, uint32_t p_width, uint32_t p_height, uint32_t p_depth);
	// A memblock cannot be destroyed while queued commands may still read it, so destruction waits
	// until the queue has moved on: freeing a staging buffer right after recording a copy from it
	// otherwise hands the GPU unmapped memory, which it reports as a queue-wide timeout.
	struct DeferredFree {
		DkMemBlock block = nullptr;
		uint64_t submit = 0;
	};
	LocalVector<DeferredFree> deferred_frees;
	// One fence per submission, so memory is released once the submission that could still use it has
	// completed, without stalling the CPU on the whole queue.
	static constexpr uint32_t SUBMIT_FENCE_COUNT = 64;
	struct SubmitFence {
		uint64_t submit = UINT64_MAX;
		DkFence fence = {};
	};
	SubmitFence submit_fences[SUBMIT_FENCE_COUNT];
	uint64_t completed_submits = 0; // Every submission below this index has completed.
	void _poll_completed_submits();
	// Frame timing, reported periodically: how long the CPU waited on the GPU.
	// `--switch-gpu-timing`: GPU timestamps around every command buffer and render pass, reported every 120 frames.
	bool gpu_timing = false;
	uint64_t timing_frame_start_usec = 0;
	uint64_t timing_gpu_wait_usec = 0;
	uint64_t timing_acquire_usec = 0;
	uint32_t timing_frames = 0;
	// GPU timestamps written at the start and end of every command buffer, read once their submission has
	// completed: the sum is the time the GPU spent executing work.
	static constexpr uint32_t TIMESTAMP_SLOTS = 4096;
	DkMemBlock timestamp_memblock = nullptr;
	uint32_t timestamp_next = 0;
	struct TimestampSpan {
		uint64_t submit = 0;
		uint32_t start = 0;
		uint32_t end = 0;
		int32_t pass = -1; // Ordinal of the render pass within its frame, or -1 for a whole command buffer.
	};
	LocalVector<TimestampSpan> timestamp_pending;
	uint64_t timing_gpu_busy_ns = 0;
	// Per render pass, by its ordinal in the frame: GPU time and a description of the target.
	static constexpr uint32_t TIMED_PASSES = 192;
	uint32_t timing_pass_report_count = 8; // `--switch-gpu-timing-passes=N`: how many passes to list (0: all, in frame order).
	uint32_t timing_pass_max = 0; // Highest pass index seen since the last report.
	uint64_t timing_pass_ns[TIMED_PASSES] = {};
	String timing_pass_label[TIMED_PASSES];
	uint32_t timing_pass_ordinal = 0;
	uint32_t _timestamp_write(DkCmdBuf p_cmd_buf);
	void _collect_timestamps();
	// Command buffer used only by `--switch-present-magenta`: it clears the swapchain image without
	// going through the engine's render passes, so presentation can be tested on its own.
	// Fence of the last submission, waited on before the next image is acquired: with only two swapchain
	// images, running ahead of the GPU jams the pool and dequeue starts failing.
	DkFence last_submit_fence = {};
	bool has_submit_fence = false;
	// Sampler given to a texture whose own sampler did not resolve; Godot's canvas sets include comparison
	// samplers, and sampling a colour texture with one returns zero everywhere.
	DkSampler default_sampler = {};
	bool default_sampler_ready = false;
	void _defer_mem_block_free(DkMemBlock p_block);
	void _set_viewport_scissor(CommandBufferInfo *p_cmd, const Rect2i &p_rect, uint32_t p_width, uint32_t p_height);
	void _release_deferred_frees();
	void _bind_descriptor_arrays(CommandBufferInfo *p_cmd, UniformSetInfo *p_set);
	void _bind_draw_descriptors(CommandBufferInfo *p_cmd);
	uint32_t _flat_slot(const ShaderInfo *p_shader, uint32_t p_set, uint32_t p_binding);

	void _texture_free(TextureInfo *p_texture);
	DkImageView *_attachment_view(FramebufferInfo *p_framebuffer, uint32_t p_attachment);
	void _bind_subpass_targets(CommandBufferInfo *p_cmd);
	void _resolve_subpass(CommandBufferInfo *p_cmd);
	DkMemBlock _spec_constants_create(VectorView<PipelineSpecializationConstant> p_constants);
	void _bind_spec_constants(CommandBufferInfo *p_cmd, PipelineInfo *p_pipeline, bool p_compute);
	static void _cmd_buf_add_memory(void *p_userdata, DkCmdBuf p_cmd_buf, size_t p_min_size);

public:
	RenderingDeviceDriverDeko3D(RenderingContextDriverDeko3D *p_context_driver);
	virtual ~RenderingDeviceDriverDeko3D() override;

	virtual Error initialize(uint32_t p_device_index, uint32_t p_frame_count) override;

	/**** MEMORY ****/
	virtual BufferID buffer_create(uint64_t p_size, BitField<BufferUsageBits> p_usage, MemoryAllocationType p_allocation_type, uint64_t p_frames_drawn) override;
	virtual bool buffer_set_texel_format(BufferID p_buffer, DataFormat p_format) override;
	virtual void buffer_free(BufferID p_buffer) override;
	virtual uint64_t buffer_get_allocation_size(BufferID p_buffer) override;
	virtual uint8_t *buffer_map(BufferID p_buffer) override;
	virtual void buffer_unmap(BufferID p_buffer) override;
	virtual uint8_t *buffer_persistent_map_advance(BufferID p_buffer, uint64_t p_frames_drawn) override;
	virtual uint64_t buffer_get_dynamic_offsets(Span<BufferID> p_buffers) override;
	virtual void buffer_flush(BufferID p_buffer) override;
	virtual uint64_t buffer_get_device_address(BufferID p_buffer) override;

	/**** TEXTURE ****/
	virtual TextureID texture_create(const TextureFormat &p_format, const TextureView &p_view) override;
	virtual TextureSamples texture_get_nearest_supported_samples(const TextureFormat &p_format) override;
	virtual TextureID texture_create_from_extension(uint64_t p_native_texture, TextureType p_type, DataFormat p_format, uint32_t p_array_layers, bool p_depth_stencil, uint32_t p_mipmaps) override;
	virtual TextureID texture_create_shared(TextureID p_original_texture, const TextureView &p_view) override;
	virtual TextureID texture_create_shared_from_slice(TextureID p_original_texture, const TextureView &p_view, TextureSliceType p_slice_type, uint32_t p_layer, uint32_t p_layers, uint32_t p_mipmap, uint32_t p_mipmaps) override;
	virtual void texture_free(TextureID p_texture) override;
	virtual uint64_t texture_get_allocation_size(TextureID p_texture) override;
	virtual void texture_get_copyable_layout(TextureID p_texture, const TextureSubresource &p_subresource, TextureCopyableLayout *r_layout) override;
	virtual Vector<uint8_t> texture_get_data(TextureID p_texture, uint32_t p_layer) override;
	virtual BitField<TextureUsageBits> texture_get_usages_supported_by_format(DataFormat p_format, bool p_cpu_readable) override;
	virtual bool texture_can_make_shared_with_format(TextureID p_texture, DataFormat p_format, bool &r_raw_reinterpretation) override;

	/**** SAMPLER ****/
	virtual SamplerID sampler_create(const SamplerState &p_state) override;
	virtual void sampler_free(SamplerID p_sampler) override;
	virtual bool sampler_is_format_supported_for_filter(DataFormat p_format, SamplerFilter p_filter) override;

	/**** VERTEX ARRAY ****/
	virtual VertexFormatID vertex_format_create(Span<VertexAttribute> p_vertex_attribs, const VertexAttributeBindingsMap &p_vertex_bindings) override;
	virtual void vertex_format_free(VertexFormatID p_vertex_format) override;

	/**** BARRIERS ****/
	virtual void command_pipeline_barrier(
			CommandBufferID p_cmd_buffer,
			BitField<PipelineStageBits> p_src_stages,
			BitField<PipelineStageBits> p_dst_stages,
			VectorView<MemoryAccessBarrier> p_memory_barriers,
			VectorView<BufferBarrier> p_buffer_barriers,
			VectorView<TextureBarrier> p_texture_barriers,
			VectorView<AccelerationStructureBarrier> p_acceleration_structure_barriers) override;

	/**** FENCES ****/
	virtual FenceID fence_create() override;
	virtual Error fence_wait(FenceID p_fence) override;
	virtual void fence_free(FenceID p_fence) override;

	/**** SEMAPHORES ****/
	virtual SemaphoreID semaphore_create() override;
	virtual void semaphore_free(SemaphoreID p_semaphore) override;

	/**** QUEUE ****/
	virtual CommandQueueFamilyID command_queue_family_get(BitField<CommandQueueFamilyBits> p_cmd_queue_family_bits, RenderingContextDriver::SurfaceID p_surface = 0) override;
	virtual CommandQueueID command_queue_create(CommandQueueFamilyID p_cmd_queue_family, bool p_identify_as_main_queue = false) override;
	virtual Error command_queue_execute_and_present(CommandQueueID p_cmd_queue, VectorView<SemaphoreID> p_wait_semaphores, VectorView<CommandBufferID> p_cmd_buffers, VectorView<SemaphoreID> p_cmd_semaphores, FenceID p_cmd_fence, VectorView<SwapChainID> p_swap_chains) override;
	virtual void command_queue_free(CommandQueueID p_cmd_queue) override;

	/**** POOL ****/
	virtual CommandPoolID command_pool_create(CommandQueueFamilyID p_cmd_queue_family, CommandBufferType p_cmd_buffer_type) override;
	virtual bool command_pool_reset(CommandPoolID p_cmd_pool) override;
	virtual void command_pool_free(CommandPoolID p_cmd_pool) override;

	/**** BUFFER ****/
	virtual CommandBufferID command_buffer_create(CommandPoolID p_cmd_pool) override;
	virtual bool command_buffer_begin(CommandBufferID p_cmd_buffer) override;
	virtual bool command_buffer_begin_secondary(CommandBufferID p_cmd_buffer, RenderPassID p_render_pass, uint32_t p_subpass, FramebufferID p_framebuffer) override;
	virtual void command_buffer_end(CommandBufferID p_cmd_buffer) override;
	virtual void command_buffer_execute_secondary(CommandBufferID p_cmd_buffer, VectorView<CommandBufferID> p_secondary_cmd_buffers) override;

	/**** SWAP CHAIN ****/
	virtual SwapChainID swap_chain_create(RenderingContextDriver::SurfaceID p_surface) override;
	virtual Error swap_chain_resize(CommandQueueID p_cmd_queue, SwapChainID p_swap_chain, uint32_t p_desired_framebuffer_count) override;
	virtual FramebufferID swap_chain_acquire_framebuffer(CommandQueueID p_cmd_queue, SwapChainID p_swap_chain, bool &r_resize_required) override;
	virtual RenderPassID swap_chain_get_render_pass(SwapChainID p_swap_chain) override;
	virtual DataFormat swap_chain_get_format(SwapChainID p_swap_chain) override;
	virtual ColorSpace swap_chain_get_color_space(SwapChainID p_swap_chain) override;
	virtual bool swap_chain_get_hdr_output_supported(SwapChainID p_swap_chain) override;
	virtual void swap_chain_set_max_fps(SwapChainID p_swap_chain, int p_max_fps) override {}
	virtual void swap_chain_free(SwapChainID p_swap_chain) override;

	/**** FRAMEBUFFER ****/
	virtual FramebufferID framebuffer_create(RenderPassID p_render_pass, VectorView<TextureID> p_attachments, uint32_t p_width, uint32_t p_height) override;
	virtual void framebuffer_free(FramebufferID p_framebuffer) override;

	/**** SHADER ****/
	virtual ShaderID shader_create_from_container(const Ref<RenderingShaderContainer> &p_shader_container, const Vector<ImmutableSampler> &p_immutable_samplers) override;
	virtual void shader_free(ShaderID p_shader) override;
	virtual void shader_destroy_modules(ShaderID p_shader) override;

	/**** UNIFORM SET ****/
	virtual UniformSetID uniform_set_create(VectorView<BoundUniform> p_uniforms, ShaderID p_shader, uint32_t p_set_index, int p_linear_pool_index) override;
	virtual void uniform_set_free(UniformSetID p_uniform_set) override;
	virtual uint32_t uniform_sets_get_dynamic_offsets(VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count) const override;
	virtual void command_uniform_set_prepare_for_use(CommandBufferID p_cmd_buffer, UniformSetID p_uniform_set, ShaderID p_shader, uint32_t p_set_index) override {}

	/**** TRANSFER ****/
	virtual void command_clear_buffer(CommandBufferID p_cmd_buffer, BufferID p_buffer, uint64_t p_offset, uint64_t p_size) override;
	virtual void command_copy_buffer(CommandBufferID p_cmd_buffer, BufferID p_src_buffer, BufferID p_dst_buffer, VectorView<BufferCopyRegion> p_regions) override;
	virtual void command_copy_texture(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, VectorView<TextureCopyRegion> p_regions) override;
	virtual void command_resolve_texture(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, uint32_t p_src_layer, uint32_t p_src_mipmap, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, uint32_t p_dst_layer, uint32_t p_dst_mipmap) override;
	virtual void command_clear_color_texture(CommandBufferID p_cmd_buffer, TextureID p_texture, TextureLayout p_texture_layout, const Color &p_color, const TextureSubresourceRange &p_subresources) override;
	virtual void command_clear_depth_stencil_texture(CommandBufferID p_cmd_buffer, TextureID p_texture, TextureLayout p_texture_layout, float p_depth, uint8_t p_stencil, const TextureSubresourceRange &p_subresources) override;
	virtual void command_copy_buffer_to_texture(CommandBufferID p_cmd_buffer, BufferID p_src_buffer, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, VectorView<BufferTextureCopyRegion> p_regions) override;
	virtual void command_copy_texture_to_buffer(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, BufferID p_dst_buffer, VectorView<BufferTextureCopyRegion> p_regions) override;

	/**** PIPELINE ****/
	virtual void pipeline_free(PipelineID p_pipeline) override;
	virtual void command_bind_push_constants(CommandBufferID p_cmd_buffer, ShaderID p_shader, uint32_t p_first_index, VectorView<uint32_t> p_data) override;

	/**** CACHE ****/
	virtual bool pipeline_cache_create(const Vector<uint8_t> &p_data) override { return false; }
	virtual void pipeline_cache_free() override {}
	virtual size_t pipeline_cache_query_size() override { return 0; }
	virtual Vector<uint8_t> pipeline_cache_serialize() override { return Vector<uint8_t>(); }

	/**** RENDERING ****/
	virtual RenderPassID render_pass_create(VectorView<Attachment> p_attachments, VectorView<Subpass> p_subpasses, VectorView<SubpassDependency> p_subpass_dependencies, uint32_t p_view_count, AttachmentReference p_fragment_density_map_attachment) override;
	virtual void render_pass_free(RenderPassID p_render_pass) override;
	virtual void command_begin_render_pass(CommandBufferID p_cmd_buffer, RenderPassID p_render_pass, FramebufferID p_framebuffer, CommandBufferType p_cmd_buffer_type, const Rect2i &p_rect, VectorView<RenderPassClearValue> p_clear_values) override;
	virtual void command_end_render_pass(CommandBufferID p_cmd_buffer) override;
	virtual void command_next_render_subpass(CommandBufferID p_cmd_buffer, CommandBufferType p_cmd_buffer_type) override;
	virtual void command_render_set_viewport(CommandBufferID p_cmd_buffer, VectorView<Rect2i> p_viewports) override;
	virtual void command_render_set_scissor(CommandBufferID p_cmd_buffer, VectorView<Rect2i> p_scissors) override;
	virtual void command_render_clear_attachments(CommandBufferID p_cmd_buffer, VectorView<AttachmentClear> p_attachment_clears, VectorView<Rect2i> p_rects) override;
	virtual void command_bind_render_pipeline(CommandBufferID p_cmd_buffer, PipelineID p_pipeline) override;
	virtual void command_bind_render_uniform_sets(CommandBufferID p_cmd_buffer, VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) override;
	virtual void command_render_draw(CommandBufferID p_cmd_buffer, uint32_t p_vertex_count, uint32_t p_instance_count, uint32_t p_base_vertex, uint32_t p_first_instance) override;
	virtual void command_render_draw_indexed(CommandBufferID p_cmd_buffer, uint32_t p_index_count, uint32_t p_instance_count, uint32_t p_first_index, int32_t p_vertex_offset, uint32_t p_first_instance) override;
	virtual void command_render_draw_indexed_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) override;
	virtual void command_render_draw_indexed_indirect_count(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) override;
	virtual void command_render_draw_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) override;
	virtual void command_render_draw_indirect_count(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) override;
	virtual void command_render_bind_vertex_buffers(CommandBufferID p_cmd_buffer, uint32_t p_binding_count, const BufferID *p_buffers, const uint64_t *p_offsets, uint64_t p_dynamic_offsets) override;
	virtual void command_render_bind_index_buffer(CommandBufferID p_cmd_buffer, BufferID p_buffer, IndexBufferFormat p_format, uint64_t p_offset) override;
	virtual void command_render_set_blend_constants(CommandBufferID p_cmd_buffer, const Color &p_constants) override;
	virtual void command_render_set_line_width(CommandBufferID p_cmd_buffer, float p_width) override;

	/**** PIPELINE ****/
	virtual PipelineID render_pipeline_create(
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
			VectorView<PipelineSpecializationConstant> p_specialization_constants) override;

	/**** COMPUTE ****/
	virtual void command_bind_compute_pipeline(CommandBufferID p_cmd_buffer, PipelineID p_pipeline) override;
	virtual void command_bind_compute_uniform_sets(CommandBufferID p_cmd_buffer, VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) override;
	virtual void command_compute_dispatch(CommandBufferID p_cmd_buffer, uint32_t p_x_groups, uint32_t p_y_groups, uint32_t p_z_groups) override;
	virtual void command_compute_dispatch_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset) override;
	virtual PipelineID compute_pipeline_create(ShaderID p_shader, VectorView<PipelineSpecializationConstant> p_specialization_constants) override;

	/**** ACCELERATION STRUCTURE (unsupported) ****/
	virtual AccelerationStructureID blas_create(VectorView<AccelerationStructureGeometry> p_geometries, BitField<AccelerationStructureFlagBits> p_flags) override { return AccelerationStructureID(); }
	virtual AccelerationStructureID tlas_create(uint32_t p_max_instance_count, BitField<AccelerationStructureFlagBits> p_flags) override { return AccelerationStructureID(); }
	virtual void acceleration_structure_instance_write(uint8_t *r_driver_instance, const AccelerationStructureInstance &p_instance) override {}
	virtual void acceleration_structure_free(AccelerationStructureID p_acceleration_structure) override {}
	virtual uint32_t acceleration_structure_get_scratch_size_bytes(AccelerationStructureID p_acceleration_structure) override { return 0; }

	/**** RAYTRACING (unsupported) ****/
	virtual RaytracingPipelineID raytracing_pipeline_create(VectorView<PipelineShader> p_shaders, VectorView<uint32_t> p_raygen_shader_indices, VectorView<uint32_t> p_miss_shader_indices, VectorView<HitGroup> p_hit_groups, uint32_t p_max_trace_recursion_depth, ShaderID p_layout_defining_shader) override { return RaytracingPipelineID(); }
	virtual void raytracing_pipeline_free(RaytracingPipelineID p_pipeline) override {}
	virtual bool raytracing_pipeline_get_shader_group_handles(RaytracingPipelineID p_pipeline, uint32_t p_group_index_offset, VectorView<uint32_t> p_group_indices, uint8_t *r_data, uint32_t p_data_stride_bytes) override { return false; }
	virtual void command_build_blas(CommandBufferID p_cmd_buffer, AccelerationStructureID p_acceleration_structure, BufferID p_scratch_buffer) override {}
	virtual void command_build_tlas(CommandBufferID p_cmd_buffer, AccelerationStructureID p_acceleration_structure, BufferID p_scratch_buffer, BufferID p_instance_buffer, uint32_t p_instance_offset, uint32_t p_instance_count) override {}
	virtual void command_bind_raytracing_pipeline(CommandBufferID p_cmd_buffer, RaytracingPipelineID p_pipeline) override {}
	virtual void command_bind_raytracing_uniform_set(CommandBufferID p_cmd_buffer, UniformSetID p_uniform_set, ShaderID p_shader, uint32_t p_set_index) override {}
	virtual void command_trace_rays(CommandBufferID p_cmd_buffer, const ShaderBindingTable &p_raygen_sbt, const ShaderBindingTable &p_miss_sbt, const ShaderBindingTable &p_hit_sbt, uint32_t p_width, uint32_t p_height, uint32_t p_depth) override {}

	/**** TIMESTAMP ****/
	virtual QueryPoolID timestamp_query_pool_create(uint32_t p_query_count) override { return QueryPoolID(); }
	virtual void timestamp_query_pool_free(QueryPoolID p_pool_id) override {}
	virtual void timestamp_query_pool_get_results(QueryPoolID p_pool_id, uint32_t p_query_count, uint64_t *r_results) override;
	virtual uint64_t timestamp_query_result_to_time(uint64_t p_result) override { return dkTimestampToNs(p_result); }
	virtual void command_timestamp_query_pool_reset(CommandBufferID p_cmd_buffer, QueryPoolID p_pool_id, uint32_t p_query_count) override {}
	virtual void command_timestamp_write(CommandBufferID p_cmd_buffer, QueryPoolID p_pool_id, uint32_t p_index) override {}

	/**** MISC ****/
	virtual void command_begin_label(CommandBufferID p_cmd_buffer, const char *p_label_name, const Color &p_color) override {}
	virtual void command_end_label(CommandBufferID p_cmd_buffer) override {}
	virtual void command_insert_breadcrumb(CommandBufferID p_cmd_buffer, uint32_t p_data) override {}
	virtual void begin_segment(uint32_t p_frame_index, uint32_t p_frames_drawn) override;
	virtual void end_segment() override;
	virtual void set_object_name(ObjectType p_type, ID p_driver_id, const String &p_name) override {}
	virtual uint64_t get_resource_native_handle(DriverResource p_type, ID p_driver_id) override;
	virtual uint64_t get_total_memory_used() override;
	virtual uint64_t get_lazily_memory_used() override { return 0; }
	virtual uint64_t limit_get(Limit p_limit) override;
	virtual uint64_t api_trait_get(ApiTrait p_trait) override;
	virtual bool has_feature(Features p_feature) override;
	virtual const MultiviewCapabilities &get_multiview_capabilities() override { return multiview_capabilities; }
	virtual const FragmentShadingRateCapabilities &get_fragment_shading_rate_capabilities() override { return fragment_shading_rate_capabilities; }
	virtual const FragmentDensityMapCapabilities &get_fragment_density_map_capabilities() override { return fragment_density_map_capabilities; }
	virtual String get_api_name() const override { return "Deko3D"; }
	virtual String get_api_version() const override { return "deko3d"; }
	virtual String get_pipeline_cache_uuid() const override { return pipeline_cache_uuid; }
	virtual const Capabilities &get_capabilities() const override { return capabilities; }
	virtual const RenderingShaderContainerFormat &get_shader_container_format() const override { return shader_container_format; }
};
