/**************************************************************************/
/*  logger_switch.h                                                       */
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

#include "core/io/logger.h"
#include "core/os/mutex.h"
#include "core/templates/local_vector.h"

#include <cstdio>

// Writes `<app dir>/logs/godot.log` with stdio, so it works before the file system drivers are registered.
//
// A run's log is bounded: `godot.log` keeps its first `HEAD_LIMIT` bytes (boot, arguments, first errors), then
// output rolls through `godot.tail.log` and `godot.tail.old.log`, so the end before a crash is always there. A
// message repeated back to back is counted, not written again (an error counts as one message with its "at:"
// line). At startup the previous run's files move to `logs/history/<start time>[-crashed|-gpu-error]/`, and
// `prune_history()` keeps the newest runs.
class SwitchFileLogger : public Logger {
	static constexpr size_t HEAD_LIMIT = 512 * 1024;
	static constexpr size_t TAIL_LIMIT = 512 * 1024;
	// A repeat streak is summarized at least this often, so a crash in the middle of one still shows it.
	static constexpr uint32_t REPEAT_REPORT_INTERVAL = 1000;
	static constexpr size_t REPEAT_TRACK_LIMIT = 4096;

	Mutex mutex;
	FILE *file = nullptr;
	String dir;
	bool in_tail = false;
	size_t written = 0;

	// An error arrives as several `logv` calls from `Logger::log_error`; they are gathered into one message.
	bool grouping = false;
	LocalVector<char> group;
	LocalVector<char> last_message;
	uint32_t repeats = 0;

	void _archive_previous_run();
	void _write_raw(const char *p_data, size_t p_size);
	void _flush_repeats();
	void _emit(const char *p_data, size_t p_size);

public:
	// Deletes all but the newest `p_keep` runs in `<p_logs_dir>/history` (0 deletes them all).
	static void prune_history(const String &p_logs_dir, int p_keep);

	explicit SwitchFileLogger(const String &p_path);
	virtual void logv(const char *p_format, va_list p_list, bool p_err) override _PRINTF_FORMAT_ATTRIBUTE_2_0;
	virtual void log_error(const char *p_function, const char *p_file, int p_line, const char *p_code, const char *p_rationale, bool p_editor_notify = false, ErrorType p_type = ERR_ERROR, const Vector<Ref<ScriptBacktrace>> &p_script_backtraces = {}) override;
	virtual ~SwitchFileLogger();
};
