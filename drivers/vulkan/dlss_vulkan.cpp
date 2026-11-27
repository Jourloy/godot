/**************************************************************************/
/*  dlss_vulkan.cpp                                                       */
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

#ifdef DLSS_ENABLED

#include "rendering_device_driver_vulkan.h"

#include "servers/rendering/renderer_rd/effects/dlss.h"
#include "servers/rendering/renderer_rd/effects/dlss_ngx.h"

#include <nvsdk_ngx_helpers_vk.h>
#include <nvsdk_ngx_vk.h>

class DLSSBackendVulkan : public RendererRD::DLSSBackend {
	RenderingDeviceDriverVulkan *driver = nullptr;
	RendererRD::DLSSNGXInfo info;
	NVSDK_NGX_Parameter *parameters = nullptr;
	bool initialized = false;
	bool available = false;

	using CommandBufferInfo = RenderingDeviceDriverVulkan::CommandBufferInfo;
	using TextureInfo = RenderingDeviceDriverVulkan::TextureInfo;

	// The render graph has put the inputs in SHADER_READ_ONLY_OPTIMAL and the output in GENERAL, as NGX wants them.
	static NVSDK_NGX_Resource_VK resource(RDD::TextureID p_texture, Size2i p_size, bool p_write) {
		const TextureInfo *tex_info = (const TextureInfo *)p_texture.id;
		const VkImageViewCreateInfo &view = tex_info->vk_view_create_info;
		return NVSDK_NGX_Create_ImageView_Resource_VK(tex_info->vk_view, view.image, view.subresourceRange, view.format, p_size.width, p_size.height, p_write);
	}

public:
	explicit DLSSBackendVulkan(RenderingDeviceDriverVulkan *p_driver) :
			driver(p_driver) {
		NVSDK_NGX_Result result = NVSDK_NGX_VULKAN_Init_with_ProjectID(info.project_id.get_data(), NVSDK_NGX_ENGINE_TYPE_CUSTOM, info.engine_version.get_data(), info.data_path,
				driver->context_driver->instance_get(), driver->physical_device, driver->vk_device, vkGetInstanceProcAddr, vkGetDeviceProcAddr, &info.common, NVSDK_NGX_Version_API);
		if (NVSDK_NGX_FAILED(result)) {
			print_verbose(vformat("DLSS: NGX didn't start on Vulkan (%s): not an NVIDIA GPU, its driver is too old, or the device lacks an extension NGX needs.", RendererRD::DLSSNGXInfo::result_text(result)));
			return;
		}
		initialized = true;

		result = NVSDK_NGX_VULKAN_GetCapabilityParameters(&parameters);
		if (NVSDK_NGX_FAILED(result) || !parameters) {
			print_verbose(vformat("DLSS: no NGX parameters (%s).", RendererRD::DLSSNGXInfo::result_text(result)));
			return;
		}

		int super_sampling = 0;
		int needs_driver = 0;
		NVSDK_NGX_Parameter_GetI(parameters, NVSDK_NGX_Parameter_SuperSampling_Available, &super_sampling);
		NVSDK_NGX_Parameter_GetI(parameters, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needs_driver);
		available = super_sampling != 0;
		if (available) {
			print_verbose("DLSS: available (Vulkan).");
		} else {
			print_verbose(needs_driver ? "DLSS: this GPU needs a newer driver for it." : "DLSS: not available on this GPU (or nvngx_dlss isn't next to the executable).");
		}
	}

	~DLSSBackendVulkan() override {
		if (parameters) {
			NVSDK_NGX_VULKAN_DestroyParameters(parameters);
		}
		if (initialized) {
			NVSDK_NGX_VULKAN_Shutdown1(driver->vk_device);
		}
	}

	bool is_available() override {
		return available;
	}

	void *create(RDD::CommandBufferID p_command_buffer, const CreateParams &p_params) override {
		const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_command_buffer.id;
		RendererRD::DLSSNGXInfo::apply_preset_hints(parameters);
		NVSDK_NGX_DLSS_Create_Params create_params = RendererRD::DLSSNGXInfo::create_params(p_params.input_size, p_params.output_size);
		NVSDK_NGX_Handle *handle = nullptr;
		NVSDK_NGX_Result result = NGX_VULKAN_CREATE_DLSS_EXT1(driver->vk_device, cmd_buf_info->vk_command_buffer, 1, 1, &handle, parameters, &create_params);
		if (NVSDK_NGX_FAILED(result)) {
			ERR_PRINT(vformat("DLSS: couldn't make the feature for %s -> %s (%s).", p_params.input_size, p_params.output_size, RendererRD::DLSSNGXInfo::result_text(result)));
			return nullptr;
		}
		return handle;
	}

	void evaluate(RDD::CommandBufferID p_command_buffer, void *p_feature, const EvaluateParams &p_params) override {
		const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_command_buffer.id;

		NVSDK_NGX_Resource_VK color = resource(p_params.color, p_params.input_size, false);
		NVSDK_NGX_Resource_VK depth = resource(p_params.depth, p_params.input_size, false);
		NVSDK_NGX_Resource_VK motion = resource(p_params.motion, p_params.input_size, false);
		NVSDK_NGX_Resource_VK reactive = {};
		NVSDK_NGX_Resource_VK output = resource(p_params.output, p_params.output_size, true);

		NVSDK_NGX_VK_DLSS_Eval_Params eval = {};
		eval.Feature.pInColor = &color;
		eval.Feature.pInOutput = &output;
		eval.pInDepth = &depth;
		eval.pInMotionVectors = &motion;
		if (p_params.reactive.id != 0) {
			reactive = resource(p_params.reactive, p_params.input_size, false);
			eval.pInBiasCurrentColorMask = &reactive;
		}
		eval.InJitterOffsetX = p_params.jitter.x;
		eval.InJitterOffsetY = p_params.jitter.y;
		eval.InRenderSubrectDimensions.Width = p_params.input_size.width;
		eval.InRenderSubrectDimensions.Height = p_params.input_size.height;
		eval.InReset = p_params.reset ? 1 : 0;
		eval.InMVScaleX = 1.0f;
		eval.InMVScaleY = 1.0f;

		NVSDK_NGX_Result result = NGX_VULKAN_EVALUATE_DLSS_EXT(cmd_buf_info->vk_command_buffer, (NVSDK_NGX_Handle *)p_feature, parameters, &eval);
		if (NVSDK_NGX_FAILED(result)) {
			ERR_PRINT_ONCE(vformat("DLSS: evaluating failed (%s).", RendererRD::DLSSNGXInfo::result_text(result)));
		}
	}

	void release(void *p_feature) override {
		NVSDK_NGX_VULKAN_ReleaseFeature((NVSDK_NGX_Handle *)p_feature);
	}
};

RendererRD::DLSSBackend *RendererRD::dlss_backend_create_vulkan(RenderingDeviceDriver *p_driver) {
	return memnew(DLSSBackendVulkan((RenderingDeviceDriverVulkan *)p_driver));
}

#endif // DLSS_ENABLED
