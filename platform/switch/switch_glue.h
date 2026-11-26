/**************************************************************************/
/*  switch_glue.h                                                         */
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

// libnx declares identifiers that clash with engine types (`Mutex`, `Thread`, `Event`), so it must
// never be included next to `core/`. Everything the platform needs from it comes through this header.

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int32_t switch_glue_applet_type(void);
int32_t switch_glue_applet_is_normal(void);
int32_t switch_glue_applet_main_loop(void);
int32_t switch_glue_operation_mode(void);
int32_t switch_glue_default_resolution(uint32_t *r_width, uint32_t *r_height);
uint32_t switch_glue_hos_version(void);

int32_t switch_glue_socket_init(void);
void switch_glue_socket_exit(void);
int32_t switch_glue_nxlink_connect(void);

int32_t switch_glue_entropy(uint8_t *r_buffer, uint32_t p_size);
void switch_glue_entropy_exit(void);

int32_t switch_glue_core_count(void);
void switch_glue_debug_print(const char *p_message);

void switch_glue_sleep_ns(uint64_t p_nanoseconds);
uint64_t switch_glue_tick(void);
uint64_t switch_glue_tick_freq(void);

// Input. Button bits are libnx's `HidNpadButton`, style bits its `HidNpadStyleTag`.
#define SWITCH_GLUE_MAX_PADS 8
#define SWITCH_GLUE_MAX_TOUCHES 16
#define SWITCH_GLUE_BUTTON_A (1ULL << 0)
#define SWITCH_GLUE_BUTTON_B (1ULL << 1)
#define SWITCH_GLUE_BUTTON_X (1ULL << 2)
#define SWITCH_GLUE_BUTTON_Y (1ULL << 3)
#define SWITCH_GLUE_BUTTON_STICK_L (1ULL << 4)
#define SWITCH_GLUE_BUTTON_STICK_R (1ULL << 5)
#define SWITCH_GLUE_BUTTON_L (1ULL << 6)
#define SWITCH_GLUE_BUTTON_R (1ULL << 7)
#define SWITCH_GLUE_BUTTON_ZL (1ULL << 8)
#define SWITCH_GLUE_BUTTON_ZR (1ULL << 9)
#define SWITCH_GLUE_BUTTON_PLUS (1ULL << 10)
#define SWITCH_GLUE_BUTTON_MINUS (1ULL << 11)
#define SWITCH_GLUE_BUTTON_LEFT (1ULL << 12)
#define SWITCH_GLUE_BUTTON_UP (1ULL << 13)
#define SWITCH_GLUE_BUTTON_RIGHT (1ULL << 14)
#define SWITCH_GLUE_BUTTON_DOWN (1ULL << 15)
#define SWITCH_GLUE_STYLE_FULL_KEY (1U << 0)
#define SWITCH_GLUE_STYLE_HANDHELD (1U << 1)
#define SWITCH_GLUE_STYLE_JOY_DUAL (1U << 2)
#define SWITCH_GLUE_STYLE_JOY_LEFT (1U << 3)
#define SWITCH_GLUE_STYLE_JOY_RIGHT (1U << 4)

typedef struct {
	uint64_t buttons;
	int32_t stick_left_x, stick_left_y; // -32767..32767, +Y up.
	int32_t stick_right_x, stick_right_y;
	uint32_t style;
	int32_t connected;
} SwitchGluePadState;

typedef struct {
	uint32_t finger_id;
	uint32_t x, y; // 1280x720 panel coordinates.
} SwitchGlueTouch;

int32_t switch_glue_input_init(void);
void switch_glue_input_exit(void);
uint32_t switch_glue_pad_style(void);
// Updates and reads pad `p_index`. Returns 1 when it is connected.
int32_t switch_glue_pad_read(int32_t p_index, SwitchGluePadState *r_state);
int32_t switch_glue_touch_read(SwitchGlueTouch *r_touches, int32_t p_max);
int32_t switch_glue_applet_in_focus(void);

// Audio output through `audren`: a ring of `p_buffers` interleaved int16 buffers of `p_frames` frames.
#define SWITCH_GLUE_AUDIO_MAX_BUFFERS 8
int32_t switch_glue_audio_init(uint32_t p_rate, uint32_t p_channels, uint32_t p_frames, uint32_t p_buffers);
// Returns a free buffer to fill, or NULL after waiting one audio frame when every buffer is queued.
int16_t *switch_glue_audio_acquire(int32_t *r_index);
void switch_glue_audio_submit(int32_t p_index);
void switch_glue_audio_exit(void);
void switch_glue_thread_set_priority(int32_t p_priority);

// Chainloads `p_path` when this process exits (libnx `envSetNextLoad`). Returns 0 on success.
int32_t switch_glue_set_next_load(const char *p_path);
int32_t switch_glue_has_next_load(void);

// Default window and its dimensions, for the deko3d swapchain.
void *switch_glue_get_default_window(void);
void switch_glue_window_set_dimensions(void *p_window, uint32_t p_width, uint32_t p_height);
void switch_glue_window_flip_vertical(void *p_window);
void switch_glue_window_get_dimensions(void *p_window, uint32_t *r_width, uint32_t *r_height);
// Dequeues one swapchain image and waits on its compositor fence. Returns a libnx Result (0 on success).
uint32_t switch_glue_window_acquire_image(void *p_window, int32_t *r_slot);

int32_t switch_glue_is_directory(const char *p_path);
int64_t switch_glue_file_size(const char *p_path);
int32_t switch_glue_find_nro_in(const char *p_dir, char *r_out, uint32_t p_out_size);
void switch_glue_ensure_dir(const char *p_path);
void switch_glue_write_boot_stamp(const char *p_dir, const char *p_build_id, int p_argc, char *p_argv[]);
// Reads the build id recorded by the previous boot, empty when there is none.
void switch_glue_read_boot_build(const char *p_dir, char *r_out, uint32_t p_out_size);
void switch_glue_now_string(char *r_out, uint32_t p_out_size);

#ifdef __cplusplus
}
#endif
