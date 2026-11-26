/**************************************************************************/
/*  os_switch.h                                                           */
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

#include "audio_driver_switch.h"

#include "drivers/unix/os_unix.h"

class JoypadSwitch;

class OS_Switch : public OS_Unix {
	MainLoop *main_loop = nullptr;

	AudioDriverSwitch audio_driver;
	JoypadSwitch *joypad = nullptr;
	bool in_focus = true;

	void _set_focus(bool p_in_focus);

	mutable String executable_path;
	mutable String temp_path;

	String log_file_path;

	// Folder the running `.nro` lives in. All files written by the engine stay below it.
	static String app_dir;

public:
	static void set_app_dir(const String &p_dir);
	static const String &get_app_dir();

	const String &get_log_file_path() const { return log_file_path; }

protected:
	virtual void initialize_core() override;

public:
	OS_Switch();

	static OS_Switch *get_singleton();

	virtual void initialize() override;
	virtual void initialize_joypads() override;

	virtual void set_main_loop(MainLoop *p_main_loop) override;
	virtual void delete_main_loop() override;

	virtual void finalize() override;

	virtual MainLoop *get_main_loop() const override;

	void run();

	virtual String get_name() const override;
	virtual String get_distribution_name() const override;
	virtual String get_version() const override;

	virtual String get_executable_path() const override;
	virtual String get_user_data_dir(const String &p_user_dir) const override;
	virtual String get_data_path() const override;
	virtual String get_temp_path() const override;

	virtual int get_processor_count() const override;
	virtual String get_processor_name() const override;

	virtual uint64_t get_ticks_usec() const override;
	virtual void delay_usec(uint32_t p_usec) const override;

	virtual Error get_entropy(uint8_t *r_buffer, int p_bytes) override;

	virtual Error execute(const String &p_path, const List<String> &p_arguments, String *r_pipe = nullptr, int *r_exitcode = nullptr, bool read_stderr = false, Mutex *p_pipe_mutex = nullptr, bool p_open_console = false) override;
	virtual Error create_process(const String &p_path, const List<String> &p_arguments, ProcessID *r_child_id = nullptr, bool p_open_console = false) override;
	virtual Error open_dynamic_library(const String &p_path, void *&p_library_handle, GDExtensionData *p_data = nullptr) override;

	virtual void alert(const String &p_alert, const String &p_title = "ALERT!") override;

	virtual bool _check_internal_feature_support(const String &p_feature) override;

	// Platform self-test that needs no project data, see `--switch-smoke-test`.
	int run_smoke_test();
};
