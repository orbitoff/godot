/**************************************************************************/
/*  joypad_switch.cpp                                                     */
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

#include "joypad_switch.h"

#include "core/input/input.h"

namespace {

// Positional mapping, as Godot's `JoyButton` names follow the Xbox layout: Nintendo's B is the bottom
// face button (`JoyButton::A`), A the right one (`JoyButton::B`).
struct ButtonMapping {
	uint64_t bit;
	JoyButton button;
};

constexpr ButtonMapping BUTTON_MAP[] = {
	{ SWITCH_GLUE_BUTTON_B, JoyButton::A },
	{ SWITCH_GLUE_BUTTON_A, JoyButton::B },
	{ SWITCH_GLUE_BUTTON_Y, JoyButton::X },
	{ SWITCH_GLUE_BUTTON_X, JoyButton::Y },
	{ SWITCH_GLUE_BUTTON_MINUS, JoyButton::BACK },
	{ SWITCH_GLUE_BUTTON_PLUS, JoyButton::START },
	{ SWITCH_GLUE_BUTTON_STICK_L, JoyButton::LEFT_STICK },
	{ SWITCH_GLUE_BUTTON_STICK_R, JoyButton::RIGHT_STICK },
	{ SWITCH_GLUE_BUTTON_L, JoyButton::LEFT_SHOULDER },
	{ SWITCH_GLUE_BUTTON_R, JoyButton::RIGHT_SHOULDER },
	{ SWITCH_GLUE_BUTTON_UP, JoyButton::DPAD_UP },
	{ SWITCH_GLUE_BUTTON_DOWN, JoyButton::DPAD_DOWN },
	{ SWITCH_GLUE_BUTTON_LEFT, JoyButton::DPAD_LEFT },
	{ SWITCH_GLUE_BUTTON_RIGHT, JoyButton::DPAD_RIGHT },
};

constexpr float STICK_MAX = 32767.0f;

} // namespace

String JoypadSwitch::_style_name(uint32_t p_style) {
	if (p_style & SWITCH_GLUE_STYLE_HANDHELD) {
		return "Nintendo Switch Handheld";
	}
	if (p_style & SWITCH_GLUE_STYLE_FULL_KEY) {
		return "Nintendo Switch Pro Controller";
	}
	if (p_style & SWITCH_GLUE_STYLE_JOY_DUAL) {
		return "Nintendo Switch Joy-Con (L/R)";
	}
	if (p_style & SWITCH_GLUE_STYLE_JOY_LEFT) {
		return "Nintendo Switch Joy-Con (L)";
	}
	if (p_style & SWITCH_GLUE_STYLE_JOY_RIGHT) {
		return "Nintendo Switch Joy-Con (R)";
	}
	return "Nintendo Switch Controller";
}

void JoypadSwitch::initialize() {
	input = Input::get_singleton();
}

void JoypadSwitch::_set_axis(int p_pad, JoyAxis p_axis, float p_value) {
	// `Input` turns every call into an event, so only changes are sent.
	float &current = pads[p_pad].axes[(int)p_axis];
	if (current != p_value) {
		current = p_value;
		input->joy_axis(p_pad, p_axis, p_value);
	}
}

uint64_t JoypadSwitch::process() {
	if (input == nullptr) {
		return 0;
	}

	uint64_t first_pad_buttons = 0;
	for (int i = 0; i < SWITCH_GLUE_MAX_PADS; i++) {
		SwitchGluePadState state;
		const bool connected = switch_glue_pad_read(i, &state) != 0;
		Pad &pad = pads[i];

		if (connected != pad.connected) {
			if (!connected) {
				_release_pad(i);
			}
			pad.connected = connected;
			pad.buttons = 0;
			for (float &axis : pad.axes) {
				axis = 0.0f;
			}
			// The GUID only has to be stable and unknown to the mapping database: buttons arrive already
			// mapped, so `Input` must not remap them.
			input->joy_connection_changed(i, connected, connected ? _style_name(state.style) : String(), connected ? "__SWITCH_NPAD__" : "");
		}
		if (!connected) {
			continue;
		}

		const uint64_t changed = state.buttons ^ pad.buttons;
		pad.buttons = state.buttons;
		if (i == 0) {
			first_pad_buttons = state.buttons;
		}
		if (changed != 0) {
			for (const ButtonMapping &mapping : BUTTON_MAP) {
				if (changed & mapping.bit) {
					input->joy_button(i, mapping.button, (state.buttons & mapping.bit) != 0);
				}
			}
		}

		// ZL and ZR are digital: full or no trigger.
		_set_axis(i, JoyAxis::TRIGGER_LEFT, (state.buttons & SWITCH_GLUE_BUTTON_ZL) ? 1.0f : 0.0f);
		_set_axis(i, JoyAxis::TRIGGER_RIGHT, (state.buttons & SWITCH_GLUE_BUTTON_ZR) ? 1.0f : 0.0f);
		// Godot's stick Y points down.
		_set_axis(i, JoyAxis::LEFT_X, CLAMP(state.stick_left_x / STICK_MAX, -1.0f, 1.0f));
		_set_axis(i, JoyAxis::LEFT_Y, CLAMP(-state.stick_left_y / STICK_MAX, -1.0f, 1.0f));
		_set_axis(i, JoyAxis::RIGHT_X, CLAMP(state.stick_right_x / STICK_MAX, -1.0f, 1.0f));
		_set_axis(i, JoyAxis::RIGHT_Y, CLAMP(-state.stick_right_y / STICK_MAX, -1.0f, 1.0f));
	}
	return first_pad_buttons;
}

void JoypadSwitch::_release_pad(int p_pad) {
	Pad &pad = pads[p_pad];
	for (const ButtonMapping &mapping : BUTTON_MAP) {
		if (pad.buttons & mapping.bit) {
			input->joy_button(p_pad, mapping.button, false);
		}
	}
	pad.buttons = 0;
	for (int axis = 0; axis < (int)JoyAxis::SDL_MAX; axis++) {
		_set_axis(p_pad, (JoyAxis)axis, 0.0f);
	}
}

void JoypadSwitch::release_all() {
	if (input == nullptr) {
		return;
	}
	for (int i = 0; i < SWITCH_GLUE_MAX_PADS; i++) {
		if (pads[i].connected) {
			_release_pad(i);
		}
	}
}

JoypadSwitch::~JoypadSwitch() {
	if (input == nullptr) {
		return;
	}
	for (int i = 0; i < SWITCH_GLUE_MAX_PADS; i++) {
		if (pads[i].connected) {
			input->joy_connection_changed(i, false, String());
		}
	}
}
