/**************************************************************************/
/*  spv2glsl.cpp                                                          */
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

// Tooling for the deko3d backend (see platform/switch/PLAN.md, P1.5 and P5).
//
// Converts shader code stored by Godot's shader baker (SMOL-V, optionally zstd-compressed) into the
// GLSL dialect `uam` accepts, applying the two rewrites the RenderingDevice driver needs: descriptor
// bindings flattened into deko3d's per-stage slots, and specialization constants turned into a
// uniform block at a reserved binding.
//
// usage: spv2glsl <in.smolv|in.spv> <out.glsl> [--report]

#include <thirdparty/misc/smolv.h>

#include "spirv_cross.hpp"
#include "spirv_glsl.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static const uint32_t SMOLV_MAGIC = 0x534D4F4C; // "SMOL"

static const uint32_t PUSH_CONSTANTS_BINDING = 14;
static const uint32_t SPEC_CONSTANTS_BINDING = 15;

static bool load_shader(const char *p_path, std::vector<uint32_t> &r_spirv) {
	FILE *f = fopen(p_path, "rb");
	if (!f) {
		fprintf(stderr, "error: cannot open '%s'\n", p_path);
		return false;
	}

	fseek(f, 0, SEEK_END);
	const long size = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (size <= 0) {
		fprintf(stderr, "error: '%s' is empty\n", p_path);
		fclose(f);
		return false;
	}

	std::vector<uint8_t> bytes;
	bytes.resize(size_t(size));
	const size_t read = fread(bytes.data(), 1, size_t(size), f);
	fclose(f);
	if (read != size_t(size)) {
		fprintf(stderr, "error: cannot read '%s'\n", p_path);
		return false;
	}

	if (size >= 4 && *reinterpret_cast<const uint32_t *>(bytes.data()) == SMOLV_MAGIC) {
		// SMOL-V is a byte stream; `Decode` rounds up to whole words internally.
		const size_t decoded_size = smolv::GetDecodedBufferSize(bytes.data(), bytes.size());
		if (decoded_size == 0) {
			fprintf(stderr, "error: '%s' is not valid SMOL-V\n", p_path);
			return false;
		}
		std::vector<uint8_t> decoded(decoded_size);
		if (!smolv::Decode(bytes.data(), bytes.size(), decoded.data(), decoded.size())) {
			fprintf(stderr, "error: cannot decode SMOL-V '%s'\n", p_path);
			return false;
		}
		r_spirv.resize(decoded_size / 4);
		memcpy(r_spirv.data(), decoded.data(), decoded_size);
		return true;
	}

	if ((size % 4) != 0) {
		fprintf(stderr, "error: '%s' is not SPIR-V (size %ld)\n", p_path, size);
		return false;
	}
	r_spirv.resize(size_t(size) / 4);
	memcpy(r_spirv.data(), bytes.data(), size_t(size));
	return true;
}

struct Slots {
	uint32_t uniform_buffers = 0;
	uint32_t storage_buffers = 0;
	uint32_t textures = 0;
	uint32_t images = 0;
};

// uam has flat, dense per-stage slots and no descriptor sets.
static void flatten(spirv_cross::CompilerGLSL &r_compiler, const spirv_cross::SmallVector<spirv_cross::Resource> &p_resources, uint32_t &r_next, uint32_t p_limit, const char *p_kind) {
	for (const spirv_cross::Resource &resource : p_resources) {
		if (r_next >= p_limit) {
			fprintf(stderr, "error: out of %s slots\n", p_kind);
			continue;
		}
		if (r_compiler.has_decoration(resource.id, spv::DecorationDescriptorSet)) {
			r_compiler.unset_decoration(resource.id, spv::DecorationDescriptorSet);
		}
		r_compiler.set_decoration(resource.id, spv::DecorationBinding, r_next++);
	}
}

// uam has no specialization constants: they become a uniform block the driver fills at bind time.
static std::string rewrite_spec_constants(std::string &r_glsl, int &r_count) {
	std::string block;

	for (size_t i = 0; i < r_glsl.size();) {
		const size_t macro = r_glsl.find("#ifndef SPIRV_CROSS_CONSTANT_ID_", i);
		if (macro == std::string::npos) {
			break;
		}

		const size_t guard_end = r_glsl.find("#endif", macro);
		if (guard_end == std::string::npos) {
			break;
		}
		const size_t decl_begin = r_glsl.find("const ", guard_end);
		const size_t decl_end = r_glsl.find(';', decl_begin);
		if (decl_begin == std::string::npos || decl_end == std::string::npos) {
			break;
		}

		// `const <type> <name> = SPIRV_CROSS_CONSTANT_ID_n;`
		const std::string decl = r_glsl.substr(decl_begin, decl_end - decl_begin);
		const size_t type_begin = strlen("const ");
		const size_t name_begin = decl.find(' ', type_begin) + 1;
		const size_t name_end = decl.find(' ', name_begin);
		if (name_begin == 0 || name_end == std::string::npos) {
			break;
		}

		block += "\t" + decl.substr(type_begin, name_begin - type_begin - 1) + " " + decl.substr(name_begin, name_end - name_begin) + ";\n";
		r_count++;

		size_t erase_end = r_glsl.find('\n', decl_end);
		erase_end = (erase_end == std::string::npos) ? r_glsl.size() : erase_end + 1;
		r_glsl.erase(macro, erase_end - macro);
		i = macro;
	}

	return block;
}

static int convert(const char *p_in, const char *p_out, bool p_report) {
	std::vector<uint32_t> spirv;
	if (!load_shader(p_in, spirv)) {
		return 1;
	}

	spirv_cross::CompilerGLSL compiler(std::move(spirv));

	spirv_cross::CompilerGLSL::Options options;
	options.version = 460;
	options.es = false;
	options.vulkan_semantics = false;
	options.emit_push_constant_as_uniform_buffer = true;
	compiler.set_common_options(options);

	// Godot submits separate images and samplers; deko3d binds a combined texture+sampler handle.
	compiler.build_dummy_sampler_for_combined_images();
	compiler.build_combined_image_samplers();

	Slots slots;
	const spirv_cross::ShaderResources resources = compiler.get_shader_resources();

	flatten(compiler, resources.uniform_buffers, slots.uniform_buffers, PUSH_CONSTANTS_BINDING, "uniform buffer");
	flatten(compiler, resources.storage_buffers, slots.storage_buffers, 16, "storage buffer");
	flatten(compiler, resources.sampled_images, slots.textures, 32, "texture");
	flatten(compiler, resources.separate_images, slots.images, 8, "image");
	flatten(compiler, resources.separate_samplers, slots.textures, 32, "sampler");

	// Push constants are emitted as a uniform buffer but carry no binding decoration in SPIR-V.
	for (const spirv_cross::Resource &resource : resources.push_constant_buffers) {
		if (compiler.has_decoration(resource.id, spv::DecorationDescriptorSet)) {
			compiler.unset_decoration(resource.id, spv::DecorationDescriptorSet);
		}
		compiler.set_decoration(resource.id, spv::DecorationBinding, PUSH_CONSTANTS_BINDING);
	}

	std::string glsl = compiler.compile();

	int spec_count = 0;
	const std::string spec_block = rewrite_spec_constants(glsl, spec_count);
	if (spec_count > 0) {
		std::string block = "layout(std140, binding = " + std::to_string(SPEC_CONSTANTS_BINDING) + ") uniform GodotSpecConstants {\n" + spec_block + "};\n";
		const size_t version_end = glsl.find('\n');
		glsl.insert(version_end + 1, block);
	}

	FILE *out = fopen(p_out, "wb");
	if (!out) {
		fprintf(stderr, "error: cannot write '%s'\n", p_out);
		return 1;
	}
	fwrite(glsl.data(), 1, glsl.size(), out);
	fclose(out);

	if (p_report) {
		printf("%s: ubos=%u ssbos=%u textures=%u images=%u spec_constants=%d\n", p_in,
				slots.uniform_buffers, slots.storage_buffers, slots.textures, slots.images, spec_count);
	}
	return 0;
}

int main(int argc, char **argv) {
	if (argc < 3) {
		fprintf(stderr, "usage: %s <in.smolv|in.spv> <out.glsl> [--report]\n", argv[0]);
		return 2;
	}

	const bool report = argc > 3 && strcmp(argv[3], "--report") == 0;

	try {
		return convert(argv[1], argv[2], report);
	} catch (const std::exception &e) {
		fprintf(stderr, "error: %s\n", e.what());
		return 1;
	}
}
