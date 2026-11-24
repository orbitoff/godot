/**************************************************************************/
/*  deko3d_presenter.h                                                    */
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

#include "core/math/color.h"
#include "core/math/vector2i.h"

#include <deko3d.h>

// Temporary scaffolding for P2: owns a deko3d device, queue and swapchain and presents a solid colour.
// The RenderingDevice backend (P4) takes this over; until then it is what puts anything on screen.
class Deko3DPresenter {
	static constexpr uint32_t FRAMEBUFFER_COUNT = 3;
	static constexpr uint32_t COMMAND_MEMORY_SIZE = 16 * 1024;

public:
	Error initialize();
	void finalize();

	// Recreates the swapchain (dock/undock, resolution changes).
	Error resize(const Size2i &p_size);
	Size2i get_size() const { return size; }

	void set_swap_interval(uint32_t p_interval);

	// The queue keeps its state between submissions, so every frame binds its own target.
	void present();

	void set_clear_color(const Color &p_color) { clear_color = p_color; }

	bool is_initialized() const { return device != nullptr; }

private:
	Error _create_swapchain(const Size2i &p_size);
	void _destroy_swapchain();

	DkDevice device = nullptr;
	DkQueue queue = nullptr;

	DkSwapchain swapchain = nullptr;
	DkMemBlock framebuffer_memory = nullptr;
	DkImage framebuffers[FRAMEBUFFER_COUNT] = {};
	DkImageLayout framebuffer_layout = {};

	DkCmdBuf cmd_buffer = nullptr;
	DkMemBlock cmd_memory = nullptr;
	uint32_t cmd_memory_offset = 0;

	Size2i size;
	Color clear_color = Color(0.1f, 0.1f, 0.15f, 1.0f);
	uint32_t swap_interval = 1;
};
