/**************************************************************************/
/*  audio_driver_switch.h                                                 */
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

#include "core/os/mutex.h"
#include "core/os/thread.h"
#include "core/templates/safe_refcount.h"
#include "servers/audio/audio_driver.h"

// Stereo output through libnx `audren` (via `switch_glue`), mixed on its own thread.
class AudioDriverSwitch : public AudioDriver {
	static constexpr int MIX_RATE = 48000;
	static constexpr int CHANNELS = 2;
	// Three 1024-frame buffers (~64 ms queued), the configuration the libnx samples and the
	// godot-platform-switch port run without underruns.
	static constexpr int BUFFER_FRAMES = 1024;
	static constexpr int BUFFER_COUNT = 3;

	Thread thread;
	Mutex mutex;
	SafeFlag active;
	SafeFlag exit_thread;
	SafeFlag paused;
	bool initialized = false;

	int32_t *mix_buffer = nullptr;

	static void _thread_func(void *p_user);

public:
	virtual const char *get_name() const override { return "Switch"; }

	virtual Error init() override;
	virtual void start() override;
	virtual int get_mix_rate() const override { return MIX_RATE; }
	virtual SpeakerMode get_speaker_mode() const override { return SPEAKER_MODE_STEREO; }
	virtual float get_latency() override { return float(BUFFER_FRAMES * BUFFER_COUNT) / MIX_RATE; }

	virtual void lock() override { mutex.lock(); }
	virtual void unlock() override { mutex.unlock(); }
	virtual void finish() override;

	// Silence while the application is not in focus.
	void set_paused(bool p_paused);

	~AudioDriverSwitch();
};
