/**************************************************************************/
/*  export_plugin.cpp                                                     */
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

#include "export_plugin.h"

#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/os/os.h"
#include "editor/export/editor_export.h"
#include "editor/editor_node.h"
#include "editor/themes/editor_scale.h"
#include "modules/svg/image_loader_svg.h"
#include "scene/resources/image_texture.h"

#include "logo_svg.gen.h"

String EditorExportPlatformSwitch::get_name() const {
	return "Nintendo Switch";
}

String EditorExportPlatformSwitch::get_os_name() const {
	return "Switch";
}

Ref<Texture2D> EditorExportPlatformSwitch::get_logo() const {
	return logo;
}

String EditorExportPlatformSwitch::_get_devkitpro_path(const Ref<EditorExportPreset> &p_preset) const {
	String path = p_preset->get("switch/tools/devkitpro");
	if (path.is_empty()) {
		path = OS::get_singleton()->get_environment("DEVKITPRO");
	}
	return path.replace("\\", "/").rstrip("/");
}

String EditorExportPlatformSwitch::_get_tool(const Ref<EditorExportPreset> &p_preset, const String &p_name) const {
	const String devkitpro = _get_devkitpro_path(p_preset);
	if (devkitpro.is_empty()) {
		return String();
	}

	String tool = devkitpro.path_join("tools").path_join("bin").path_join(p_name);
	if (!FileAccess::exists(tool) && FileAccess::exists(tool + ".exe")) {
		tool += ".exe";
	}
	return tool;
}

void EditorExportPlatformSwitch::get_preset_features(const Ref<EditorExportPreset> &p_preset, List<String> *r_features) const {
	r_features->push_back("switch");
	if (!p_preset->is_dedicated_server() && p_preset->get("shader_baker/enabled")) {
		// deko3d needs its shaders baked on the host: there is no compiler on the console.
		r_features->push_back("shader_baker");
	}
}

void EditorExportPlatformSwitch::get_platform_features(List<String> *r_features) const {
	r_features->push_back("switch");
}

void EditorExportPlatformSwitch::get_export_options(List<ExportOption> *r_options) const {
	r_options->push_back(ExportOption(PropertyInfo(Variant::STRING, "custom_template/debug", PROPERTY_HINT_GLOBAL_FILE, "*.elf,*.nro"), ""));
	r_options->push_back(ExportOption(PropertyInfo(Variant::STRING, "custom_template/release", PROPERTY_HINT_GLOBAL_FILE, "*.elf,*.nro"), ""));

	r_options->push_back(ExportOption(PropertyInfo(Variant::BOOL, "shader_baker/enabled"), true));

	r_options->push_back(ExportOption(PropertyInfo(Variant::BOOL, "nro/enabled"), true));
	r_options->push_back(ExportOption(PropertyInfo(Variant::STRING, "nro/icon", PROPERTY_HINT_GLOBAL_FILE, "*.jpg"), ""));
	r_options->push_back(ExportOption(PropertyInfo(Variant::STRING, "nro/title"), ""));
	r_options->push_back(ExportOption(PropertyInfo(Variant::STRING, "nro/author"), ""));
	r_options->push_back(ExportOption(PropertyInfo(Variant::STRING, "nro/version"), "1.0.0"));
	r_options->push_back(ExportOption(PropertyInfo(Variant::STRING, "nro/title_id"), "0100000000001000"));

	r_options->push_back(ExportOption(PropertyInfo(Variant::STRING, "tools/devkitpro", PROPERTY_HINT_GLOBAL_DIR), ""));
}

List<String> EditorExportPlatformSwitch::get_binary_extensions(const Ref<EditorExportPreset> &p_preset) const {
	List<String> extensions;
	extensions.push_back("nro");
	return extensions;
}

bool EditorExportPlatformSwitch::has_valid_export_configuration(const Ref<EditorExportPreset> &p_preset, String &r_error, bool &r_missing_templates, bool p_debug) const {
	String err;

	if (bool(p_preset->get("nro/enabled"))) {
		const String template_path = p_preset->get(p_debug ? "custom_template/debug" : "custom_template/release");
		if (template_path.is_empty()) {
			err += TTR("A template is required to build an .nro: set \"custom_template/debug\" or \"custom_template/release\" to the engine ELF (bin/godot.switch.template_*.arm64) or to a prebuilt .nro.") + "\n";
			r_missing_templates = true;
		} else if (!FileAccess::exists(template_path)) {
			err += vformat(TTR("Export template not found: \"%s\"."), template_path) + "\n";
			r_missing_templates = true;
		} else if (template_path.get_extension().to_lower() != "nro") {
			if (_get_tool(p_preset, "elf2nro").is_empty()) {
				err += TTR("devkitPro tools not found: set \"tools/devkitpro\" or the DEVKITPRO environment variable to build an .nro from an ELF template.") + "\n";
			}
		}
	}

	if (!err.is_empty()) {
		r_error = err;
	}
	return err.is_empty();
}

bool EditorExportPlatformSwitch::has_valid_project_configuration(const Ref<EditorExportPreset> &p_preset, String &r_error) const {
	String err;

	// Until the deko3d backend exists, only the dummy renderer can run on the console.
	const String rendering_driver = GLOBAL_GET("rendering/rendering_device/driver");
	if (rendering_driver != "deko3d") {
		err += TTR("The project is not configured for the Switch renderer yet: set \"rendering/rendering_device/driver\" to \"deko3d\". Exporting a pack is still possible.") + "\n";
	}

	if (!err.is_empty()) {
		r_error = err;
	}
	return true;
}

Error EditorExportPlatformSwitch::_copy_template_nro(const String &p_template, const String &p_destination, const Ref<EditorExportPreset> &p_preset) {
	const String extension = p_template.get_extension().to_lower();
	if (extension == "nro") {
		Error err = DirAccess::copy_absolute(p_template, p_destination);
		if (err != OK) {
			add_message(EXPORT_MESSAGE_ERROR, TTR("Prepare Template"), vformat(TTR("Could not copy the template to \"%s\"."), p_destination));
			return err;
		}
		return OK;
	}

	const String nacptool = _get_tool(p_preset, "nacptool");
	const String elf2nro = _get_tool(p_preset, "elf2nro");
	if (nacptool.is_empty() || elf2nro.is_empty()) {
		add_message(EXPORT_MESSAGE_ERROR, TTR("Prepare Template"), TTR("devkitPro tools (nacptool, elf2nro) not found."));
		return ERR_FILE_NOT_FOUND;
	}

	String title = p_preset->get("nro/title");
	if (title.is_empty()) {
		title = GLOBAL_GET("application/config/name");
	}
	if (title.is_empty()) {
		title = "Godot";
	}
	String author = p_preset->get("nro/author").operator String().strip_edges();
	if (author.is_empty()) {
		author = "Godot Engine";
	}
	const String version = p_preset->get("nro/version");
	const String title_id = p_preset->get("nro/title_id");

	const String nacp_path = p_destination + ".nacp";
	const String icon = p_preset->get("nro/icon");

	List<String> nacp_args;
	nacp_args.push_back("--create");
	nacp_args.push_back(title);
	nacp_args.push_back(author);
	nacp_args.push_back(version);
	nacp_args.push_back(title_id);
	nacp_args.push_back(nacp_path);

	String output;
	int exit_code = -1;
	OS::get_singleton()->execute(nacptool, nacp_args, &output, &exit_code);
	if (exit_code != 0) {
		add_message(EXPORT_MESSAGE_ERROR, TTR("Prepare Template"), vformat(TTR("nacptool failed: %s"), output));
		return ERR_CANT_CREATE;
	}

	List<String> nro_args;
	nro_args.push_back(p_template);
	nro_args.push_back(p_destination);
	if (!icon.is_empty()) {
		nro_args.push_back("--icon=" + icon);
	}
	nro_args.push_back("--nacp=" + nacp_path);

	exit_code = -1;
	OS::get_singleton()->execute(elf2nro, nro_args, &output, &exit_code);
	DirAccess::remove_file_or_error(nacp_path);
	if (exit_code != 0) {
		add_message(EXPORT_MESSAGE_ERROR, TTR("Prepare Template"), vformat(TTR("elf2nro failed: %s"), output));
		return ERR_CANT_CREATE;
	}

	return OK;
}

Error EditorExportPlatformSwitch::export_project(const Ref<EditorExportPreset> &p_preset, bool p_debug, const String &p_path, BitField<EditorExportPlatform::DebugFlags> p_flags, bool p_notify) {
	ExportNotifier notifier(*this, p_preset, p_debug, p_path, p_flags, p_notify);

	if (!bool(p_preset->get("nro/enabled"))) {
		// Data only: the pack goes exactly where the user asked.
		return save_pack(p_preset, p_debug, p_path);
	}

	const String template_path = p_preset->get(p_debug ? "custom_template/debug" : "custom_template/release");
	if (template_path.is_empty()) {
		add_message(EXPORT_MESSAGE_ERROR, TTR("Export"), TTR("No template set for the selected build type."));
		return ERR_UNCONFIGURED;
	}

	String nro_path = p_path;
	if (nro_path.get_extension().to_lower() != "nro") {
		nro_path = nro_path.get_basename() + ".nro";
	}

	const Error err = _copy_template_nro(template_path, nro_path, p_preset);
	if (err != OK) {
		return err;
	}

	// `<nro basename>.pck` is what the engine looks for next to the executable.
	return save_pack(p_preset, p_debug, nro_path.get_basename() + ".pck");
}

void EditorExportPlatformSwitch::initialize() {
	if (!EditorNode::get_singleton()) {
		return;
	}

	Ref<Image> img = memnew(Image);
	const bool upsample = !Math::is_equal_approx(Math::round(EDSCALE), EDSCALE);
	ImageLoaderSVG::create_image_from_string(img, _switch_logo_svg, EDSCALE, upsample, HashMap<Color, Color>());
	logo.instantiate();
	logo->set_image(img);
}

EditorExportPlatformSwitch::EditorExportPlatformSwitch() {
}

EditorExportPlatformSwitch::~EditorExportPlatformSwitch() {
}
