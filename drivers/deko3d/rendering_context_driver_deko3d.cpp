/**************************************************************************/
/*  rendering_context_driver_deko3d.cpp                                   */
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

#include "rendering_context_driver_deko3d.h"

#include "core/os/os.h"

#include <cstdlib>
#include <cstring>

#include "rendering_device_driver_deko3d.h"

RenderingContextDriverDeko3D::RenderingContextDriverDeko3D() {
	device_info.name = "NVIDIA Tegra X1 (T214)";
	device_info.vendor = Vendor::VENDOR_NVIDIA;
	device_info.type = DEVICE_TYPE_INTEGRATED_GPU;
}

RenderingContextDriverDeko3D::~RenderingContextDriverDeko3D() {
	for (Surface *surface : surfaces) {
		memdelete(surface);
	}
	surfaces.clear();

	if (queue) {
		// A faulted queue throws on every call, including this one.
		if (!dkQueueIsInErrorState(queue)) {
			dkQueueWaitIdle(queue);
		}
		dkQueueDestroy(queue);
		queue = nullptr;
	}
	if (device) {
		dkDeviceDestroy(device);
		device = nullptr;
	}
}

uint64_t RenderingContextDriverDeko3D::gpu_fault_address = 0;

static void _deko3d_debug_callback(void *p_userdata, const char *p_context, DkResult p_result, const char *p_message) {
	// deko3d reports API misuse here (and aborts afterwards in the debug build), so this is the only
	// place the reason for a driver-side failure becomes visible.
	if (p_message != nullptr) {
		const char *address = strstr(p_message, "Address: 0x");
		if (address != nullptr) {
			RenderingContextDriverDeko3D::gpu_fault_address = strtoull(address + 11, nullptr, 16);
		}
	}
	ERR_PRINT(vformat("Switch: deko3d error in %s (0x%x): %s",
			p_context ? p_context : "?", (uint32_t)p_result, p_message ? p_message : ""));
}

Error RenderingContextDriverDeko3D::initialize() {
	DkDeviceMaker device_maker;
	dkDeviceMakerDefaults(&device_maker);
	device_maker.cbDebug = _deko3d_debug_callback;
	// Depth range [0,1] matches Vulkan's clip space; OriginUpperLeft matches Godot's screen space.
	device_maker.flags = DkDeviceFlags_DepthZeroToOne | DkDeviceFlags_OriginUpperLeft;
	device = dkDeviceCreate(&device_maker);
	if (device == nullptr) {
		ERR_FAIL_V_MSG(ERR_CANT_CREATE, "Switch: failed to create the deko3d device.");
	}

	DkQueueMaker queue_maker;
	dkQueueMakerDefaults(&queue_maker, device);
	queue_maker.flags = DkQueueFlags_Graphics | DkQueueFlags_Compute | DkQueueFlags_MediumPrio;
	// deko3d defaults to 1 KB of scratch per warp; a shader that needs more than the queue provides hangs
	// the GPU with a timeout instead of failing, so the whole 64 KB the hardware allows is reserved.
	queue_maker.perWarpScratchMemorySize = 64 * 1024;
	// Experiment switch: `--switch-scratch-per-warp=N` (bytes, or with a `k` suffix) changes it, e.g. to see whether a
	// fault address moves with the scratch layout.
	for (const String &arg : OS::get_singleton()->get_cmdline_args()) {
		if (arg.begins_with("--switch-scratch-per-warp=")) {
			String value = arg.trim_prefix("--switch-scratch-per-warp=").to_lower();
			const int multiplier = value.ends_with("k") ? 1024 : 1;
			value = value.trim_suffix("k");
			const int bytes = value.to_int() * multiplier;
			if (bytes >= 512 && bytes <= 64 * 1024 && (bytes % 512) == 0) {
				queue_maker.perWarpScratchMemorySize = (uint32_t)bytes;
			} else {
				ERR_PRINT("Switch: --switch-scratch-per-warp wants 512..65536 bytes in steps of 512.");
			}
		}
	}
	print_line(vformat("Switch: deko3d queue with %d bytes of scratch per warp.", queue_maker.perWarpScratchMemorySize));
	queue = dkQueueCreate(&queue_maker);
	if (queue == nullptr) {
		ERR_FAIL_V_MSG(ERR_CANT_CREATE, "Switch: failed to create the deko3d queue.");
	}

	return OK;
}

const RenderingContextDriver::Device &RenderingContextDriverDeko3D::device_get(uint32_t p_device_index) const {
	ERR_FAIL_COND_V_MSG(p_device_index != 0, device_info, "Switch: there is a single deko3d device.");
	return device_info;
}

uint32_t RenderingContextDriverDeko3D::device_get_count() const {
	return device != nullptr ? 1 : 0;
}

bool RenderingContextDriverDeko3D::device_supports_present(uint32_t p_device_index, SurfaceID p_surface) const {
	return p_device_index == 0 && p_surface != 0;
}

RenderingDeviceDriver *RenderingContextDriverDeko3D::driver_create() {
	return memnew(RenderingDeviceDriverDeko3D(this));
}

void RenderingContextDriverDeko3D::driver_free(RenderingDeviceDriver *p_driver) {
	memdelete(p_driver);
}

RenderingContextDriver::SurfaceID RenderingContextDriverDeko3D::surface_create(const void *p_platform_data) {
	ERR_FAIL_NULL_V(p_platform_data, 0);

	const Deko3DSurfaceData *data = (const Deko3DSurfaceData *)p_platform_data;
	ERR_FAIL_NULL_V_MSG(data->window, 0, "Switch: the surface has no native window.");

	Surface *surface = memnew(Surface);
	surface->window = data->window;
	surface->width = data->width;
	surface->height = data->height;

	surfaces.push_back(surface);
	return (SurfaceID)surfaces.size(); // Surfaces are never removed in practice, so the index is stable.
}

void RenderingContextDriverDeko3D::surface_set_size(SurfaceID p_surface, uint32_t p_width, uint32_t p_height) {
	Surface *surface = surface_get(p_surface);
	ERR_FAIL_NULL(surface);
	if (surface->width == p_width && surface->height == p_height) {
		return;
	}
	surface->width = p_width;
	surface->height = p_height;
	surface->needs_resize = true;
}

void RenderingContextDriverDeko3D::surface_set_vsync_mode(SurfaceID p_surface, DisplayServerEnums::VSyncMode p_vsync_mode) {
	Surface *surface = surface_get(p_surface);
	ERR_FAIL_NULL(surface);
	surface->vsync_mode = p_vsync_mode;
}

DisplayServerEnums::VSyncMode RenderingContextDriverDeko3D::surface_get_vsync_mode(SurfaceID p_surface) const {
	const Surface *surface = surfaces[(uint32_t)p_surface - 1];
	return surface->vsync_mode;
}

uint32_t RenderingContextDriverDeko3D::surface_get_width(SurfaceID p_surface) const {
	const Surface *surface = surfaces[(uint32_t)p_surface - 1];
	return surface->width;
}

uint32_t RenderingContextDriverDeko3D::surface_get_height(SurfaceID p_surface) const {
	const Surface *surface = surfaces[(uint32_t)p_surface - 1];
	return surface->height;
}

void RenderingContextDriverDeko3D::surface_set_needs_resize(SurfaceID p_surface, bool p_needs_resize) {
	Surface *surface = surface_get(p_surface);
	ERR_FAIL_NULL(surface);
	surface->needs_resize = p_needs_resize;
}

bool RenderingContextDriverDeko3D::surface_get_needs_resize(SurfaceID p_surface) const {
	const Surface *surface = surfaces[(uint32_t)p_surface - 1];
	return surface->needs_resize;
}

void RenderingContextDriverDeko3D::surface_destroy(SurfaceID p_surface) {
	Surface *surface = surface_get(p_surface);
	ERR_FAIL_NULL(surface);
	surfaces[(uint32_t)p_surface - 1] = nullptr;
	memdelete(surface);
}
