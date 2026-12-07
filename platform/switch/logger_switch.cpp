/**************************************************************************/
/*  logger_switch.cpp                                                     */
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

#include "logger_switch.h"

#include "switch_glue.h"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>

namespace {

bool path_exists(const String &p_path) {
	struct stat st;
	return stat(p_path.utf8().get_data(), &st) == 0;
}

// The last `p_bytes` of a file, NUL-terminated (raw bytes: no String conversion while the logger is being set up).
LocalVector<char> read_file_end(const String &p_path, long p_bytes) {
	LocalVector<char> data;
	FILE *file = fopen(p_path.utf8().get_data(), "rb");
	if (file == nullptr) {
		data.push_back(0);
		return data;
	}
	fseek(file, 0, SEEK_END);
	const long size = ftell(file);
	const long start = size > p_bytes ? size - p_bytes : 0;
	fseek(file, start, SEEK_SET);
	data.resize(size - start + 1);
	const size_t read = fread(data.ptr(), 1, size - start, file);
	data[read] = 0;
	fclose(file);
	return data;
}

// "Switch: run at 2026-11-26 19:20:12, ..." on a log's first line becomes "2026-11-26_19-20-12".
String run_name(const String &p_head_path) {
	FILE *file = fopen(p_head_path.utf8().get_data(), "rb");
	char line[160] = {};
	if (file != nullptr) {
		const size_t read = fread(line, 1, sizeof(line) - 1, file);
		line[read] = 0;
		fclose(file);
	}
	const char *stamp = strstr(line, "run at ");
	if (stamp == nullptr || strlen(stamp) < 7 + 19) {
		return "unknown-start";
	}
	char name[20] = {};
	memcpy(name, stamp + 7, 19);
	for (char &c : name) {
		if (c == ' ') {
			c = '_';
		} else if (c == ':') {
			c = '-';
		}
	}
	return String(name);
}

void remove_tree(const String &p_dir) {
	DIR *dir = opendir(p_dir.utf8().get_data());
	if (dir == nullptr) {
		return;
	}
	while (struct dirent *entry = readdir(dir)) {
		if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0) {
			unlink(p_dir.path_join(entry->d_name).utf8().get_data());
		}
	}
	closedir(dir);
	rmdir(p_dir.utf8().get_data());
}

} // namespace

void SwitchFileLogger::_archive_previous_run() {
	const String head = dir.path_join("godot.log");
	const String tail = dir.path_join("godot.tail.log");
	const String tail_old = dir.path_join("godot.tail.old.log");
	remove(dir.path_join("godot.prev.log").utf8().get_data()); // Superseded by the history.
	if (!path_exists(head)) {
		remove(tail.utf8().get_data());
		remove(tail_old.utf8().get_data());
		return;
	}

	// How the run ended, from its last output. Closing a game from the HOME menu also counts as "crashed": the
	// process is ended without returning from main.
	const LocalVector<char> end = read_file_end(path_exists(tail) ? tail : head, 64 * 1024);
	const bool exited = strstr(end.ptr(), "Switch: engine exited with code") != nullptr;
	const bool gpu_error = strstr(end.ptr(), "GPU work is no longer submitted") != nullptr || strstr(end.ptr(), "Switch: GPU fault at") != nullptr;

	String name = run_name(head);
	if (gpu_error) {
		name += "-gpu-error";
	}
	if (!exited) {
		name += "-crashed";
	}
	const String history = dir.path_join("history");
	switch_glue_ensure_dir(history.utf8().get_data());
	String target = history.path_join(name);
	for (int i = 2; path_exists(target); i++) {
		target = history.path_join(name + "-" + itos(i));
	}
	switch_glue_ensure_dir(target.utf8().get_data());
	const String files[] = { head, tail, tail_old };
	for (const String &file_path : files) {
		if (path_exists(file_path)) {
			rename(file_path.utf8().get_data(), target.path_join(file_path.get_file()).utf8().get_data());
		}
	}
}

void SwitchFileLogger::prune_history(const String &p_logs_dir, int p_keep) {
	const String history = p_logs_dir.path_join("history");
	DIR *dir = opendir(history.utf8().get_data());
	if (dir == nullptr) {
		return;
	}
	LocalVector<String> runs;
	while (struct dirent *entry = readdir(dir)) {
		if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0) {
			runs.push_back(String::utf8(entry->d_name));
		}
	}
	closedir(dir);
	// Names start with the run's start time, so they sort oldest first.
	runs.sort();
	const int excess = (int)runs.size() - MAX(p_keep, 0);
	for (int i = 0; i < excess; i++) {
		remove_tree(history.path_join(runs[i]));
	}
}

SwitchFileLogger::SwitchFileLogger(const String &p_path) {
	const String path = p_path.replace("\\", "/");
	dir = path.get_base_dir();
	switch_glue_ensure_dir(dir.utf8().get_data());
	_archive_previous_run();
	file = fopen(path.utf8().get_data(), "w");
}

void SwitchFileLogger::_write_raw(const char *p_data, size_t p_size) {
	if (file == nullptr) {
		return;
	}
	if (written > 0 && written + p_size > (in_tail ? TAIL_LIMIT : HEAD_LIMIT)) {
		// Roll over: the head stays as it is, the tail alternates between two files.
		const String tail = dir.path_join("godot.tail.log");
		const String tail_old = dir.path_join("godot.tail.old.log");
		if (!in_tail) {
			static const char note[] = "Switch: the log continues in godot.tail.log (godot.tail.old.log holds the part before it).\n";
			fwrite(note, 1, sizeof(note) - 1, file);
		}
		fclose(file);
		if (in_tail) {
			remove(tail_old.utf8().get_data());
			rename(tail.utf8().get_data(), tail_old.utf8().get_data());
		}
		file = fopen(tail.utf8().get_data(), "w");
		in_tail = true;
		written = 0;
		if (file == nullptr) {
			return;
		}
		static const char continued[] = "Switch: log continued; the run's start is in godot.log, the output before this in godot.tail.old.log.\n";
		fwrite(continued, 1, sizeof(continued) - 1, file);
		written += sizeof(continued) - 1;
	}
	fwrite(p_data, 1, p_size, file);
	written += p_size;
	// Flush per message: homebrew can be terminated without warning.
	fflush(file);
}

void SwitchFileLogger::_flush_repeats() {
	if (repeats == 0) {
		return;
	}
	char line[96];
	const int size = snprintf(line, sizeof(line), "   [previous message repeated %u more time%s]\n", repeats, repeats == 1 ? "" : "s");
	repeats = 0;
	if (size > 0) {
		_write_raw(line, (size_t)size);
	}
}

void SwitchFileLogger::_emit(const char *p_data, size_t p_size) {
	bool blank = true;
	for (size_t i = 0; i < p_size && blank; i++) {
		blank = p_data[i] == '\n' || p_data[i] == ' ' || p_data[i] == '\r' || p_data[i] == '\t';
	}
	if (!blank && p_size <= REPEAT_TRACK_LIMIT && p_size == last_message.size() && memcmp(p_data, last_message.ptr(), p_size) == 0) {
		repeats++;
		if (repeats >= REPEAT_REPORT_INTERVAL) {
			_flush_repeats();
		}
		return;
	}
	_flush_repeats();
	_write_raw(p_data, p_size);
	if (!blank && p_size <= REPEAT_TRACK_LIMIT) {
		last_message.resize(p_size);
		memcpy(last_message.ptr(), p_data, p_size);
	} else {
		last_message.clear();
	}
}

void SwitchFileLogger::logv(const char *p_format, va_list p_list, bool p_err) {
	char stack_buffer[1024];
	va_list copy;
	va_copy(copy, p_list);
	const int needed = vsnprintf(stack_buffer, sizeof(stack_buffer), p_format, copy);
	va_end(copy);
	if (needed < 0) {
		return;
	}

	char *data = stack_buffer;
	char *heap_buffer = nullptr;
	if ((size_t)needed >= sizeof(stack_buffer)) {
		heap_buffer = (char *)malloc((size_t)needed + 1);
		if (heap_buffer == nullptr) {
			return;
		}
		vsnprintf(heap_buffer, (size_t)needed + 1, p_format, p_list);
		data = heap_buffer;
	}

	{
		MutexLock lock(mutex);
		if (grouping) {
			const uint32_t start = group.size();
			group.resize(start + (uint32_t)needed);
			memcpy(group.ptr() + start, data, (size_t)needed);
		} else {
			_emit(data, (size_t)needed);
		}
	}
	free(heap_buffer);
}

void SwitchFileLogger::log_error(const char *p_function, const char *p_file, int p_line, const char *p_code, const char *p_rationale, bool p_editor_notify, ErrorType p_type, const Vector<Ref<ScriptBacktrace>> &p_script_backtraces) {
	// `Logger::log_error` writes an error as several `logv` calls; gathered, a repeated error is one repeated message.
	MutexLock lock(mutex);
	grouping = true;
	group.clear();
	Logger::log_error(p_function, p_file, p_line, p_code, p_rationale, p_editor_notify, p_type, p_script_backtraces);
	grouping = false;
	if (!group.is_empty()) {
		_emit(group.ptr(), group.size());
	}
}

SwitchFileLogger::~SwitchFileLogger() {
	MutexLock lock(mutex);
	_flush_repeats();
	if (file != nullptr) {
		fflush(file);
		fclose(file);
		file = nullptr;
	}
}
