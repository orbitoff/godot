/**************************************************************************/
/*  switch_glue.c                                                         */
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

// Must not include engine headers, see the note in `switch_glue.h`.

#include "switch_glue.h"

#include <switch.h>

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

static int s_socket_refcount = 0;
static int s_csrng_initialized = 0;
static PadState s_pad;
static int s_pad_initialized = 0;

int32_t switch_glue_applet_type(void) {
	return (int32_t)appletGetAppletType();
}

int32_t switch_glue_applet_is_normal(void) {
	AppletType type = appletGetAppletType();
	return (type == AppletType_Application || type == AppletType_SystemApplication) ? 1 : 0;
}

int32_t switch_glue_applet_main_loop(void) {
	return appletMainLoop() ? 1 : 0;
}

int32_t switch_glue_operation_mode(void) {
	return (int32_t)appletGetOperationMode();
}

int32_t switch_glue_default_resolution(uint32_t *r_width, uint32_t *r_height) {
	// What the system wants applications to render at: follows docked/handheld and, docked, the TV output
	// resolution setting.
	s32 width = 0;
	s32 height = 0;
	if (R_FAILED(appletGetDefaultDisplayResolution(&width, &height)) || width <= 0 || height <= 0) {
		return 0;
	}
	*r_width = (uint32_t)width;
	*r_height = (uint32_t)height;
	return 1;
}

uint32_t switch_glue_hos_version(void) {
	return hosversionGet();
}

int32_t switch_glue_socket_init(void) {
	Result rc = socketInitializeDefault();
	if (R_FAILED(rc)) {
		return (int32_t)rc;
	}
	s_socket_refcount++;
	return 0;
}

void switch_glue_socket_exit(void) {
	if (s_socket_refcount > 0) {
		s_socket_refcount--;
		socketExit();
	}
}

int32_t switch_glue_nxlink_connect(void) {
	if (__nxlink_host.s_addr == 0) {
		return -1;
	}
	return nxlinkConnectToHost(true, true) < 0 ? -1 : 0;
}

int32_t switch_glue_entropy(uint8_t *r_buffer, uint32_t p_size) {
	if (!s_csrng_initialized) {
		if (R_FAILED(csrngInitialize())) {
			return -1;
		}
		s_csrng_initialized = 1;
	}
	if (R_FAILED(csrngGetRandomBytes(r_buffer, (size_t)p_size))) {
		return -1;
	}
	return 0;
}

void switch_glue_entropy_exit(void) {
	if (s_csrng_initialized) {
		csrngExit();
		s_csrng_initialized = 0;
	}
}

int32_t switch_glue_core_count(void) {
	u64 core_mask = 0;
	if (R_FAILED(svcGetInfo(&core_mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) || core_mask == 0) {
		return 3;
	}

	int32_t count = 0;
	for (int i = 0; i < 64; i++) {
		if (core_mask & ((u64)1 << i)) {
			count++;
		}
	}
	return count > 0 ? count : 1;
}

void switch_glue_debug_print(const char *p_message) {
	svcOutputDebugString(p_message, strlen(p_message));
}

void switch_glue_sleep_ns(uint64_t p_nanoseconds) {
	svcSleepThread((int64_t)p_nanoseconds);
}

uint64_t switch_glue_tick(void) {
	return armGetSystemTick();
}

uint64_t switch_glue_tick_freq(void) {
	return armGetSystemTickFreq();
}

int32_t switch_glue_input_init(void) {
	if (s_pad_initialized) {
		return 0;
	}
	if (R_FAILED(hidInitialize())) {
		return -1;
	}
	// Without this the supported style set is empty and `padUpdate` reports no buttons at all.
	padConfigureInput(1, HidNpadStyleSet_NpadStandard);
	padInitializeAny(&s_pad);
	s_pad_initialized = 1;
	return 0;
}

void switch_glue_input_exit(void) {
	if (s_pad_initialized) {
		hidExit();
		s_pad_initialized = 0;
	}
}

int32_t switch_glue_has_next_load(void) {
	return envHasNextLoad() ? 1 : 0;
}

int32_t switch_glue_set_next_load(const char *p_path) {
	if (p_path == NULL || *p_path == '\0' || !envHasNextLoad()) {
		return -1;
	}

	// The argv string must let the loader reconstruct `argv[0]`, hence the quotes.
	char argv[512];
	snprintf(argv, sizeof(argv), "\"%s\"", p_path);

	return R_SUCCEEDED(envSetNextLoad(p_path, argv)) ? 0 : -1;
}

uint32_t switch_glue_pad_style(void) {
	if (!s_pad_initialized) {
		return 0;
	}
	return padGetStyleSet(&s_pad);
}

uint64_t switch_glue_pad_update(void) {
	if (!s_pad_initialized) {
		return 0;
	}
	padUpdate(&s_pad);
	return (uint64_t)padGetButtonsDown(&s_pad);
}

void *switch_glue_get_default_window(void) {
	return (void *)nwindowGetDefault();
}

void switch_glue_window_flip_vertical(void *p_window) {
	if (p_window != NULL) {
		nwindowSetTransform((NWindow *)p_window, HAL_TRANSFORM_FLIP_V);
	}
}

void switch_glue_window_set_dimensions(void *p_window, uint32_t p_width, uint32_t p_height) {
	if (p_window != NULL) {
		nwindowSetDimensions((NWindow *)p_window, p_width, p_height);
	}
}

void switch_glue_window_get_dimensions(void *p_window, uint32_t *r_width, uint32_t *r_height) {
	uint32_t width = 1280;
	uint32_t height = 720;
	if (p_window != NULL) {
		nwindowGetDimensions((NWindow *)p_window, &width, &height);
	}
	if (r_width != NULL) {
		*r_width = width;
	}
	if (r_height != NULL) {
		*r_height = height;
	}
}

uint32_t switch_glue_window_acquire_image(void *p_window, int32_t *r_slot) {
	if (p_window == NULL || r_slot == NULL) {
		return 1;
	}
	*r_slot = -1;
	// A null fence makes libnx wait for the compositor before returning the image.
	return nwindowDequeueBuffer((NWindow *)p_window, r_slot, NULL);
}

int32_t switch_glue_is_directory(const char *p_path) {
	struct stat st;
	if (p_path == NULL || stat(p_path, &st) != 0) {
		return 0;
	}
	return S_ISDIR(st.st_mode) ? 1 : 0;
}

int64_t switch_glue_file_size(const char *p_path) {
	struct stat st;
	if (p_path == NULL || stat(p_path, &st) != 0 || !S_ISREG(st.st_mode)) {
		return -1;
	}
	return (int64_t)st.st_size;
}

static int _ends_with_nro(const char *p_name) {
	const size_t length = strlen(p_name);
	if (length < 4) {
		return 0;
	}
	const char *suffix = p_name + length - 4;
	return suffix[0] == '.' && (suffix[1] == 'n' || suffix[1] == 'N') &&
			(suffix[2] == 'r' || suffix[2] == 'R') && (suffix[3] == 'o' || suffix[3] == 'O');
}

int32_t switch_glue_find_nro_in(const char *p_dir, char *r_out, uint32_t p_out_size) {
	DIR *dir = opendir(p_dir);
	if (dir == NULL) {
		return 0;
	}

	int32_t found = 0;
	struct dirent *entry = NULL;
	while ((entry = readdir(dir)) != NULL) {
		if (!_ends_with_nro(entry->d_name)) {
			continue;
		}
		snprintf(r_out, p_out_size, "%s/%s", p_dir, entry->d_name);
		found = 1;
		break;
	}
	closedir(dir);
	return found;
}

void switch_glue_ensure_dir(const char *p_path) {
	char buffer[512];
	if (p_path == NULL || strlen(p_path) >= sizeof(buffer)) {
		return;
	}

	strcpy(buffer, p_path);
	for (char *p = buffer + 1; *p != '\0'; p++) {
		if (*p != '/') {
			continue;
		}
		*p = '\0';
		mkdir(buffer, 0777);
		*p = '/';
	}
	mkdir(buffer, 0777);
}

void switch_glue_read_boot_build(const char *p_dir, char *r_out, uint32_t p_out_size) {
	if (r_out != NULL && p_out_size > 0) {
		r_out[0] = '\0';
	}
	if (p_dir == NULL || r_out == NULL || p_out_size == 0) {
		return;
	}

	char path[512];
	snprintf(path, sizeof(path), "%s/logs/boot.txt", p_dir);

	FILE *file = fopen(path, "r");
	if (file == NULL) {
		return;
	}

	char line[128];
	if (fgets(line, sizeof(line), file) != NULL) {
		const char *prefix = "build: ";
		const size_t prefix_len = strlen(prefix);
		if (strncmp(line, prefix, prefix_len) == 0) {
			char *value = line + prefix_len;
			char *newline = strpbrk(value, "\r\n");
			if (newline != NULL) {
				*newline = '\0';
			}
			snprintf(r_out, p_out_size, "%s", value);
		}
	}
	fclose(file);
}

void switch_glue_now_string(char *r_out, uint32_t p_out_size) {
	if (r_out == NULL || p_out_size == 0) {
		return;
	}

	const time_t now = time(NULL);
	const struct tm *tm_now = localtime(&now);
	if (tm_now == NULL) {
		snprintf(r_out, p_out_size, "?");
		return;
	}
	strftime(r_out, p_out_size, "%Y-%m-%d %H:%M:%S", tm_now);
}

void switch_glue_write_boot_stamp(const char *p_dir, const char *p_build_id, int p_argc, char *p_argv[]) {
	if (p_dir == NULL || *p_dir == '\0') {
		return;
	}

	char path[512];
	snprintf(path, sizeof(path), "%s/logs", p_dir);
	switch_glue_ensure_dir(path);
	snprintf(path, sizeof(path), "%s/logs/boot.txt", p_dir);

	FILE *file = fopen(path, "w");
	if (file == NULL) {
		return;
	}

	fprintf(file, "build: %s\n", p_build_id);
	fprintf(file, "argc: %d\n", p_argc);
	for (int i = 0; i < p_argc && i < 64; i++) {
		fprintf(file, "argv[%d]: %s\n", i, p_argv[i] == NULL ? "(null)" : p_argv[i]);
	}
	fclose(file);
}

// newlib declares `posix_memalign()` but does not provide it; astcenc and zstd rely on it.
int posix_memalign(void **r_memptr, size_t p_alignment, size_t p_size) {
	if (p_alignment == 0 || (p_alignment % sizeof(void *)) != 0) {
		return EINVAL;
	}

	const size_t rounded = (p_size + p_alignment - 1) & ~(p_alignment - 1);
	void *ptr = aligned_alloc(p_alignment, rounded == 0 ? p_alignment : rounded);
	if (ptr == NULL) {
		return ENOMEM;
	}

	*r_memptr = ptr;
	return 0;
}
