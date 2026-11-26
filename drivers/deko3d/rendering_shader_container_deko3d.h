/**************************************************************************/
/*  rendering_shader_container_deko3d.h                                   */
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

#include "servers/rendering/rendering_shader_container.h"

// Shader container for deko3d.
//
// The per-stage payload is a baked deko3d shader (`DKSH`) produced on the host at export time (P5), not
// SPIR-V: the Switch has no shader compiler at runtime. `_set_code_from_spirv()` is therefore rejected;
// the code is written directly by the export plugin.
class RenderingShaderContainerDeko3D : public RenderingShaderContainer {
	GDSOFTCLASS(RenderingShaderContainerDeko3D, RenderingShaderContainer);

public:
	static const uint32_t FORMAT_VERSION;

	// Marks a stage payload as a deko3d shader binary.
	static constexpr uint32_t DKSH_MAGIC = 0x48534B44; // "DKSH"
	// Set on a slot by the baker when it promoted a read-only storage buffer to a uniform block.
	static constexpr uint32_t PROMOTED_SLOT_FLAG = 0x10000;

	// deko3d has no descriptor sets: the baker flattens `layout(set, binding)` into one slot space per
	// resource class, and the driver must bind to those same slots.
	struct SlotBinding {
		uint32_t set = 0;
		uint32_t binding = 0;
		uint32_t slot = 0;
	};

	// A texture declared as a combined sampler: the sampler goes into the texture's own slot.
	struct SamplerPair {
		uint32_t texture_set = 0;
		uint32_t texture_binding = 0;
		uint32_t sampler_set = 0;
		uint32_t sampler_binding = 0;
	};

	struct BindingLayout {
		LocalVector<SlotBinding> slots;
		LocalVector<SamplerPair> pairs;

		bool find_slot(uint32_t p_set, uint32_t p_binding, uint32_t &r_slot) const;
	};

	BindingLayout binding_layout;

protected:
	virtual uint32_t _to_bytes_footer_extra_data(uint8_t *p_bytes) const override;
	virtual uint32_t _from_bytes_footer_extra_data(const uint8_t *p_bytes) override;

	virtual uint32_t _format() const override;
	virtual uint32_t _format_version() const override;
	virtual bool _set_code_from_spirv(const ReflectShader &p_shader) override;
	virtual bool _bakes_from_source() const override { return true; }
	virtual bool _set_code_from_source(const String &p_shader_name, const Vector<String> &p_stage_sources) override;

	void _read_binding_layout(const String &p_path);
};

class RenderingShaderContainerFormatDeko3D : public RenderingShaderContainerFormat {
public:
	virtual bool bakes_from_source() const override { return true; }
	virtual Ref<RenderingShaderContainer> create_container() const override;
	virtual ShaderLanguageVersion get_shader_language_version() const override { return SHADER_LANGUAGE_VULKAN_VERSION_1_0; }
	virtual ShaderSpirvVersion get_shader_spirv_version(ShaderStage p_stage) const override { return SHADER_SPIRV_VERSION_1_0; }
};
