/**************************************************************************/
/*  dlss_d3d12.cpp                                                        */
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

#include "rendering_device_driver_d3d12.h"

#include "servers/rendering/renderer_rd/effects/dlss.h"
#include "servers/rendering/renderer_rd/effects/dlss_ngx.h"

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers.h>

class DLSSBackendD3D12 : public RendererRD::DLSSBackend {
	RenderingDeviceDriverD3D12 *driver = nullptr;
	RendererRD::DLSSNGXInfo info;
	NVSDK_NGX_Parameter *parameters = nullptr;
	bool initialized = false;
	bool available = false;

	using CommandBufferInfo = RenderingDeviceDriverD3D12::CommandBufferInfo;
	using TextureInfo = RenderingDeviceDriverD3D12::TextureInfo;

	static TextureInfo *texture(RDD::TextureID p_texture) {
		return (TextureInfo *)p_texture.id;
	}

	static ID3D12Resource *resource(RDD::TextureID p_texture) {
		TextureInfo *tex_info = texture(p_texture);
		return (tex_info->main_texture ? tex_info->main_texture : tex_info)->resource;
	}

	// With enhanced barriers the render graph has put them where NGX wants them already (shader resource,
	// unordered access); with the legacy ones the driver moves resources itself as it binds them, so here too.
	void transition(CommandBufferInfo *p_cmd_buf_info, RDD::TextureID p_texture, D3D12_RESOURCE_STATES p_state) {
		if (driver->barrier_capabilities.enhanced_barriers_supported) {
			return;
		}
		TextureInfo *tex_info = texture(p_texture);
		for (uint32_t i = 0; i < tex_info->layers; i++) {
			for (uint32_t j = 0; j < tex_info->mipmaps; j++) {
				uint32_t subresource = D3D12CalcSubresource(tex_info->base_mip + j, tex_info->base_layer + i, 0, tex_info->desc.MipLevels, tex_info->desc.ArraySize());
				driver->_resource_transition_batch(p_cmd_buf_info, tex_info, subresource, 1, p_state);
			}
		}
	}

	// NGX sets its own descriptor heaps, pipeline and root signature on the list: what the driver thinks is bound
	// isn't any more.
	static void forget_bindings(CommandBufferInfo *p_cmd_buf_info) {
		p_cmd_buf_info->descriptor_heaps_set = false;
		p_cmd_buf_info->graphics_pso = nullptr;
		p_cmd_buf_info->compute_pso = nullptr;
		p_cmd_buf_info->graphics_root_signature_crc = 0;
		p_cmd_buf_info->compute_root_signature_crc = 0;
		p_cmd_buf_info->nir_graphics_runtime_data_root_param_idx = UINT32_MAX;
		p_cmd_buf_info->nir_compute_runtime_data_root_param_idx = UINT32_MAX;
		p_cmd_buf_info->pending_dyn_params = true;
	}

public:
	explicit DLSSBackendD3D12(RenderingDeviceDriverD3D12 *p_driver) :
			driver(p_driver) {
		ID3D12Device *device = driver->device.Get();
		NVSDK_NGX_Result result = NVSDK_NGX_D3D12_Init_with_ProjectID(info.project_id.get_data(), NVSDK_NGX_ENGINE_TYPE_CUSTOM, info.engine_version.get_data(), info.data_path, device, &info.common, NVSDK_NGX_Version_API);
		if (NVSDK_NGX_FAILED(result)) {
			print_verbose(vformat("DLSS: NGX didn't start on D3D12 (%s): not an NVIDIA GPU, or its driver is too old.", RendererRD::DLSSNGXInfo::result_text(result)));
			return;
		}
		initialized = true;

		result = NVSDK_NGX_D3D12_GetCapabilityParameters(&parameters);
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
			print_verbose("DLSS: available (D3D12).");
		} else {
			print_verbose(needs_driver ? "DLSS: this GPU needs a newer driver for it." : "DLSS: not available on this GPU (or nvngx_dlss.dll isn't next to the executable).");
		}
	}

	~DLSSBackendD3D12() override {
		if (parameters) {
			NVSDK_NGX_D3D12_DestroyParameters(parameters);
		}
		if (initialized) {
			NVSDK_NGX_D3D12_Shutdown1(driver->device.Get());
		}
	}

	bool is_available() override {
		return available;
	}

	void *create(RDD::CommandBufferID p_command_buffer, const CreateParams &p_params) override {
		CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_command_buffer.id;
		RendererRD::DLSSNGXInfo::apply_preset_hints(parameters);
		NVSDK_NGX_DLSS_Create_Params create_params = RendererRD::DLSSNGXInfo::create_params(p_params.input_size, p_params.output_size);
		NVSDK_NGX_Handle *handle = nullptr;
		NVSDK_NGX_Result result = NGX_D3D12_CREATE_DLSS_EXT(cmd_buf_info->cmd_list.Get(), 1, 1, &handle, parameters, &create_params);
		forget_bindings(cmd_buf_info);
		if (NVSDK_NGX_FAILED(result)) {
			ERR_PRINT(vformat("DLSS: couldn't make the feature for %s -> %s (%s).", p_params.input_size, p_params.output_size, RendererRD::DLSSNGXInfo::result_text(result)));
			return nullptr;
		}
		return handle;
	}

	void evaluate(RDD::CommandBufferID p_command_buffer, void *p_feature, const EvaluateParams &p_params) override {
		CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_command_buffer.id;

		transition(cmd_buf_info, p_params.color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		transition(cmd_buf_info, p_params.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		transition(cmd_buf_info, p_params.motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		if (p_params.reactive.id != 0) {
			transition(cmd_buf_info, p_params.reactive, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		}
		transition(cmd_buf_info, p_params.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		if (!driver->barrier_capabilities.enhanced_barriers_supported) {
			driver->_resource_transitions_flush(cmd_buf_info);
		}

		NVSDK_NGX_D3D12_DLSS_Eval_Params eval = {};
		eval.Feature.pInColor = resource(p_params.color);
		eval.Feature.pInOutput = resource(p_params.output);
		eval.pInDepth = resource(p_params.depth);
		eval.pInMotionVectors = resource(p_params.motion);
		eval.pInBiasCurrentColorMask = p_params.reactive.id != 0 ? resource(p_params.reactive) : nullptr;
		eval.InJitterOffsetX = p_params.jitter.x;
		eval.InJitterOffsetY = p_params.jitter.y;
		eval.InRenderSubrectDimensions.Width = p_params.input_size.width;
		eval.InRenderSubrectDimensions.Height = p_params.input_size.height;
		eval.InReset = p_params.reset ? 1 : 0;
		eval.InMVScaleX = 1.0f;
		eval.InMVScaleY = 1.0f;

		NVSDK_NGX_Result result = NGX_D3D12_EVALUATE_DLSS_EXT(cmd_buf_info->cmd_list.Get(), (NVSDK_NGX_Handle *)p_feature, parameters, &eval);
		forget_bindings(cmd_buf_info);
		if (NVSDK_NGX_FAILED(result)) {
			ERR_PRINT_ONCE(vformat("DLSS: evaluating failed (%s).", RendererRD::DLSSNGXInfo::result_text(result)));
		}
	}

	void release(void *p_feature) override {
		NVSDK_NGX_D3D12_ReleaseFeature((NVSDK_NGX_Handle *)p_feature);
	}
};

RendererRD::DLSSBackend *RendererRD::dlss_backend_create_d3d12(RenderingDeviceDriver *p_driver) {
	return memnew(DLSSBackendD3D12((RenderingDeviceDriverD3D12 *)p_driver));
}

#endif // DLSS_ENABLED
