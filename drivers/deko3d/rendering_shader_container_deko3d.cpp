/**************************************************************************/
/*  rendering_shader_container_deko3d.cpp                                 */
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

#include "rendering_shader_container_deko3d.h"

const uint32_t RenderingShaderContainerDeko3D::FORMAT_VERSION = 1;

uint32_t RenderingShaderContainerDeko3D::_format() const {
	return 0x4B454455; // "UDEK"
}

uint32_t RenderingShaderContainerDeko3D::_format_version() const {
	return FORMAT_VERSION;
}

bool RenderingShaderContainerDeko3D::_set_code_from_spirv(const ReflectShader &p_shader) {
	// Reflection came from the SPIR-V; the code itself is produced by `_set_code_from_source()`.
	return true;
}

bool RenderingShaderContainerDeko3D::_set_code_from_source(const String &p_shader_name, const Vector<String> &p_stage_sources) {
	// deko3d shaders come from `uam`, which only runs on a build host, so this is export-only.
	// `platform/switch/tools/dksh_bake.py` does the GLSL rewriting (flat bindings, 460 builtins) and
	// drives `uam`; this method only hands it the sources and reads the results back.
#ifdef TOOLS_ENABLED
	ERR_FAIL_V_MSG(false, "Switch: baking deko3d shaders from source requires the editor.");
#else
	return false;
#endif
}

Ref<RenderingShaderContainer> RenderingShaderContainerFormatDeko3D::create_container() const {
	return memnew(RenderingShaderContainerDeko3D);
}
