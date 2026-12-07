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
#include "core/io/image.h"
#include "core/os/os.h"
#include "editor/editor_node.h"
#include "editor/export/editor_export.h"
#include "editor/import/resource_importer_texture_settings.h"
#include "editor/themes/editor_scale.h"
#include "modules/svg/image_loader_svg.h"
#include "scene/resources/image_texture.h"

#include "logo_svg.gen.h"

namespace {

// NRO layout (devkitPro's switch-tools): the executable image, whose size is at 0x18, followed by an "ASET"
// block whose header points (relative to the block) at the icon, the NACP and an optional RomFS.
constexpr uint32_t NRO_MAGIC_OFFSET = 0x10;
constexpr uint32_t NRO_SIZE_OFFSET = 0x18;
constexpr uint32_t ASET_HEADER_SIZE = 0x38;
constexpr uint32_t NACP_SIZE = 0x4000;
constexpr int ICON_SIZE = 256; // The homebrew menu expects a 256x256 JPEG.

uint32_t read_u32(const Vector<uint8_t> &p_data, uint32_t p_offset) {
	return p_data[p_offset] | (p_data[p_offset + 1] << 8) | (p_data[p_offset + 2] << 16) | ((uint32_t)p_data[p_offset + 3] << 24);
}

uint64_t read_u64(const Vector<uint8_t> &p_data, uint32_t p_offset) {
	return read_u32(p_data, p_offset) | ((uint64_t)read_u32(p_data, p_offset + 4) << 32);
}

void write_u32(uint8_t *p_dst, uint32_t p_value) {
	for (int i = 0; i < 4; i++) {
		p_dst[i] = (p_value >> (i * 8)) & 0xFF;
	}
}

void write_u64(uint8_t *p_dst, uint64_t p_value) {
	for (int i = 0; i < 8; i++) {
		p_dst[i] = (p_value >> (i * 8)) & 0xFF;
	}
}

// Copies UTF-8 into a fixed, NUL-terminated field without cutting a character in half.
void write_string(uint8_t *p_dst, uint32_t p_size, const String &p_value) {
	const CharString utf8 = p_value.utf8();
	uint32_t length = MIN((uint32_t)utf8.length(), p_size - 1);
	while (length > 0 && length < (uint32_t)utf8.length() && (utf8[length] & 0xC0) == 0x80) {
		length--;
	}
	memcpy(p_dst, utf8.get_data(), length);
}

// The control data the homebrew menu shows (title, author, version), laid out as `nacptool --create` does.
Vector<uint8_t> make_nacp(const String &p_title, const String &p_author, const String &p_version, uint64_t p_title_id) {
	Vector<uint8_t> nacp;
	nacp.resize_initialized(NACP_SIZE);
	uint8_t *w = nacp.ptrw();
	for (int language = 0; language < 12; language++) {
		write_string(w + language * 0x300, 0x200, p_title);
		write_string(w + language * 0x300 + 0x200, 0x100, p_author);
	}
	w[0x3025] = 1; // StartupUserAccount: required.
	write_u32(w + 0x302C, 0xBFF); // SupportedLanguageFlag: the 12 languages above.
	w[0x3036] = 1; // DataLossConfirmation.
	static const uint8_t rating_age[12] = { 0x0C, 0xFF, 0xFF, 0x0A, 0xFF, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0D, 0x0D };
	memset(w + 0x3040, 0xFF, 0x20);
	memcpy(w + 0x3040, rating_age, sizeof(rating_age));
	write_string(w + 0x3060, 0x10, p_version);
	write_u64(w + 0x3080, 0x3E00000); // UserAccountSaveDataSize.
	write_u64(w + 0x3088, 0x180000); // UserAccountSaveDataJournalSize.
	w[0x30F0] = 2; // LogoType.
	w[0x30F1] = 1; // LogoHandling.
	if (p_title_id != 0) {
		write_u64(w + 0x3038, p_title_id); // PresenceGroupId.
		write_u64(w + 0x3070, p_title_id + 0x1000); // AddOnContentBaseId.
		write_u64(w + 0x3078, p_title_id); // SaveDataOwnerId.
		write_u64(w + 0x30B0, p_title_id); // LocalCommunicationId[0].
	}
	return nacp;
}

} // namespace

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
	String path = p_preset->get("tools/devkitpro");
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
	return FileAccess::exists(tool) ? tool : String();
}

void EditorExportPlatformSwitch::get_preset_features(const Ref<EditorExportPreset> &p_preset, List<String> *r_features) const {
	r_features->push_back("switch");
	// Tegra X1 samples BCn, ETC2 and (LDR) ASTC natively. Only the formats listed here are exported: an imported
	// texture with none of them has no path in the pack and fails to load.
	if (p_preset->get("texture_format/s3tc_bptc")) {
		r_features->push_back("s3tc");
		r_features->push_back("bptc");
	}
	if (p_preset->get("texture_format/etc2_astc")) {
		r_features->push_back("etc2");
		r_features->push_back("astc");
	}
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

	r_options->push_back(ExportOption(PropertyInfo(Variant::BOOL, "texture_format/s3tc_bptc"), true));
	r_options->push_back(ExportOption(PropertyInfo(Variant::BOOL, "texture_format/etc2_astc"), false));

	r_options->push_back(ExportOption(PropertyInfo(Variant::BOOL, "shader_baker/enabled"), true));

	r_options->push_back(ExportOption(PropertyInfo(Variant::BOOL, "nro/enabled"), true));
	// Any image the editor can load; converted to the 256x256 JPEG the homebrew menu shows. Defaults to the project icon.
	r_options->push_back(ExportOption(PropertyInfo(Variant::STRING, "nro/icon", PROPERTY_HINT_FILE, "*.png,*.jpg,*.jpeg,*.svg,*.webp"), ""));
	r_options->push_back(ExportOption(PropertyInfo(Variant::STRING, "nro/title", PROPERTY_HINT_PLACEHOLDER_TEXT, "Application name"), ""));
	r_options->push_back(ExportOption(PropertyInfo(Variant::STRING, "nro/author"), ""));
	r_options->push_back(ExportOption(PropertyInfo(Variant::STRING, "nro/version", PROPERTY_HINT_PLACEHOLDER_TEXT, "Application version"), ""));
	r_options->push_back(ExportOption(PropertyInfo(Variant::STRING, "nro/title_id"), "0100000000001000"));

	// Only needed to build an .nro from an ELF template (elf2nro).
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

		const String title_id = p_preset->get("nro/title_id");
		if (!title_id.is_empty() && !(title_id.trim_prefix("0x").length() == 16 && title_id.trim_prefix("0x").is_valid_hex_number(false))) {
			err += TTR("\"nro/title_id\" must be 16 hexadecimal digits, or empty.") + "\n";
		}
	}

	if (!err.is_empty()) {
		r_error = err;
	}
	return err.is_empty();
}

bool EditorExportPlatformSwitch::has_valid_project_configuration(const Ref<EditorExportPreset> &p_preset, String &r_error) const {
	String err;

	const bool s3tc_bptc = p_preset->get("texture_format/s3tc_bptc");
	const bool etc2_astc = p_preset->get("texture_format/etc2_astc");
	if (!s3tc_bptc && !etc2_astc) {
		err += TTR("Enable at least one texture format (\"texture_format/s3tc_bptc\" or \"texture_format/etc2_astc\"), or VRAM-compressed textures will not load.") + "\n";
	}
	if (s3tc_bptc && !ResourceImporterTextureSettings::should_import_s3tc_bptc()) {
		err += TTR("Target platform requires 'S3TC/BPTC' texture compression. Enable 'Import S3TC BPTC' in Project Settings.") + "\n";
	}
	if (etc2_astc && !ResourceImporterTextureSettings::should_import_etc2_astc()) {
		err += TTR("Target platform requires 'ETC2/ASTC' texture compression. Enable 'Import ETC2 ASTC' in Project Settings.") + "\n";
	}

	if (!err.is_empty()) {
		r_error = err;
	}
	return err.is_empty();
}

Vector<uint8_t> EditorExportPlatformSwitch::_make_icon(const Ref<EditorExportPreset> &p_preset) {
	String path = p_preset->get("nro/icon");
	if (path.is_empty()) {
		path = GLOBAL_GET("application/config/icon");
	}
	if (path.is_empty()) {
		return Vector<uint8_t>();
	}
	path = ProjectSettings::get_singleton()->globalize_path(path);

	Ref<Image> source;
	source.instantiate();
	Error err = ERR_FILE_CANT_OPEN;
	if (path.get_extension().to_lower() == "svg") {
		// Rasterized at the icon size, not upscaled from the SVG's nominal one.
		const Vector<uint8_t> svg = FileAccess::get_file_as_bytes(path);
		err = source->load_svg_from_buffer(svg);
		if (err == OK && MAX(source->get_width(), source->get_height()) != ICON_SIZE) {
			err = source->load_svg_from_buffer(svg, (float)ICON_SIZE / MAX(source->get_width(), source->get_height()));
		}
	} else if (FileAccess::exists(path)) {
		err = source->load(path);
	}
	if (err != OK || source->is_empty()) {
		add_message(EXPORT_MESSAGE_WARNING, TTR("Icon"), vformat(TTR("Could not load the icon \"%s\"; the .nro keeps the template's."), path));
		return Vector<uint8_t>();
	}

	if (source->is_compressed()) {
		source->decompress();
	}
	source->clear_mipmaps();
	source->convert(Image::FORMAT_RGBA8);

	// Fit inside the square, centered on black (JPEG has no alpha).
	const float scale = (float)ICON_SIZE / MAX(source->get_width(), source->get_height());
	const int width = CLAMP((int)Math::round(source->get_width() * scale), 1, ICON_SIZE);
	const int height = CLAMP((int)Math::round(source->get_height() * scale), 1, ICON_SIZE);
	if (width != source->get_width() || height != source->get_height()) {
		source->resize(width, height, Image::INTERPOLATE_LANCZOS);
	}
	Ref<Image> icon = Image::create_empty(ICON_SIZE, ICON_SIZE, false, Image::FORMAT_RGBA8);
	icon->fill(Color(0, 0, 0, 1));
	icon->blend_rect(source, Rect2i(0, 0, width, height), Point2i((ICON_SIZE - width) / 2, (ICON_SIZE - height) / 2));
	icon->convert(Image::FORMAT_RGB8);
	return icon->save_jpg_to_buffer(0.9);
}

Error EditorExportPlatformSwitch::_build_nro(const String &p_template, const String &p_destination, const Ref<EditorExportPreset> &p_preset) {
	// The executable: the template's own when it is an .nro, otherwise elf2nro's conversion of the ELF.
	Vector<uint8_t> base;
	if (p_template.get_extension().to_lower() == "nro") {
		base = FileAccess::get_file_as_bytes(p_template);
	} else {
		const String elf2nro = _get_tool(p_preset, "elf2nro");
		if (elf2nro.is_empty()) {
			add_message(EXPORT_MESSAGE_ERROR, TTR("Prepare Template"), TTR("devkitPro's elf2nro was not found."));
			return ERR_FILE_NOT_FOUND;
		}
		const String converted = p_destination + ".tmp";
		List<String> args;
		args.push_back(p_template);
		args.push_back(converted);
		String output;
		int exit_code = -1;
		OS::get_singleton()->execute(elf2nro, args, &output, &exit_code, true);
		if (exit_code == 0) {
			base = FileAccess::get_file_as_bytes(converted);
		}
		DirAccess::remove_absolute(converted);
		if (exit_code != 0) {
			add_message(EXPORT_MESSAGE_ERROR, TTR("Prepare Template"), vformat(TTR("elf2nro failed: %s"), output));
			return ERR_CANT_CREATE;
		}
	}

	if (base.size() < (int64_t)NRO_SIZE_OFFSET + 4 || memcmp(base.ptr() + NRO_MAGIC_OFFSET, "NRO0", 4) != 0) {
		add_message(EXPORT_MESSAGE_ERROR, TTR("Prepare Template"), vformat(TTR("\"%s\" is not an NRO."), p_template));
		return ERR_FILE_CORRUPT;
	}
	const uint32_t nro_size = read_u32(base, NRO_SIZE_OFFSET);
	if (nro_size > (uint32_t)base.size()) {
		add_message(EXPORT_MESSAGE_ERROR, TTR("Prepare Template"), vformat(TTR("\"%s\" is truncated."), p_template));
		return ERR_FILE_CORRUPT;
	}

	// Assets already in the template: its icon is the fallback, and a RomFS is carried over unchanged.
	Vector<uint8_t> old_icon;
	Vector<uint8_t> romfs;
	if ((uint64_t)base.size() >= (uint64_t)nro_size + ASET_HEADER_SIZE && memcmp(base.ptr() + nro_size, "ASET", 4) == 0) {
		const uint64_t available = base.size() - nro_size;
		const uint64_t icon_offset = read_u64(base, nro_size + 0x08), icon_size = read_u64(base, nro_size + 0x10);
		const uint64_t romfs_offset = read_u64(base, nro_size + 0x28), romfs_size = read_u64(base, nro_size + 0x30);
		if (icon_size > 0 && icon_offset + icon_size <= available) {
			old_icon = base.slice(nro_size + icon_offset, nro_size + icon_offset + icon_size);
		}
		if (romfs_size > 0 && romfs_offset + romfs_size <= available) {
			romfs = base.slice(nro_size + romfs_offset, nro_size + romfs_offset + romfs_size);
		}
	}

	Vector<uint8_t> icon = _make_icon(p_preset);
	if (icon.is_empty()) {
		icon = old_icon;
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
		author = "Unknown";
	}
	String version = p_preset->get("nro/version").operator String().strip_edges();
	if (version.is_empty()) {
		version = GLOBAL_GET("application/config/version");
	}
	if (version.is_empty()) {
		version = "1.0.0";
	}
	const String title_id = p_preset->get("nro/title_id").operator String().trim_prefix("0x");
	const Vector<uint8_t> nacp = make_nacp(title, author, version, title_id.is_empty() ? 0 : (uint64_t)title_id.hex_to_int());

	Vector<uint8_t> nro = base.slice(0, nro_size);
	const uint64_t icon_offset = ASET_HEADER_SIZE;
	const uint64_t nacp_offset = icon_offset + icon.size();
	const uint64_t romfs_offset = nacp_offset + nacp.size();
	nro.resize_initialized(nro_size + romfs_offset + romfs.size());
	uint8_t *aset = nro.ptrw() + nro_size;
	memcpy(aset, "ASET", 4);
	write_u64(aset + 0x08, icon.is_empty() ? 0 : icon_offset);
	write_u64(aset + 0x10, icon.size());
	write_u64(aset + 0x18, nacp_offset);
	write_u64(aset + 0x20, nacp.size());
	write_u64(aset + 0x28, romfs.is_empty() ? 0 : romfs_offset);
	write_u64(aset + 0x30, romfs.size());
	memcpy(aset + icon_offset, icon.ptr(), icon.size());
	memcpy(aset + nacp_offset, nacp.ptr(), nacp.size());
	if (!romfs.is_empty()) {
		memcpy(aset + romfs_offset, romfs.ptr(), romfs.size());
	}

	Ref<FileAccess> file = FileAccess::open(p_destination, FileAccess::WRITE);
	if (file.is_null() || !file->store_buffer(nro.ptr(), nro.size())) {
		add_message(EXPORT_MESSAGE_ERROR, TTR("Prepare Template"), vformat(TTR("Could not write \"%s\"."), p_destination));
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

	const Error err = _build_nro(template_path, nro_path, p_preset);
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
