/**************************************************************************/
/*  dlss.h                                                                */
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

// NVIDIA DLSS super resolution (and DLAA, the same at 100%), through NVIDIA's NGX SDK. Only built with
// `dlss_sdk_path` (DLSS_ENABLED); the SDK and its library are NVIDIA's and never in this tree.

#ifdef DLSS_ENABLED

#include "core/math/projection.h"
#include "core/templates/paged_allocator.h"
#include "servers/rendering/renderer_rd/shaders/effects/dlss_prepare.glsl.gen.h"
#include "servers/rendering/rendering_device.h"

namespace RendererRD {

// What NGX needs of a rendering driver. One for the driver the game runs on, made the first time DLSS is asked about:
// drivers/d3d12/dlss_d3d12.cpp and drivers/vulkan/dlss_vulkan.cpp, which can reach their command lists and textures.
class DLSSBackend {
public:
	struct CreateParams {
		Size2i input_size;
		Size2i output_size;
	};

	struct EvaluateParams {
		RDD::TextureID color;
		RDD::TextureID depth; // R32F, reversed Z.
		RDD::TextureID motion; // RG16F, render pixels, to where it was the frame before.
		RDD::TextureID reactive; // Optional R8_UNORM current-color bias mask (0 when unused).
		RDD::TextureID output;
		Size2i input_size;
		Size2i output_size;
		Vector2 jitter; // Render pixels.
		bool reset = false;
	};

	virtual bool is_available() = 0;
	// Both are called from inside a driver callback, on the command buffer it gives: NGX records on it.
	virtual void *create(RDD::CommandBufferID p_command_buffer, const CreateParams &p_params) = 0;
	virtual void evaluate(RDD::CommandBufferID p_command_buffer, void *p_feature, const EvaluateParams &p_params) = 0;
	virtual void release(void *p_feature) = 0;
	virtual ~DLSSBackend() {}
};

#ifdef D3D12_ENABLED
DLSSBackend *dlss_backend_create_d3d12(RenderingDeviceDriver *p_driver);
#endif
#ifdef VULKAN_ENABLED
DLSSBackend *dlss_backend_create_vulkan(RenderingDeviceDriver *p_driver);
#endif

// NGX's feature for one size, made by the first callback that runs it. It outlives its context by a few frames: a
// callback recorded for it may not have run yet when the render buffers are let go.
struct DLSSFeature {
	Size2i input_size;
	Size2i output_size;
	void *handle = nullptr;
	bool failed = false; // NGX said no: not asked again.
};

struct DLSSContext {
	DLSSFeature *feature = nullptr;
	bool fresh = true;
	RID motion;
	RID depth;
	RID reactive;

	~DLSSContext();
};

class DLSSEffect {
public:
	// NGX is up on this GPU and driver and DLSS super resolution can run (an NVIDIA RTX card, a recent enough driver,
	// nvngx_dlss next to the executable).
	static bool is_supported();
	// Frees what's left of NGX: from the renderer's destructor, while the device is still there.
	static void shutdown();

	struct Parameters {
		RID color;
		RID opaque_only;
		RID depth;
		RID velocity;
		RID output;
		Size2i internal_size;
		Vector2 jitter;
		Projection reprojection;
		bool reset = false;
	};

	DLSSContext *create_context(Size2i p_input_size, Size2i p_output_size);
	void upscale(DLSSContext *p_context, const Parameters &p_params);

	DLSSEffect();
	~DLSSEffect();

private:
	struct PushConstant {
		float reprojection[16];
		float size[2];
		float pad[2];
	};

	struct CallbackArgs {
		DLSSEffect *owner = nullptr;
		DLSSFeature *feature = nullptr;
		DLSSBackend::EvaluateParams params;
	};

	DlssPrepareShaderRD prepare_shader;
	RID shader_version;
	RID pipeline;
	RID pipeline_reactive;
	PagedAllocator<CallbackArgs, true, 16> args_allocator;

	static void callback(RDD *p_driver, RDD::CommandBufferID p_command_buffer, CallbackArgs *p_args);
};

} // namespace RendererRD

#endif // DLSS_ENABLED
