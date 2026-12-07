/**************************************************************************/
/*  display_server_switch.cpp                                             */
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

#include "display_server_switch.h"

#if defined(DEKO3D_ENABLED)
#include "drivers/deko3d/rendering_context_driver_deko3d.h"
#endif
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/renderer_rd/renderer_compositor_rd.h"

#include "core/input/input.h"
#include "servers/display/native_menu.h"
#include "servers/rendering/dummy/rasterizer_dummy.h"
#include "switch_glue.h"

DisplayServer *DisplayServerSwitch::create_func(const String &p_rendering_driver, DisplayServerEnums::WindowMode p_mode, DisplayServerEnums::VSyncMode p_vsync_mode, uint32_t p_flags, const Vector2i *p_position, const Vector2i &p_resolution, int p_screen, DisplayServerEnums::Context p_context, int64_t p_parent_window, Error &r_error) {
	r_error = OK;

	if (p_rendering_driver == "deko3d") {
		DisplayServerSwitch *display_server = memnew(DisplayServerSwitch);
		r_error = display_server->_create_rendering_device();
		if (r_error != OK) {
			memdelete(display_server);
			return nullptr;
		}
		return display_server;
	}

	RasterizerDummy::make_current();
	return memnew(DisplayServerSwitch());
}

Error DisplayServerSwitch::_create_rendering_device() {
	// The presenter owns a deko3d device and swapchain on the default window so the screen shows
	// something before the renderer exists. deko3d allows a single swapchain per native window, so the
	// presenter has to hand the window over before the rendering device creates its own.
	presenter.finalize();

	rendering_context = memnew(RenderingContextDriverDeko3D);
	Error err = rendering_context->initialize();
	if (err != OK) {
		memdelete(rendering_context);
		rendering_context = nullptr;
		return err;
	}

	Deko3DSurfaceData surface_data;
	surface_data.window = switch_glue_get_default_window();
	surface_data.width = (uint32_t)screen_size.width;
	surface_data.height = (uint32_t)screen_size.height;
	err = rendering_context->window_create(DisplayServerEnums::MAIN_WINDOW_ID, &surface_data);
	if (err != OK) {
		return err;
	}
	rendering_context->window_set_size(DisplayServerEnums::MAIN_WINDOW_ID, surface_data.width, surface_data.height);

	rendering_device = memnew(RenderingDevice);
	err = rendering_device->initialize(rendering_context, DisplayServerEnums::MAIN_WINDOW_ID);
	if (err != OK) {
		memdelete(rendering_device);
		rendering_device = nullptr;
		return err;
	}

	// The swapchain used by `RenderingDevice::swap_buffers()` is created per screen, not by `initialize()`.
	err = rendering_device->screen_create(DisplayServerEnums::MAIN_WINDOW_ID);
	if (err != OK) {
		ERR_PRINT("Switch: failed to create the swapchain for the screen.");
		return err;
	}

	// Without this the RenderingServer creates the compositor through a null function pointer and dies
	// without a message the moment it initializes.
	RendererCompositorRD::make_current();

	print_line("Switch: rendering device created with deko3d.");
	return OK;
}

void DisplayServerSwitch::register_switch_driver() {
	register_create_function("switch", create_func, get_rendering_drivers_func);
}

void DisplayServerSwitch::_dispatch_input_events(const Ref<InputEvent> &p_event) {
	static_cast<DisplayServerSwitch *>(get_singleton())->_dispatch_input_event(p_event);
}

void DisplayServerSwitch::_dispatch_input_event(const Ref<InputEvent> &p_event) {
	if (input_event_callback.is_valid()) {
		input_event_callback.call(p_event);
	}
}

void DisplayServerSwitch::_update_screen_size() {
	// The system's resolution changes with the dock and the TV setting; an IPC call every frame is not
	// needed to notice that within half a second.
	const int mode = switch_glue_operation_mode();
	const bool first = operation_mode < 0;
	if (mode == operation_mode && resolution_poll++ % 30 != 0) {
		return;
	}
	operation_mode = mode;

	uint32_t width = 0;
	uint32_t height = 0;
	if (!switch_glue_default_resolution(&width, &height)) {
		width = mode == 1 ? 1920 : 1280;
		height = mode == 1 ? 1080 : 720;
	}
	const Size2i desired((int)width, (int)height);
	if (desired == screen_size && !first) {
		return;
	}
	screen_size = desired;

	if (rendering_context != nullptr) {
		// The swapchain follows at its next acquire; the engine resizes its root viewport from the callback.
		rendering_context->window_set_size(DisplayServerEnums::MAIN_WINDOW_ID, width, height);
		if (rect_changed_callback.is_valid()) {
			rect_changed_callback.call(Rect2i(Point2i(), screen_size));
		}
	} else if (presenter.is_initialized() && presenter.resize(screen_size) != OK) {
		ERR_PRINT("Switch: could not resize the boot swapchain.");
	}
}

DisplayServerSwitch::DisplayServerSwitch() {
	native_menu = memnew(NativeMenu);
	Input::get_singleton()->set_event_dispatch_function(_dispatch_input_events);

	const Error err = presenter.initialize();
	if (err != OK) {
		ERR_PRINT("Switch: failed to initialize deko3d.");
		return;
	}
	// Deliberately a colour nothing else in the engine produces, so the screen proves the path.
	const Color clear_color(0.0f, 0.8f, 0.2f, 1.0f);
	presenter.set_clear_color(clear_color);
	_update_screen_size();
}

DisplayServerSwitch::~DisplayServerSwitch() {
	// Every deko3d memblock stays mapped into the GPU address space until it, and finally the device, is
	// destroyed. Leaving them at exit makes the homebrew loader fail to reclaim the process memory, which
	// it reports as a crash (2001-0106) instead of loading the next NRO.
	if (rendering_device) {
		rendering_device->screen_free(DisplayServerEnums::MAIN_WINDOW_ID);
		memdelete(rendering_device);
		rendering_device = nullptr;
	}
	if (rendering_context) {
		rendering_context->window_destroy(DisplayServerEnums::MAIN_WINDOW_ID);
		memdelete(rendering_context);
		rendering_context = nullptr;
	}
	presenter.finalize();
	if (native_menu) {
		memdelete(native_menu);
		native_menu = nullptr;
	}
}

void DisplayServerSwitch::_process_touch() {
	SwitchGlueTouch current[MAX_TOUCHES];
	const int count = switch_glue_touch_read(current, MAX_TOUCHES);
	// The panel reports 1280x720 coordinates whatever the render size is.
	const Vector2 scale(screen_size.width / 1280.0f, screen_size.height / 720.0f);

	bool down[MAX_TOUCHES] = {};
	for (int i = 0; i < count; i++) {
		const int id = (int)current[i].finger_id;
		if (id < 0 || id >= MAX_TOUCHES) {
			continue;
		}
		down[id] = true;
		const Vector2 position = Vector2((float)current[i].x, (float)current[i].y) * scale;
		Touch &touch = touches[id];
		if (!touch.active) {
			touch.active = true;
			touch.position = position;
			Ref<InputEventScreenTouch> event;
			event.instantiate();
			event->set_index(id);
			event->set_position(position);
			event->set_pressed(true);
			Input::get_singleton()->parse_input_event(event);
		} else if (touch.position != position) {
			Ref<InputEventScreenDrag> event;
			event.instantiate();
			event->set_index(id);
			event->set_position(position);
			event->set_relative(position - touch.position);
			event->set_relative_screen_position(position - touch.position);
			Input::get_singleton()->parse_input_event(event);
			touch.position = position;
		}
	}

	for (int id = 0; id < MAX_TOUCHES; id++) {
		if (touches[id].active && !down[id]) {
			touches[id].active = false;
			Ref<InputEventScreenTouch> event;
			event.instantiate();
			event->set_index(id);
			event->set_position(touches[id].position);
			event->set_pressed(false);
			Input::get_singleton()->parse_input_event(event);
		}
	}
}

void DisplayServerSwitch::send_window_event(DisplayServerEnums::WindowEvent p_event) {
	if (p_event == DisplayServerEnums::WINDOW_EVENT_FOCUS_IN) {
		focused = true;
	} else if (p_event == DisplayServerEnums::WINDOW_EVENT_FOCUS_OUT) {
		focused = false;
	}
	if (window_event_callback.is_valid()) {
		window_event_callback.call((int)p_event);
	}
}

void DisplayServerSwitch::process_events() {
	if (focused) {
		_process_touch();
	}
	Input::get_singleton()->flush_buffered_events();
	_update_screen_size();
}

void DisplayServerSwitch::window_set_vsync_mode(DisplayServerEnums::VSyncMode p_vsync_mode, DisplayServerEnums::WindowID p_window) {
	vsync_mode = p_vsync_mode;
	// A swap interval of 0 means "present immediately"; anything else is paced by the display.
	presenter.set_swap_interval(p_vsync_mode == DisplayServerEnums::VSyncMode::VSYNC_ENABLED ? 1 : 0);
}

void DisplayServerSwitch::swap_buffers() {
	if (rendering_device) {
		rendering_device->swap_buffers(true);
		return;
	}
	presenter.present();
}
