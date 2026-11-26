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

// Minimal input: only what the engine itself needs (see `OS_Switch::run`).
#define SWITCH_GLUE_BUTTON_PLUS (1ULL << 10)
int32_t switch_glue_input_init(void);
void switch_glue_input_exit(void);
uint64_t switch_glue_pad_update(void);
uint32_t switch_glue_pad_style(void);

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
