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

#include "core/input/input.h"
#include "servers/display/native_menu.h"
#include "servers/rendering/dummy/rasterizer_dummy.h"
#include "switch_glue.h"

DisplayServer *DisplayServerSwitch::create_func(const String &p_rendering_driver, DisplayServerEnums::WindowMode p_mode, DisplayServerEnums::VSyncMode p_vsync_mode, uint32_t p_flags, const Vector2i *p_position, const Vector2i &p_resolution, int p_screen, DisplayServerEnums::Context p_context, int64_t p_parent_window, Error &r_error) {
	r_error = OK;
	RasterizerDummy::make_current();
	return memnew(DisplayServerSwitch());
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
	const int mode = switch_glue_operation_mode();
	if (mode == operation_mode && presenter.is_initialized()) {
		return;
	}
	operation_mode = mode;

	// Docked renders 1080p, handheld 720p.
	const Size2i desired = (mode == 1) ? Size2i(1920, 1080) : Size2i(1280, 720);
	if (presenter.resize(desired) != OK) {
		ERR_PRINT("Switch: could not resize the swapchain.");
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
	print_line(vformat("Switch: clearing the swapchain with (%.2f, %.2f, %.2f, %.2f).", clear_color.r, clear_color.g, clear_color.b, clear_color.a));
	_update_screen_size();
}

void DisplayServerSwitch::process_events() {
	Input::get_singleton()->flush_buffered_events();
	_update_screen_size();
}

void DisplayServerSwitch::window_set_vsync_mode(DisplayServerEnums::VSyncMode p_vsync_mode, DisplayServerEnums::WindowID p_window) {
	vsync_mode = p_vsync_mode;
	// A swap interval of 0 means "present immediately"; anything else is paced by the display.
	presenter.set_swap_interval(p_vsync_mode == DisplayServerEnums::VSyncMode::VSYNC_ENABLED ? 1 : 0);
}

void DisplayServerSwitch::swap_buffers() {
	presenter.present();
}
