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
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int s_socket_refcount = 0;
static bool s_nxlink_stdio = false;
static int s_csrng_initialized = 0;
static PadState s_pads[SWITCH_GLUE_MAX_PADS];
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

// The socket service is shared: main() starts it for nxlink, the OS for the engine's networking. Only the
// last user stops it.
int32_t switch_glue_socket_init(void) {
	if (s_socket_refcount == 0) {
		Result rc = socketInitializeDefault();
		if (R_FAILED(rc)) {
			return (int32_t)rc;
		}
	}
	s_socket_refcount++;
	return 0;
}

void switch_glue_socket_exit(void) {
	if (s_socket_refcount == 0) {
		return;
	}
	s_socket_refcount--;
	if (s_socket_refcount == 0) {
		if (s_nxlink_stdio) {
			// stdout and stderr are the nxlink socket: writing to them after socketExit() faults inside
			// newlib, so detach them first (later output only reaches the file logs).
			fflush(stdout);
			fflush(stderr);
			close(STDOUT_FILENO);
			close(STDERR_FILENO);
			s_nxlink_stdio = false;
		}
		socketExit();
	}
}

int32_t switch_glue_nxlink_connect(void) {
	if (__nxlink_host.s_addr == 0) {
		return -1;
	}
	if (nxlinkConnectToHost(true, true) < 0) {
		return -1;
	}
	s_nxlink_stdio = true;
	return 0;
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
	// Without this the supported style set is empty and `padUpdate` reports no buttons at all. Pad 0 is
	// player 1 and also the handheld (attached Joy-Con) controller, which the system gives its own id.
	padConfigureInput(SWITCH_GLUE_MAX_PADS, HidNpadStyleSet_NpadStandard);
	for (int i = 0; i < SWITCH_GLUE_MAX_PADS; i++) {
		uint64_t mask = 1ULL << (HidNpadIdType_No1 + i);
		if (i == 0) {
			mask |= 1ULL << HidNpadIdType_Handheld;
		}
		padInitializeWithMask(&s_pads[i], mask);
	}
	hidInitializeTouchScreen();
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
	padUpdate(&s_pads[0]);
	return padGetStyleSet(&s_pads[0]);
}

int32_t switch_glue_pad_read(int32_t p_index, SwitchGluePadState *r_state) {
	memset(r_state, 0, sizeof(*r_state));
	if (!s_pad_initialized || p_index < 0 || p_index >= SWITCH_GLUE_MAX_PADS) {
		return 0;
	}
	PadState *pad = &s_pads[p_index];
	padUpdate(pad);
	if (!padIsConnected(pad)) {
		return 0;
	}
	const HidAnalogStickState left = padGetStickPos(pad, 0);
	const HidAnalogStickState right = padGetStickPos(pad, 1);
	r_state->connected = 1;
	r_state->style = padGetStyleSet(pad);
	r_state->buttons = padGetButtons(pad);
	r_state->stick_left_x = left.x;
	r_state->stick_left_y = left.y;
	r_state->stick_right_x = right.x;
	r_state->stick_right_y = right.y;
	return 1;
}

int32_t switch_glue_touch_read(SwitchGlueTouch *r_touches, int32_t p_max) {
	if (!s_pad_initialized) {
		return 0;
	}
	HidTouchScreenState state = { 0 };
	if (hidGetTouchScreenStates(&state, 1) == 0) {
		return 0;
	}
	int32_t count = 0;
	for (int32_t i = 0; i < state.count && count < p_max; i++) {
		r_touches[count].finger_id = state.touches[i].finger_id;
		r_touches[count].x = state.touches[i].x;
		r_touches[count].y = state.touches[i].y;
		count++;
	}
	return count;
}

int32_t switch_glue_applet_in_focus(void) {
	return appletGetFocusState() == AppletFocusState_InFocus ? 1 : 0;
}

// Audio: one `audren` voice fed from a ring of PCM buffers that share one memory pool.

static AudioDriver s_audio_driver;
static AudioDriverWaveBuf s_audio_wavebufs[SWITCH_GLUE_AUDIO_MAX_BUFFERS];
static void *s_audio_pool = NULL;
static uint32_t s_audio_buffer_count = 0;
static uint32_t s_audio_buffer_bytes = 0;
static int s_audio_initialized = 0;

static void _audio_release(int p_close_renderer) {
	if (s_audio_pool != NULL) {
		free(s_audio_pool);
		s_audio_pool = NULL;
	}
	if (p_close_renderer) {
		audrvClose(&s_audio_driver);
		audrenExit();
	}
}

int32_t switch_glue_audio_init(uint32_t p_rate, uint32_t p_channels, uint32_t p_frames, uint32_t p_buffers) {
	if (s_audio_initialized || p_buffers == 0 || p_buffers > SWITCH_GLUE_AUDIO_MAX_BUFFERS || p_channels == 0 || p_channels > 2) {
		return -1;
	}
	static AudioRendererConfig config;
	config.output_rate = AudioRendererOutputRate_48kHz;
	config.num_voices = 4;
	config.num_effects = 0;
	config.num_sinks = 1;
	config.num_mix_objs = 1;
	config.num_mix_buffers = 2;

	if (R_FAILED(audrenInitialize(&config))) {
		return -2;
	}
	if (R_FAILED(audrvCreate(&s_audio_driver, &config, 2))) {
		audrenExit();
		return -3;
	}

	s_audio_buffer_count = p_buffers;
	s_audio_buffer_bytes = p_frames * p_channels * sizeof(int16_t);
	const size_t pool_size = ((size_t)s_audio_buffer_bytes * p_buffers + 0xFFF) & ~(size_t)0xFFF;
	s_audio_pool = memalign(0x1000, pool_size);
	if (s_audio_pool == NULL) {
		_audio_release(1);
		return -4;
	}
	memset(s_audio_pool, 0, pool_size);
	armDCacheFlush(s_audio_pool, pool_size);

	for (uint32_t i = 0; i < p_buffers; i++) {
		memset(&s_audio_wavebufs[i], 0, sizeof(AudioDriverWaveBuf));
		s_audio_wavebufs[i].data_raw = s_audio_pool;
		s_audio_wavebufs[i].size = pool_size;
		s_audio_wavebufs[i].start_sample_offset = i * p_frames;
		s_audio_wavebufs[i].end_sample_offset = (i + 1) * p_frames;
	}

	const int pool_id = audrvMemPoolAdd(&s_audio_driver, s_audio_pool, pool_size);
	if (pool_id < 0) {
		_audio_release(1);
		return -5;
	}
	audrvMemPoolAttach(&s_audio_driver, pool_id);

	static const u8 sink_channels[] = { 0, 1 };
	audrvDeviceSinkAdd(&s_audio_driver, AUDREN_DEFAULT_DEVICE_NAME, 2, sink_channels);
	audrvUpdate(&s_audio_driver);

	if (R_FAILED(audrenStartAudioRenderer()) || !audrvVoiceInit(&s_audio_driver, 0, p_channels, PcmFormat_Int16, p_rate)) {
		_audio_release(1);
		return -6;
	}
	audrvVoiceSetDestinationMix(&s_audio_driver, 0, AUDREN_FINAL_MIX_ID);
	if (p_channels == 1) {
		audrvVoiceSetMixFactor(&s_audio_driver, 0, 1.0f, 0, 0);
		audrvVoiceSetMixFactor(&s_audio_driver, 0, 1.0f, 0, 1);
	} else {
		audrvVoiceSetMixFactor(&s_audio_driver, 0, 1.0f, 0, 0);
		audrvVoiceSetMixFactor(&s_audio_driver, 0, 0.0f, 0, 1);
		audrvVoiceSetMixFactor(&s_audio_driver, 0, 0.0f, 1, 0);
		audrvVoiceSetMixFactor(&s_audio_driver, 0, 1.0f, 1, 1);
	}
	audrvVoiceStart(&s_audio_driver, 0);
	audrvUpdate(&s_audio_driver);

	s_audio_initialized = 1;
	return 0;
}

int16_t *switch_glue_audio_acquire(int32_t *r_index) {
	if (!s_audio_initialized) {
		return NULL;
	}
	for (uint32_t i = 0; i < s_audio_buffer_count; i++) {
		const AudioDriverWaveBufState state = s_audio_wavebufs[i].state;
		if (state == AudioDriverWaveBufState_Free || state == AudioDriverWaveBufState_Done) {
			*r_index = (int32_t)i;
			return (int16_t *)((uint8_t *)s_audio_pool + (size_t)i * s_audio_buffer_bytes);
		}
	}
	// Every buffer is queued: wait for the renderer's next frame (5 ms).
	audrvUpdate(&s_audio_driver);
	audrenWaitFrame();
	return NULL;
}

void switch_glue_audio_submit(int32_t p_index) {
	if (!s_audio_initialized || p_index < 0 || (uint32_t)p_index >= s_audio_buffer_count) {
		return;
	}
	armDCacheFlush((uint8_t *)s_audio_pool + (size_t)p_index * s_audio_buffer_bytes, s_audio_buffer_bytes);
	audrvVoiceAddWaveBuf(&s_audio_driver, 0, &s_audio_wavebufs[p_index]);
	if (!audrvVoiceIsPlaying(&s_audio_driver, 0)) {
		audrvVoiceStart(&s_audio_driver, 0);
	}
	audrvUpdate(&s_audio_driver);
}

void switch_glue_audio_exit(void) {
	if (!s_audio_initialized) {
		return;
	}
	audrvVoiceStop(&s_audio_driver, 0);
	audrvUpdate(&s_audio_driver);
	_audio_release(1);
	s_audio_initialized = 0;
}

void switch_glue_thread_set_priority(int32_t p_priority) {
	svcSetThreadPriority(CUR_THREAD_HANDLE, p_priority);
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
