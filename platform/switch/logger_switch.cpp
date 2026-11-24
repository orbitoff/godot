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

#include <cstdio>
#include <cstdlib>

SwitchFileLogger::SwitchFileLogger(const String &p_path) {
	const String path = p_path.replace("\\", "/");
	const String dir = path.get_base_dir();
	switch_glue_ensure_dir(dir.utf8().get_data());

	const String previous = path.get_basename() + ".prev.log";
	remove(previous.utf8().get_data());
	rename(path.utf8().get_data(), previous.utf8().get_data());

	file = fopen(path.utf8().get_data(), "w");
}

void SwitchFileLogger::logv(const char *p_format, va_list p_list, bool p_err) {
	if (file == nullptr) {
		return;
	}

	char stack_buffer[1024];
	va_list copy;
	va_copy(copy, p_list);
	const int needed = vsnprintf(stack_buffer, sizeof(stack_buffer), p_format, copy);
	va_end(copy);

	if (needed < 0) {
		return;
	}

	if ((size_t)needed < sizeof(stack_buffer)) {
		fwrite(stack_buffer, 1, (size_t)needed, file);
	} else {
		char *heap_buffer = (char *)malloc((size_t)needed + 1);
		if (heap_buffer != nullptr) {
			vsnprintf(heap_buffer, (size_t)needed + 1, p_format, p_list);
			fwrite(heap_buffer, 1, (size_t)needed, file);
			free(heap_buffer);
		}
	}

	// Flush per message: homebrew can be terminated without warning.
	fflush(file);
}

SwitchFileLogger::~SwitchFileLogger() {
	if (file != nullptr) {
		fflush(file);
		fclose(file);
		file = nullptr;
	}
}
