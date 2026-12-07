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

#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/os/os.h"

const uint32_t RenderingShaderContainerDeko3D::FORMAT_VERSION = 1;

uint32_t RenderingShaderContainerDeko3D::_format() const {
	return 0x4B454455; // "UDEK"
}

uint32_t RenderingShaderContainerDeko3D::_format_version() const {
	return FORMAT_VERSION;
}

bool RenderingShaderContainerDeko3D::_set_code_from_spirv(const ReflectShader &p_shader) {
	// The code itself is produced by `_set_code_from_source()`; this only records which stages exist, so
	// that the baked payloads can be matched to them.
	const LocalVector<ReflectShaderStage> &p_spirv = p_shader.shader_stages;
	shaders.resize(p_spirv.size());
	for (uint64_t i = 0; i < p_spirv.size(); i++) {
		shaders.ptrw()[i].shader_stage = p_spirv[i].shader_stage;
	}
	return true;
}

bool RenderingShaderContainerDeko3D::_set_code_from_source(const String &p_shader_name, const Vector<String> &p_stage_sources) {
	// deko3d shaders are produced by `uam`, which only runs on a build host, so this is export-only.
	// `platform/switch/tools/dksh_bake.py` performs the GLSL rewriting (flat bindings, 460 builtins) and
	// drives `uam`; this method only hands it the sources and reads the results back.
#ifndef TOOLS_ENABLED
	ERR_FAIL_V_MSG(false, "Switch: deko3d shaders must be baked at export time.");
#else

	const String tool_path = OS::get_singleton()->get_environment("GODOT_SWITCH_BAKE_TOOL");
	ERR_FAIL_COND_V_MSG(tool_path.is_empty(), false,
			"Switch: set GODOT_SWITCH_BAKE_TOOL to platform/switch/tools/dksh_bake.py to bake deko3d shaders.");

	const String devkitpro = OS::get_singleton()->get_environment("DEVKITPRO");
	ERR_FAIL_COND_V_MSG(devkitpro.is_empty(), false, "Switch: DEVKITPRO is not set, cannot find `uam`.");
	#ifdef WINDOWS_ENABLED
	const String uam_path = devkitpro.path_join("tools/bin/uam.exe");
#else
	const String uam_path = devkitpro.path_join("tools/bin/uam");
#endif

	const String work_dir = OS::get_singleton()->get_cache_path().path_join("dksh_bake");
	Ref<DirAccess> dir = DirAccess::create_for_path(work_dir);
	ERR_FAIL_COND_V(dir.is_null(), false);
	if (!dir->dir_exists(work_dir)) {
		ERR_FAIL_COND_V(dir->make_dir_recursive(work_dir) != OK, false);
	}
	dir->change_dir(work_dir);

	// Index order of `p_stage_sources` follows the RenderingDevice stage order.
	static const char *stage_names[] = { "vert", "frag", "tesc", "tese", "comp" }; // codespell:ignore tese
	static const RDC::ShaderStage stage_ids[] = {
		RDC::SHADER_STAGE_VERTEX, RDC::SHADER_STAGE_FRAGMENT, RDC::SHADER_STAGE_TESSELATION_CONTROL,
		RDC::SHADER_STAGE_TESSELATION_EVALUATION, RDC::SHADER_STAGE_COMPUTE
	};

	// The baker runs variants in parallel, so every call needs its own file names.
	static SafeNumeric<uint32_t> bake_counter;
	const String prefix = p_shader_name.validate_filename() + "_" + itos(bake_counter.increment());

	Array stages;
	Vector<RDC::ShaderStage> baked_stages;
	Vector<String> output_paths;

	for (int i = 0; i < p_stage_sources.size() && i < 5; i++) {
		if (p_stage_sources[i].is_empty()) {
			continue;
		}

		const String input_path = work_dir.path_join(vformat("%s_%s.glsl", prefix, stage_names[i]));
		const String output_path = work_dir.path_join(vformat("%s_%s.dksh", prefix, stage_names[i]));

		Ref<FileAccess> file = FileAccess::open(input_path, FileAccess::WRITE);
		ERR_FAIL_COND_V(file.is_null(), false);
		file->store_string(p_stage_sources[i]);

		Dictionary entry;
		entry["stage"] = stage_names[i];
		entry["in"] = input_path.replace("\\", "/");
		entry["out"] = output_path.replace("\\", "/");
		stages.push_back(entry);

		baked_stages.push_back(stage_ids[i]);
		output_paths.push_back(output_path);
	}

	ERR_FAIL_COND_V_MSG(stages.is_empty(), false, "Switch: shader has no stages to bake.");

	Dictionary manifest;
	manifest["uam"] = uam_path.replace("\\", "/");
	manifest["stages"] = stages;

	const String manifest_path = work_dir.path_join(prefix + ".json");
	{
		Ref<FileAccess> file = FileAccess::open(manifest_path, FileAccess::WRITE);
		ERR_FAIL_COND_V(file.is_null(), false);
		file->store_string(JSON::stringify(manifest));
	}

	List<String> arguments;
	arguments.push_back(tool_path);
	arguments.push_back(manifest_path);

	// The baker runs many variants in parallel, and spawning that many children can fail transiently
	// (`create_process` returns ERR_CANT_FORK). Retry before giving up: a lost variant cannot be filled
	// in at runtime, so a single failure means a missing pipeline on the console.
	int exit_code = -1;
	String output;
	Error exec_error = OK;
	for (int attempt = 0; attempt < 4; attempt++) {
		exit_code = -1;
		output = String();
		exec_error = OS::get_singleton()->execute("python", arguments, &output, &exit_code, true);
		if (exec_error == OK) {
			break;
		}
		OS::get_singleton()->delay_usec(100000);
	}
	ERR_FAIL_COND_V_MSG(exec_error != OK, false, "Switch: could not run the deko3d shader baker (is `python` in PATH?).");
	if (exit_code != 0) {
		ERR_PRINT(output);
		ERR_FAIL_V_MSG(false, vformat("Switch: baking '%s' failed.", p_shader_name));
	}
	if (!output.strip_edges().is_empty()) {
		// The baker reports shaders it cannot make correct (see `INTEGER_DIVISION_RULES`) without failing them.
		WARN_PRINT(vformat("Switch: baking '%s': %s", p_shader_name, output.strip_edges()));
	}

	for (int i = 0; i < output_paths.size(); i++) {
		Ref<FileAccess> file = FileAccess::open(output_paths[i], FileAccess::READ);
		ERR_FAIL_COND_V_MSG(file.is_null(), false, vformat("Switch: baker produced no output for '%s'.", p_shader_name));
		const Vector<uint8_t> bytes = file->get_buffer(file->get_length());

		ERR_FAIL_COND_V_MSG(bytes.size() < 8 || memcmp(bytes.ptr(), &DKSH_MAGIC, 4) != 0, false,
				vformat("Switch: baked stage for '%s' is not a deko3d shader.", p_shader_name));

		_read_binding_layout(output_paths[i] + ".map.json");

		bool stored = false;
		for (Shader &shader : shaders) {
			if (shader.shader_stage != baked_stages[i] || !shader.code_compressed_bytes.is_empty()) {
				continue;
			}
			shader.code_compressed_bytes = bytes;
			shader.code_compression_flags = 0;
			shader.code_decompressed_size = bytes.size();
			stored = true;
			break;
		}
		if (!stored) {
			String have;
			for (const Shader &shader : shaders) {
				have += itos((int)shader.shader_stage) + ",";
			}
			ERR_FAIL_V_MSG(false, vformat("Switch: reflection has no stage matching the baked code (want %d, have %s).", (int)baked_stages[i], have));
		}
	}

	return true;
#endif
}

bool RenderingShaderContainerDeko3D::BindingLayout::find_slot(uint32_t p_set, uint32_t p_binding, uint32_t &r_slot) const {
	for (const SlotBinding &binding : slots) {
		if (binding.set == p_set && binding.binding == p_binding) {
			r_slot = binding.slot;
			return true;
		}
	}
	return false;
}

void RenderingShaderContainerDeko3D::_read_binding_layout(const String &p_path) {
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ);
	if (file.is_null()) {
		ERR_PRINT(vformat("Switch: the shader baker left no binding map at '%s'.", p_path));
		return;
	}

	const Variant parsed = JSON::parse_string(file->get_as_text());
	ERR_FAIL_COND_MSG(parsed.get_type() != Variant::DICTIONARY, vformat("Switch: unreadable binding map at '%s'.", p_path));
	const Dictionary map = parsed;

	for (const KeyValue<Variant, Variant> &entry : map) {
		// "<set>:<binding>" -> flat slot; the other keys carry the sampler pairs.
		const String key = entry.key;
		const int colon = key.find(":");
		if (colon <= 0) {
			continue;
		}
		SlotBinding binding;
		binding.set = key.substr(0, colon).to_int();
		binding.binding = key.substr(colon + 1).to_int();
		binding.slot = entry.value;

		bool known = false;
		for (const SlotBinding &existing : binding_layout.slots) {
			if (existing.set == binding.set && existing.binding == binding.binding) {
				ERR_CONTINUE_MSG(existing.slot != binding.slot,
						vformat("Switch: binding (set %d, binding %d) maps to slots %d and %d.", binding.set, binding.binding, existing.slot, binding.slot));
				known = true;
				break;
			}
		}
		if (!known) {
			binding_layout.slots.push_back(binding);
		}
	}

	const Array pairs = map.get("pairs", Array());
	for (uint32_t i = 0; i < pairs.size(); i++) {
		const Dictionary pair = pairs[i];
		SamplerPair entry;
		entry.texture_set = pair.get("texture_set", 0);
		entry.texture_binding = pair.get("texture_binding", 0);
		entry.sampler_set = pair.get("sampler_set", 0);
		entry.sampler_binding = pair.get("sampler_binding", 0);
		binding_layout.pairs.push_back(entry);
	}
}

uint32_t RenderingShaderContainerDeko3D::_to_bytes_footer_extra_data(uint8_t *p_bytes) const {
	// Layout: uint32 slot_count, uint32 pair_count, then the entries.
	const uint32_t total = 2 * sizeof(uint32_t) +
			(uint32_t)binding_layout.slots.size() * sizeof(SlotBinding) +
			(uint32_t)binding_layout.pairs.size() * sizeof(SamplerPair);
	if (p_bytes == nullptr) {
		return total;
	}

	uint8_t *cursor = p_bytes;
	const uint32_t slot_count = (uint32_t)binding_layout.slots.size();
	const uint32_t pair_count = (uint32_t)binding_layout.pairs.size();
	memcpy(cursor, &slot_count, sizeof(uint32_t));
	cursor += sizeof(uint32_t);
	memcpy(cursor, &pair_count, sizeof(uint32_t));
	cursor += sizeof(uint32_t);
	for (const SlotBinding &binding : binding_layout.slots) {
		memcpy(cursor, &binding, sizeof(SlotBinding));
		cursor += sizeof(SlotBinding);
	}
	for (const SamplerPair &pair : binding_layout.pairs) {
		memcpy(cursor, &pair, sizeof(SamplerPair));
		cursor += sizeof(SamplerPair);
	}
	return total;
}

uint32_t RenderingShaderContainerDeko3D::_from_bytes_footer_extra_data(const uint8_t *p_bytes) {
	const uint8_t *cursor = p_bytes;
	uint32_t slot_count = 0;
	uint32_t pair_count = 0;
	memcpy(&slot_count, cursor, sizeof(uint32_t));
	cursor += sizeof(uint32_t);
	memcpy(&pair_count, cursor, sizeof(uint32_t));
	cursor += sizeof(uint32_t);

	binding_layout.slots.resize(slot_count);
	binding_layout.pairs.resize(pair_count);
	for (uint32_t i = 0; i < slot_count; i++) {
		memcpy(&binding_layout.slots[i], cursor, sizeof(SlotBinding));
		cursor += sizeof(SlotBinding);
	}
	for (uint32_t i = 0; i < pair_count; i++) {
		memcpy(&binding_layout.pairs[i], cursor, sizeof(SamplerPair));
		cursor += sizeof(SamplerPair);
	}
	return 2 * sizeof(uint32_t) + slot_count * sizeof(SlotBinding) + pair_count * sizeof(SamplerPair);
}

Ref<RenderingShaderContainer> RenderingShaderContainerFormatDeko3D::create_container() const {
	return memnew(RenderingShaderContainerDeko3D);
}
