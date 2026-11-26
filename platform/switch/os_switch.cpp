/**************************************************************************/
/*  os_switch.cpp                                                         */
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

#include "os_switch.h"

#include "core/core_globals.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/os/main_loop.h"
#include "core/os/thread.h"
#include "core/templates/safe_refcount.h"
#include "core/version.h"
#include "display_server_switch.h"
#include "joypad_switch.h"
#include "logger_switch.h"
#include "main/main.h"
#include "servers/display/display_server.h"
#include "switch_glue.h"

#include <cstdio>

static const char *DEFAULT_APP_DIR = "sdmc:/switch/godot";

String OS_Switch::app_dir;

static void _log_dir_contents(const String &p_dir, const char *p_label, int p_max_entries = 32) {
	Ref<DirAccess> dir = DirAccess::open(p_dir);
	if (dir.is_null()) {
		OS::get_singleton()->print("Switch: %s '%s': cannot open.\n", p_label, p_dir.utf8().get_data());
		return;
	}

	const PackedStringArray files = dir->get_files();
	OS::get_singleton()->print("Switch: %s '%s': %d file(s).\n", p_label, p_dir.utf8().get_data(), (int)files.size());
	for (int i = 0; i < files.size() && i < p_max_entries; i++) {
		const int64_t size = switch_glue_file_size(p_dir.path_join(files[i]).utf8().get_data());
		OS::get_singleton()->print("Switch:   %s (%lld bytes)\n", files[i].utf8().get_data(), (long long)size);
	}
}

void OS_Switch::set_app_dir(const String &p_dir) {
	app_dir = p_dir.replace("\\", "/");
	while (app_dir.ends_with("/")) {
		app_dir = app_dir.left(-1);
	}
	if (app_dir.is_empty()) {
		app_dir = DEFAULT_APP_DIR;
	}
}

const String &OS_Switch::get_app_dir() {
	if (app_dir.is_empty()) {
		app_dir = DEFAULT_APP_DIR;
	}
	return app_dir;
}

OS_Switch::OS_Switch() {
	// Registered here and not in `initialize_core()` so that failures during setup are recorded.
	log_file_path = get_app_dir().path_join("logs").path_join("godot.log");

	Vector<Logger *> loggers;
	loggers.push_back(memnew(UnixTerminalLogger));
	loggers.push_back(memnew(SwitchFileLogger(log_file_path)));
	_set_logger(memnew(CompositeLogger(loggers)));

	AudioDriverManager::add_driver(&audio_driver);
}

void OS_Switch::initialize_core() {
	OS_Unix::initialize_core();

	if (!switch_glue_applet_is_normal()) {
		print_line("Switch: running in applet mode, available memory is limited.");
	}

	if (switch_glue_socket_init() != 0) {
		WARN_PRINT("Switch: socket service initialization failed; networking is unavailable.");
	}

	if (switch_glue_input_init() != 0) {
		WARN_PRINT("Switch: hid initialization failed; controllers and touch will not work.");
	} else if (switch_glue_pad_style() == 0) {
		WARN_PRINT("Switch: no controller style is available; buttons will not register.");
	}

	set_cwd(get_app_dir());

	// `print_line()` bypasses the loggers until `CoreGlobals::print_ready` is set, which happens right
	// after `OS::initialize()` returns.
	OS::get_singleton()->print("Switch: %s on %s, %d core(s), applet type %d.\n", get_version().utf8().get_data(), get_processor_name().utf8().get_data(), get_processor_count(), (int)switch_glue_applet_type());

	const String exe_path = get_executable_path();
	const int64_t exe_size = switch_glue_file_size(exe_path.utf8().get_data());
	const String pck_path = exe_path.get_basename() + ".pck";
	const int64_t pck_size = switch_glue_file_size(pck_path.utf8().get_data());

	OS::get_singleton()->print("Switch: nro '%s' (%lld bytes).\n", exe_path.utf8().get_data(), (long long)exe_size);
	if (pck_size >= 0) {
		OS::get_singleton()->print("Switch: pck '%s' (%lld bytes).\n", pck_path.utf8().get_data(), (long long)pck_size);
	} else {
		OS::get_singleton()->print("Switch: no pck at '%s'.\n", pck_path.utf8().get_data());
	}
	OS::get_singleton()->print("Switch: data dir '%s'.\n", get_data_path().utf8().get_data());
	OS::get_singleton()->print("Switch: log file '%s'.\n", log_file_path.utf8().get_data());

	_log_dir_contents(get_app_dir(), "app dir");
}

void OS_Switch::initialize() {
	initialize_core();
}

void OS_Switch::initialize_joypads() {
	joypad = memnew(JoypadSwitch);
	joypad->initialize();
}

void OS_Switch::_set_focus(bool p_in_focus) {
	if (p_in_focus == in_focus) {
		return;
	}
	in_focus = p_in_focus;

	// Out of focus (HOME menu, sleep, an overlay) the pads stop reporting, so releases would be lost.
	audio_driver.set_paused(!p_in_focus);
	if (!p_in_focus && joypad) {
		joypad->release_all();
	}
	DisplayServerSwitch *display_server = Object::cast_to<DisplayServerSwitch>(DisplayServer::get_singleton());
	if (display_server) {
		display_server->send_window_event(p_in_focus ? DisplayServerEnums::WINDOW_EVENT_FOCUS_IN : DisplayServerEnums::WINDOW_EVENT_FOCUS_OUT);
	}
	if (main_loop) {
		main_loop->notification(p_in_focus ? MainLoop::NOTIFICATION_APPLICATION_FOCUS_IN : MainLoop::NOTIFICATION_APPLICATION_FOCUS_OUT);
	}
}

void OS_Switch::set_main_loop(MainLoop *p_main_loop) {
	main_loop = p_main_loop;
}

void OS_Switch::delete_main_loop() {
	if (main_loop) {
		memdelete(main_loop);
		main_loop = nullptr;
	}
}

void OS_Switch::finalize() {
	if (joypad) {
		memdelete(joypad);
		joypad = nullptr;
	}
	switch_glue_input_exit();
	switch_glue_entropy_exit();
	switch_glue_socket_exit();
}

MainLoop *OS_Switch::get_main_loop() const {
	return main_loop;
}

void OS_Switch::run() {
	if (!main_loop) {
		return;
	}

	main_loop->initialize();

	while (true) {
		if (!switch_glue_applet_main_loop()) {
			break;
		}
		_set_focus(switch_glue_applet_in_focus() != 0);
		const uint64_t held = (joypad && in_focus) ? joypad->process() : 0;
		// Plus is the game's Start button; Plus and Minus together leave without the HOME menu.
		if ((held & SWITCH_GLUE_BUTTON_PLUS) && (held & SWITCH_GLUE_BUTTON_MINUS)) {
			print_line("Switch: quit requested (Plus + Minus).");
			break;
		}
		if (DisplayServer::get_singleton()) {
			DisplayServer::get_singleton()->process_events();
		}
		if (Main::iteration()) {
			break;
		}
	}

	// Homebrew launched from a menu that chainloaded us has no parent to return to: exiting lands on
	// the HOME menu. `relaunch_on_exit.txt` (path to the launcher's NRO, or to its folder) asks the
	// loader to start that instead, so quitting returns to the menu the user came from.
	const String relaunch_file = get_app_dir().path_join("relaunch_on_exit.txt");
	if (FileAccess::exists(relaunch_file)) {
		String target = FileAccess::get_file_as_string(relaunch_file).strip_edges();
		if (target.is_empty()) {
			WARN_PRINT("Switch: relaunch_on_exit.txt is empty, exiting to the HOME menu.");
		} else if (switch_glue_is_directory(target.utf8().get_data())) {
			// A folder: pick the NRO inside it, the way the launcher itself is started.
			char found[512];
			if (switch_glue_find_nro_in(target.utf8().get_data(), found, sizeof(found)) == 0) {
				target = String(found);
			}
		}
		// `envSetNextLoad()` does not validate the path: an unknown file still reports success and then
		// the console just goes home, so the target is checked here.
		const int64_t size = switch_glue_file_size(target.utf8().get_data());
		if (size < 0) {
			WARN_PRINT(vformat("Switch: relaunch target '%s' not found, exiting to the HOME menu.", target));
		} else if (switch_glue_set_next_load(target.utf8().get_data()) == 0) {
			print_line(vformat("Switch: relaunching '%s' (%d bytes) on exit.", target, size));
		} else {
			WARN_PRINT(vformat("Switch: cannot chainload '%s' on exit; this loader does not support envSetNextLoad.", target));
		}
	}

	main_loop->finalize();
	print_line("Switch: main loop finalized.");
}

String OS_Switch::get_name() const {
	return "Switch";
}

String OS_Switch::get_distribution_name() const {
	return "Horizon OS";
}

String OS_Switch::get_version() const {
	uint32_t version = switch_glue_hos_version();
	return vformat("%d.%d.%d", (int)((version >> 16) & 0xFF), (int)((version >> 8) & 0xFF), (int)(version & 0xFF));
}

String OS_Switch::get_executable_path() const {
	if (!executable_path.is_empty()) {
		return executable_path;
	}

	// hbmenu may pass the folder instead of the `.nro` path, which would break the resource pack lookup.
	String base = OS::get_executable_path();
	if (base.is_empty()) {
		base = get_app_dir();
	}

	if (!base.to_lower().ends_with(".nro")) {
		char resolved[1024];
		if (switch_glue_find_nro_in(base.utf8().get_data(), resolved, sizeof(resolved))) {
			base = String::utf8(resolved);
		} else {
			base = base.path_join("godot.nro");
		}
	}

	executable_path = base;
	return executable_path;
}

String OS_Switch::get_data_path() const {
	return get_app_dir();
}

String OS_Switch::get_user_data_dir(const String &p_user_dir) const {
	return get_data_path().path_join(p_user_dir);
}

String OS_Switch::get_temp_path() const {
	if (temp_path.is_empty()) {
		temp_path = get_app_dir().path_join("tmp");
	}
	return temp_path;
}

int OS_Switch::get_processor_count() const {
	return (int)switch_glue_core_count();
}

String OS_Switch::get_processor_name() const {
	return "ARM Cortex-A57";
}

uint64_t OS_Switch::get_ticks_usec() const {
	static const uint64_t freq = switch_glue_tick_freq();
	if (freq == 0) {
		return 0;
	}
	const uint64_t tick = switch_glue_tick();
	return (tick / freq) * 1000000ull + ((tick % freq) * 1000000ull) / freq;
}

void OS_Switch::delay_usec(uint32_t p_usec) const {
	switch_glue_sleep_ns((uint64_t)p_usec * 1000ull);
}

Error OS_Switch::get_entropy(uint8_t *r_buffer, int p_bytes) {
	return switch_glue_entropy(r_buffer, (uint32_t)p_bytes) == 0 ? OK : ERR_UNAVAILABLE;
}

Error OS_Switch::execute(const String &p_path, const List<String> &p_arguments, String *r_pipe, int *r_exitcode, bool read_stderr, Mutex *p_pipe_mutex, bool p_open_console) {
	if (r_exitcode) {
		*r_exitcode = -1;
	}
	ERR_FAIL_V_MSG(ERR_UNAVAILABLE, "Switch: executing external processes is not supported.");
}

Error OS_Switch::create_process(const String &p_path, const List<String> &p_arguments, ProcessID *r_child_id, bool p_open_console) {
	if (r_child_id) {
		*r_child_id = -1;
	}
	ERR_FAIL_V_MSG(ERR_UNAVAILABLE, "Switch: creating processes is not supported.");
}

Error OS_Switch::open_dynamic_library(const String &p_path, void *&p_library_handle, GDExtensionData *p_data) {
	p_library_handle = nullptr;
	ERR_FAIL_V_MSG(ERR_UNAVAILABLE, "Switch: dynamic libraries (GDExtension) are not supported.");
}

void OS_Switch::alert(const String &p_alert, const String &p_title) {
	const String message = p_title.is_empty() ? p_alert : vformat("%s: %s", p_title, p_alert);
	fprintf(stderr, "[ALERT] %s\n", message.utf8().get_data());
	switch_glue_debug_print(message.utf8().get_data());
}

bool OS_Switch::_check_internal_feature_support(const String &p_feature) {
	// Not "mobile": several `.mobile` overrides change generated shader code, and deko3d can only use what
	// the editor baked at export. Projects tune the Switch through `.switch` overrides instead.
	return p_feature == "switch";
}

int OS_Switch::run_smoke_test() {
	// `Main::setup()` normally does this; the smoke test skips it, so `print_line()` would bypass the
	// loggers and go to the unreachable debug output instead.
	CoreGlobals::print_ready = true;

	int failures = 0;
	const auto check = [&failures](bool p_ok, const String &p_what) {
		if (p_ok) {
			print_line(vformat("  [ OK ] %s", p_what));
		} else {
			failures++;
			print_line(vformat("  [FAIL] %s", p_what));
		}
	};

	print_line("=== Godot Engine - Nintendo Switch platform smoke test ===");
	print_line(vformat("engine %s (%s)", VERSION_FULL_NAME, VERSION_HASH));
	print_line(vformat("os %s / %s, horizon %s", get_name(), get_processor_name(), get_version()));
	print_line(vformat("applet type %d, core count %d", (int)switch_glue_applet_type(), get_processor_count()));
	print_line(vformat("nro '%s'", get_executable_path()));
	print_line(vformat("app dir '%s'", get_app_dir()));

	const uint64_t t0 = get_ticks_usec();
	delay_usec(2000);
	const uint64_t elapsed = get_ticks_usec() - t0;
	print_line(vformat("timing: delay_usec(2000) measured %d us", (int)elapsed));
	check(elapsed >= 1000 && elapsed <= 200000, "monotonic clock (get_ticks_usec/delay_usec)");

	uint8_t random_bytes[16] = {};
	const Error entropy_error = get_entropy(random_bytes, sizeof(random_bytes));
	uint32_t random_sum = 0;
	for (uint8_t byte : random_bytes) {
		random_sum += byte;
	}
	check(entropy_error == OK && random_sum != 0, "hardware entropy (csrng)");

	const String test_dir = get_data_path().path_join("smoke_test");
	const Error mkdir_error = DirAccess::make_dir_recursive_absolute(test_dir);
	check(mkdir_error == OK && DirAccess::dir_exists_absolute(test_dir), vformat("create directory '%s'", test_dir));

	const String test_file = test_dir.path_join("hello.txt");
	const String payload = "switch-file-roundtrip";
	{
		Ref<FileAccess> file = FileAccess::open(test_file, FileAccess::WRITE);
		check(file.is_valid(), vformat("open '%s' for writing", test_file));
		if (file.is_valid()) {
			file->store_string(payload);
		}
	}
	{
		Ref<FileAccess> file = FileAccess::open(test_file, FileAccess::READ);
		const String read_back = file.is_valid() ? file->get_as_text() : String();
		check(read_back == payload, vformat("read back '%s'", test_file));
	}

	{
		Ref<DirAccess> dir = DirAccess::open(test_dir);
		const PackedStringArray entries = dir.is_valid() ? dir->get_files() : PackedStringArray();
		print_line(vformat("directory listing of '%s': %s", test_dir, String(", ").join(entries)));
		check(dir.is_valid() && entries.has("hello.txt"), "list directory contents");
	}

	{
		static SafeNumeric<int> thread_value;
		thread_value.set(0);

		Thread thread;
		const Thread::ID thread_id = thread.start(
				[](void *p_userdata) {
					static_cast<SafeNumeric<int> *>(p_userdata)->set(42);
				},
				&thread_value);
		if (thread_id != 0) {
			thread.wait_to_finish();
		}
		check(thread_id != 0 && thread_value.get() == 42, "spawn and join a thread");
	}

	if (failures == 0) {
		print_line("=== SMOKE TEST: PASS ===");
		return 0;
	}
	print_line(vformat("=== SMOKE TEST: FAIL (%d check(s)) ===", failures));
	return 1;
}

OS_Switch *OS_Switch::get_singleton() {
	return static_cast<OS_Switch *>(OS::get_singleton());
}
