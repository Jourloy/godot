/**************************************************************************/
/*  dlss_ngx.h                                                            */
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

// What the D3D12 and Vulkan DLSS backends share: how NGX is told who we are, where to look for nvngx_dlss and
// what the feature is made with. Only included by the backends (it needs the SDK's headers).

#ifdef DLSS_ENABLED

#include "core/config/project_settings.h"
#include "core/os/os.h"
#include "core/string/print_string.h"
#include "core/templates/local_vector.h"
#include "core/version.h"

#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>

namespace RendererRD {

class DLSSNGXInfo {
	// NGX keeps pointers into these while it's up.
#ifdef WINDOWS_ENABLED
	LocalVector<Char16String> path_strings;
#else
	LocalVector<String> path_strings;
#endif
	LocalVector<const wchar_t *> paths;

	static const wchar_t *wide(const String &p_string, LocalVector<Char16String> &r_keep) {
		r_keep.push_back(p_string.utf16());
		return (const wchar_t *)r_keep[r_keep.size() - 1].get_data();
	}
	static const wchar_t *wide(const String &p_string, LocalVector<String> &r_keep) {
		r_keep.push_back(p_string);
		return (const wchar_t *)r_keep[r_keep.size() - 1].ptr();
	}

	static void NVSDK_CONV log(const char *p_message, NVSDK_NGX_Logging_Level p_level, NVSDK_NGX_Feature p_component) {
		print_line(vformat("NGX: %s", String::utf8(p_message).strip_edges()));
	}

public:
	NVSDK_NGX_FeatureCommonInfo common = {};
	CharString project_id;
	CharString engine_version;
	const wchar_t *data_path = nullptr;

	DLSSNGXInfo() {
		// A custom engine names its project with an id of its own: a GUID's shape, made from the project's name.
		const String name = GLOBAL_GET("application/config/name");
		const String md5 = (name.is_empty() ? String("Godot project") : name).md5_text();
		project_id = vformat("%s-%s-%s-%s-%s", md5.substr(0, 8), md5.substr(8, 4), md5.substr(12, 4), md5.substr(16, 4), md5.substr(20, 12)).utf8();
		engine_version = String(GODOT_VERSION_NUMBER).utf8();

		// nvngx_dlss is looked for next to the executable (NGX's own default), and, run from the editor, in the
		// project's folder.
		paths.push_back(wide(OS::get_singleton()->get_executable_path().get_base_dir(), path_strings));
		if (OS::get_singleton()->has_feature("editor")) {
			paths.push_back(wide(ProjectSettings::get_singleton()->globalize_path("res://"), path_strings));
		}
		common.PathListInfo.Path = paths.ptr();
		common.PathListInfo.Length = paths.size();

		// NGX's log only with --verbose: it's chatty.
		if (OS::get_singleton()->is_stdout_verbose()) {
			common.LoggingInfo.LoggingCallback = &DLSSNGXInfo::log;
			common.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;
		}

		data_path = wide(OS::get_singleton()->get_user_data_dir(), path_strings);
	}

	static NVSDK_NGX_PerfQuality_Value quality(Size2i p_input, Size2i p_output) {
		// Only picks the model DLSS uses (the sizes are ours): the mode its ratio is nearest to.
		const float ratio = float(p_input.width) / float(MAX(p_output.width, 1));
		if (ratio >= 0.99f) {
			return NVSDK_NGX_PerfQuality_Value_DLAA;
		} else if (ratio >= 0.62f) {
			return NVSDK_NGX_PerfQuality_Value_MaxQuality;
		} else if (ratio >= 0.54f) {
			return NVSDK_NGX_PerfQuality_Value_Balanced;
		} else if (ratio >= 0.42f) {
			return NVSDK_NGX_PerfQuality_Value_MaxPerf;
		}
		return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
	}

	static NVSDK_NGX_DLSS_Create_Params create_params(Size2i p_input, Size2i p_output) {
		NVSDK_NGX_DLSS_Create_Params params = {};
		params.Feature.InWidth = p_input.width;
		params.Feature.InHeight = p_input.height;
		params.Feature.InTargetWidth = p_output.width;
		params.Feature.InTargetHeight = p_output.height;
		params.Feature.InPerfQualityValue = quality(p_input, p_output);
		// Godot's colour is linear HDR before the tonemapper, its motion is at the render size, its depth reversed;
		// its luminance isn't an exposure, so DLSS works one out itself.
		params.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_DepthInverted | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
		return params;
	}

	static void apply_preset_hints(NVSDK_NGX_Parameter *p_params) {
		if (!p_params) {
			return;
		}
		// DLSS 4's transformer model (Preset K) across the standard quality modes; Preset L for Ultra Performance.
		const unsigned int preset_k = NVSDK_NGX_DLSS_Hint_Render_Preset_K;
		NVSDK_NGX_Parameter_SetUI(p_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, preset_k);
		NVSDK_NGX_Parameter_SetUI(p_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality, preset_k);
		NVSDK_NGX_Parameter_SetUI(p_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, preset_k);
		NVSDK_NGX_Parameter_SetUI(p_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, preset_k);
		NVSDK_NGX_Parameter_SetUI(p_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, preset_k);
		NVSDK_NGX_Parameter_SetUI(p_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, NVSDK_NGX_DLSS_Hint_Render_Preset_L);
	}

	static String result_text(NVSDK_NGX_Result p_result) {
		return vformat("0x%08x", (uint32_t)p_result);
	}
};

} // namespace RendererRD

#endif // DLSS_ENABLED
