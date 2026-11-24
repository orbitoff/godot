/**************************************************************************/
/*  deko3d_presenter.cpp                                                  */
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

#include "deko3d_presenter.h"

#include "switch_glue.h"

static uint32_t _align_up(uint32_t p_value, uint32_t p_alignment) {
	return (p_value + p_alignment - 1) & ~(p_alignment - 1);
}

Error Deko3DPresenter::initialize() {
	DkDeviceMaker device_maker;
	dkDeviceMakerDefaults(&device_maker);
	device_maker.flags = DkDeviceFlags_DepthZeroToOne | DkDeviceFlags_OriginUpperLeft;
	device = dkDeviceCreate(&device_maker);

	DkQueueMaker queue_maker;
	dkQueueMakerDefaults(&queue_maker, device);
	queue_maker.flags = DkQueueFlags_Graphics | DkQueueFlags_Compute | DkQueueFlags_MediumPrio;
	queue = dkQueueCreate(&queue_maker);

	DkMemBlockMaker memblock_maker;
	dkMemBlockMakerDefaults(&memblock_maker, device, COMMAND_MEMORY_SIZE);
	memblock_maker.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
	cmd_memory = dkMemBlockCreate(&memblock_maker);

	DkCmdBufMaker cmdbuf_maker;
	dkCmdBufMakerDefaults(&cmdbuf_maker, device);
	cmd_buffer = dkCmdBufCreate(&cmdbuf_maker);

	return OK;
}

void Deko3DPresenter::finalize() {
	_destroy_swapchain();

	if (cmd_buffer) {
		dkCmdBufDestroy(cmd_buffer);
		cmd_buffer = nullptr;
	}
	if (cmd_memory) {
		dkMemBlockDestroy(cmd_memory);
		cmd_memory = nullptr;
	}
	if (queue) {
		dkQueueWaitIdle(queue);
		dkQueueDestroy(queue);
		queue = nullptr;
	}
	if (device) {
		dkDeviceDestroy(device);
		device = nullptr;
	}
}

Error Deko3DPresenter::_create_swapchain(const Size2i &p_size) {
	size = p_size;

	void *window = switch_glue_get_default_window();
	if (window == nullptr) {
		ERR_FAIL_V_MSG(ERR_CANT_CREATE, "Switch: the default window is not available.");
	}
	switch_glue_window_set_dimensions(window, (uint32_t)size.width, (uint32_t)size.height);

	DkImageLayoutMaker layout_maker;
	dkImageLayoutMakerDefaults(&layout_maker, device);
	layout_maker.flags = DkImageFlags_UsageRender | DkImageFlags_UsagePresent | DkImageFlags_HwCompression;
	layout_maker.format = DkImageFormat_RGBA8_Unorm;
	layout_maker.dimensions[0] = (uint32_t)size.width;
	layout_maker.dimensions[1] = (uint32_t)size.height;
	dkImageLayoutInitialize(&framebuffer_layout, &layout_maker);

	const uint32_t framebuffer_size = _align_up(dkImageLayoutGetSize(&framebuffer_layout), dkImageLayoutGetAlignment(&framebuffer_layout));

	DkMemBlockMaker memblock_maker;
	dkMemBlockMakerDefaults(&memblock_maker, device, FRAMEBUFFER_COUNT * framebuffer_size);
	memblock_maker.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
	framebuffer_memory = dkMemBlockCreate(&memblock_maker);

	DkImage const *images[FRAMEBUFFER_COUNT] = {};
	for (uint32_t i = 0; i < FRAMEBUFFER_COUNT; i++) {
		dkImageInitialize(&framebuffers[i], &framebuffer_layout, framebuffer_memory, i * framebuffer_size);
		images[i] = &framebuffers[i];
	}

	DkSwapchainMaker swapchain_maker;
	dkSwapchainMakerDefaults(&swapchain_maker, device, window, images, FRAMEBUFFER_COUNT);
	swapchain = dkSwapchainCreate(&swapchain_maker);
	dkSwapchainSetSwapInterval(swapchain, swap_interval);

	return OK;
}

void Deko3DPresenter::_destroy_swapchain() {
	if (swapchain) {
		dkQueueWaitIdle(queue);
		dkSwapchainDestroy(swapchain);
		swapchain = nullptr;
	}
	if (framebuffer_memory) {
		dkMemBlockDestroy(framebuffer_memory);
		framebuffer_memory = nullptr;
	}
	for (uint32_t i = 0; i < FRAMEBUFFER_COUNT; i++) {
		framebuffers[i] = DkImage{};
	}
}

Error Deko3DPresenter::resize(const Size2i &p_size) {
	if (!device) {
		return initialize();
	}
	if (p_size == size && swapchain) {
		return OK;
	}

	// Buffers must be released before the window accepts new dimensions.
	_destroy_swapchain();
	return _create_swapchain(p_size);
}

void Deko3DPresenter::set_swap_interval(uint32_t p_interval) {
	swap_interval = p_interval;
	if (swapchain) {
		dkSwapchainSetSwapInterval(swapchain, swap_interval);
	}
}

void Deko3DPresenter::present() {
	if (!swapchain) {
		return;
	}

	// The command memory given to the command buffer is reused every frame.
	dkCmdBufAddMemory(cmd_buffer, cmd_memory, 0, COMMAND_MEMORY_SIZE);

	const int slot = dkQueueAcquireImage(queue, swapchain);
	if (slot < 0) {
		dkCmdBufClear(cmd_buffer);
		return;
	}

	DkImageView view;
	dkImageViewDefaults(&view, &framebuffers[slot]);

	DkViewport viewport = { 0.0f, 0.0f, (float)size.width, (float)size.height, 0.0f, 1.0f };
	DkScissor scissor = { 0, 0, (uint32_t)size.width, (uint32_t)size.height };

	dkCmdBufBindRenderTarget(cmd_buffer, &view, nullptr);
	dkCmdBufSetViewports(cmd_buffer, 0, &viewport, 1);
	dkCmdBufSetScissors(cmd_buffer, 0, &scissor, 1);
	dkCmdBufClearColorFloat(cmd_buffer, 0, DkColorMask_RGBA, clear_color.r, clear_color.g, clear_color.b, clear_color.a);

	dkQueueSubmitCommands(queue, dkCmdBufFinishList(cmd_buffer));
	dkQueuePresentImage(queue, swapchain, slot);
	dkCmdBufClear(cmd_buffer);
}
