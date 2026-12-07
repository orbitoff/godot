/**************************************************************************/
/*  godot_switch.cpp                                                      */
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
#include "logger_switch.h"
#include "os_switch.h"
#include "switch_glue.h"

#include "core/profiling/profiling.h"
#include "core/version.h"
#include "main/main.h"

#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// Identifies the running binary; every build produces a `.nro` of the same size.
#include "switch_build_stamp.h"

static String _app_dir_from_argv(int p_argc, char *p_argv[]) {
	if (p_argc < 1 || p_argv[0] == nullptr || p_argv[0][0] == '\0') {
		return String();
	}

	String path = String::utf8(p_argv[0]).replace("\\", "/");
	if (path.to_lower().ends_with(".nro")) {
		path = path.get_base_dir();
	}
	if (path.is_empty() || path == "." || path == "..") {
		return String();
	}
	return path;
}

// hbmenu passes no arguments, so testing arguments can be put in `<app dir>/args.txt`.
static int _merge_sd_args(const String &p_dir, int p_argc, char *p_argv[], char ***r_argv) {
	*r_argv = p_argv;

	FILE *file = fopen(p_dir.path_join("args.txt").utf8().get_data(), "rb");
	if (file == nullptr) {
		return p_argc;
	}

	// Kept alive for the process lifetime: the tokens are handed to `Main::setup()`.
	static char buffer[4096];
	const size_t length = fread(buffer, 1, sizeof(buffer) - 1, file);
	fclose(file);
	buffer[length] = '\0';

	char *tokens[128];
	int token_count = 0;
	char *cursor = buffer;
	while (*cursor != '\0' && token_count < 128) {
		while (*cursor == ' ' || *cursor == '\t' || *cursor == '\r' || *cursor == '\n') {
			cursor++;
		}
		if (*cursor == '\0') {
			break;
		}
		tokens[token_count++] = cursor;
		while (*cursor != '\0' && *cursor != ' ' && *cursor != '\t' && *cursor != '\r' && *cursor != '\n') {
			cursor++;
		}
		if (*cursor != '\0') {
			*cursor = '\0';
			cursor++;
		}
	}

	if (token_count == 0) {
		return p_argc;
	}

	char **merged = (char **)malloc(sizeof(char *) * (size_t)(p_argc + token_count + 1));
	ERR_FAIL_NULL_V_MSG(merged, p_argc, "Out of memory while reading args.txt.");
	for (int i = 0; i < p_argc; i++) {
		merged[i] = p_argv[i];
	}
	for (int i = 0; i < token_count; i++) {
		merged[p_argc + i] = tokens[i];
	}
	merged[p_argc + token_count] = nullptr;

	*r_argv = merged;
	return p_argc + token_count;
}

static bool _smoke_test_requested(const String &p_dir, int p_argc, char *p_argv[]) {
	for (int i = 1; i < p_argc; i++) {
		if (strcmp(p_argv[i], "--switch-smoke-test") == 0) {
			return true;
		}
	}

	FILE *marker = fopen(p_dir.path_join("smoke_test").utf8().get_data(), "rb");
	if (marker == nullptr) {
		return false;
	}
	fclose(marker);
	return true;
}

// Godot only reports "Invalid project path specified", which hides whether the folder or the
// `project.godot` is missing. Report what the paths from the command line actually point at.
static void _report_path_args(OS_Switch &r_os, int p_argc, char *p_argv[]) {
	for (int i = 1; i + 1 < p_argc; i++) {
		if (strcmp(p_argv[i], "--path") == 0) {
			const String path = String::utf8(p_argv[i + 1]).replace("\\", "/");
			const String project_file = path.path_join("project.godot");
			const bool is_dir = switch_glue_is_directory(path.utf8().get_data()) != 0;
			const bool has_project = switch_glue_file_size(project_file.utf8().get_data()) >= 0;
			r_os.print("Switch: --path '%s': dir=%d, project.godot=%d.\n", path.utf8().get_data(), (int)is_dir, (int)has_project);
			if (!is_dir || !has_project) {
				r_os.print("Switch: put the project files next to the .nro in '%s', or fix --path in args.txt.\n", OS_Switch::get_app_dir().utf8().get_data());
			}
		} else if (strcmp(p_argv[i], "--main-pack") == 0) {
			const int64_t size = switch_glue_file_size(p_argv[i + 1]);
			r_os.print("Switch: --main-pack '%s': %lld bytes.\n", p_argv[i + 1], (long long)size);
		}
	}
}

int main(int argc, char *argv[]) {
	const String app_dir = _app_dir_from_argv(argc, argv);
	OS_Switch::set_app_dir(app_dir);

	char previous_build[64] = "";
	char now[32] = "";
	switch_glue_read_boot_build(OS_Switch::get_app_dir().utf8().get_data(), previous_build, sizeof(previous_build));
	switch_glue_now_string(now, sizeof(now));

	// Written with plain stdio before anything else, so runs that die during startup are recorded.
	switch_glue_write_boot_stamp(OS_Switch::get_app_dir().utf8().get_data(), SWITCH_PLATFORM_BUILD, argc, argv);

	switch_glue_socket_init();
	switch_glue_nxlink_connect();

	godot_init_profiler();

	DisplayServerSwitch::register_switch_driver();

	OS_Switch os;

	const int loader_argc = argc;
	argc = _merge_sd_args(OS_Switch::get_app_dir(), argc, argv, &argv);

	os.print("Switch: run at %s, build %s.\n", now, SWITCH_PLATFORM_BUILD);
	if (previous_build[0] != '\0') {
		os.print("Switch: previous boot ran build %s.\n", previous_build);
	}
	os.print("Switch: booting Godot %s (%s), argc=%d (loader passed %d).\n", VERSION_FULL_NAME, VERSION_HASH, argc, loader_argc);
	for (int i = 1; i < argc; i++) {
		os.print("Switch: arg[%d] = '%s'\n", i, argv[i]);
	}
	_report_path_args(os, argc, argv);

	// Earlier runs' logs live in `logs/history` (see SwitchFileLogger); keep the newest ones.
	int log_history = 20;
	for (int i = 1; i < argc; i++) {
		if (strncmp(argv[i], "--switch-log-history=", 21) == 0) {
			log_history = MAX(atoi(argv[i] + 21), 0);
		}
	}
	SwitchFileLogger::prune_history(OS_Switch::get_app_dir().path_join("logs"), log_history);
	os.print("Switch: earlier runs' logs: logs/history, newest %d kept (--switch-log-history=N).\n", log_history);

	if (_smoke_test_requested(OS_Switch::get_app_dir(), argc, argv)) {
		os.initialize();
		const int status = os.run_smoke_test();
		os.print("Switch: smoke test finished with status %d.\n", status);
		os.finalize();
		switch_glue_socket_exit();
		return status;
	}

	setlocale(LC_CTYPE, "");

	// We must override main when testing is enabled.
	TEST_MAIN_OVERRIDE

	Error err = Main::setup(argv[0], argc - 1, argc > 1 ? &argv[1] : nullptr);

	if (err != OK) {
		os.print("Switch: Main::setup failed, exiting.\n");
		switch_glue_socket_exit();
		if (err == ERR_HELP) { // Returned by --help and --version, so success.
			return EXIT_SUCCESS;
		}
		return EXIT_FAILURE;
	}

	if (Main::start() == EXIT_SUCCESS) {
		os.run();
	} else {
		os.set_exit_code(EXIT_FAILURE);
	}
	Main::cleanup();

	const int exit_code = os.get_exit_code();
	os.print("Switch: engine exited with code %d.\n", exit_code);

	godot_cleanup_profiler();

	switch_glue_socket_exit();

	return exit_code;
}
