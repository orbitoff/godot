/**************************************************************************/
/*  audio_driver_switch.cpp                                               */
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

#include "audio_driver_switch.h"

#include "switch_glue.h"

Error AudioDriverSwitch::init() {
	const int32_t err = switch_glue_audio_init(MIX_RATE, CHANNELS, BUFFER_FRAMES, BUFFER_COUNT);
	ERR_FAIL_COND_V_MSG(err != 0, ERR_CANT_OPEN, vformat("Switch: audio renderer initialization failed (%d).", err));
	initialized = true;

	mix_buffer = memnew_arr(int32_t, BUFFER_FRAMES * CHANNELS);
	exit_thread.clear();
	thread.start(AudioDriverSwitch::_thread_func, this);
	return OK;
}

void AudioDriverSwitch::_thread_func(void *p_user) {
	AudioDriverSwitch *ad = static_cast<AudioDriverSwitch *>(p_user);
	// Just above the main thread (0x2C), so a busy frame cannot starve the mix.
	switch_glue_thread_set_priority(0x2B);

	while (!ad->exit_thread.is_set()) {
		int32_t index = -1;
		int16_t *out = switch_glue_audio_acquire(&index);
		if (out == nullptr) {
			continue;
		}

		if (ad->active.is_set() && !ad->paused.is_set()) {
			ad->lock();
			ad->start_counting_ticks();
			ad->audio_server_process(BUFFER_FRAMES, ad->mix_buffer);
			ad->stop_counting_ticks();
			ad->unlock();
			for (int i = 0; i < BUFFER_FRAMES * CHANNELS; i++) {
				out[i] = int16_t(ad->mix_buffer[i] >> 16);
			}
		} else {
			memset(out, 0, BUFFER_FRAMES * CHANNELS * sizeof(int16_t));
		}
		switch_glue_audio_submit(index);
	}
}

void AudioDriverSwitch::start() {
	active.set();
}

void AudioDriverSwitch::set_paused(bool p_paused) {
	if (p_paused) {
		paused.set();
	} else {
		paused.clear();
	}
}

void AudioDriverSwitch::finish() {
	exit_thread.set();
	if (thread.is_started()) {
		thread.wait_to_finish();
	}
	active.clear();
	if (initialized) {
		switch_glue_audio_exit();
		initialized = false;
	}
	if (mix_buffer != nullptr) {
		memdelete_arr(mix_buffer);
		mix_buffer = nullptr;
	}
}

AudioDriverSwitch::~AudioDriverSwitch() {
	finish();
}
