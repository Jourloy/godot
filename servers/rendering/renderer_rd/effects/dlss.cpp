/**************************************************************************/
/*  dlss.cpp                                                              */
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

#include "dlss.h"

#ifdef DLSS_ENABLED

#include "core/os/mutex.h"
#include "core/os/os.h"
#include "core/templates/local_vector.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"

using namespace RendererRD;

namespace {

BinaryMutex backend_mutex;
DLSSBackend *backend = nullptr;
bool backend_tried = false;

// Features let go of, released once the frames that may still run them have been drawn.
struct PendingRelease {
	DLSSFeature *feature = nullptr;
	uint64_t frame = 0;
};
LocalVector<PendingRelease> pending;

DLSSBackend *get_backend() {
	MutexLock lock(backend_mutex);
	if (!backend_tried) {
		backend_tried = true;
		RenderingDevice *rd = RenderingDevice::get_singleton();
		if (rd) {
			const String driver = OS::get_singleton()->get_current_rendering_driver_name();
#ifdef D3D12_ENABLED
			if (driver == "d3d12") {
				backend = dlss_backend_create_d3d12(rd->get_device_driver());
			}
#endif
#ifdef VULKAN_ENABLED
			if (driver == "vulkan") {
				backend = dlss_backend_create_vulkan(rd->get_device_driver());
			}
#endif
		}
	}
	return backend;
}

void release_due(bool p_all) {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	const uint64_t now = rd ? rd->get_frames_drawn() : 0;
	const uint64_t delay = rd ? rd->get_frame_delay() : 0;
	for (uint32_t i = 0; i < pending.size();) {
		if (p_all || now > pending[i].frame + delay + 1) {
			if (pending[i].feature->handle && backend) {
				backend->release(pending[i].feature->handle);
			}
			memdelete(pending[i].feature);
			pending.remove_at_unordered(i);
		} else {
			i++;
		}
	}
}

} // namespace

DLSSContext::~DLSSContext() {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (motion.is_valid()) {
		rd->free_rid(motion);
	}
	if (depth.is_valid()) {
		rd->free_rid(depth);
	}
	if (reactive.is_valid()) {
		rd->free_rid(reactive);
	}
	if (feature) {
		pending.push_back({ feature, rd->get_frames_drawn() });
	}
}

bool DLSSEffect::is_supported() {
	DLSSBackend *b = get_backend();
	return b && b->is_available();
}

void DLSSEffect::shutdown() {
	MutexLock lock(backend_mutex);
	release_due(true);
	if (backend) {
		memdelete(backend);
		backend = nullptr;
	}
	backend_tried = false;
}

DLSSEffect::DLSSEffect() {
	get_backend();
	Vector<String> modes;
	modes.push_back("");
	modes.push_back("\n#define USE_REACTIVE\n");
	prepare_shader.initialize(modes);
	shader_version = prepare_shader.version_create();
	pipeline = RD::get_singleton()->compute_pipeline_create(prepare_shader.version_get_shader(shader_version, 0));
	pipeline_reactive = RD::get_singleton()->compute_pipeline_create(prepare_shader.version_get_shader(shader_version, 1));
}

DLSSEffect::~DLSSEffect() {
	RenderingDevice *rd = RD::get_singleton();
	if (rd) {
		if (pipeline.is_valid()) {
			rd->free_rid(pipeline);
		}
		if (pipeline_reactive.is_valid()) {
			rd->free_rid(pipeline_reactive);
		}
	}
	prepare_shader.version_free(shader_version);
}

DLSSContext *DLSSEffect::create_context(Size2i p_input_size, Size2i p_output_size) {
	DLSSContext *context = memnew(DLSSContext);
	context->feature = memnew(DLSSFeature);
	context->feature->input_size = p_input_size;
	context->feature->output_size = p_output_size;

	RD::TextureFormat tf;
	tf.width = p_input_size.width;
	tf.height = p_input_size.height;
	tf.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT;

	tf.format = RD::DATA_FORMAT_R16G16_SFLOAT;
	context->motion = RD::get_singleton()->texture_create(tf, RD::TextureView());
	RD::get_singleton()->set_resource_name(context->motion, "DLSS motion");

	tf.format = RD::DATA_FORMAT_R32_SFLOAT;
	context->depth = RD::get_singleton()->texture_create(tf, RD::TextureView());
	RD::get_singleton()->set_resource_name(context->depth, "DLSS depth");

	return context;
}

void DLSSEffect::upscale(DLSSContext *p_context, const Parameters &p_params) {
	release_due(false);

	RenderingDevice *rd = RD::get_singleton();
	UniformSetCacheRD *uniform_set_cache = UniformSetCacheRD::get_singleton();
	MaterialStorage *material_storage = MaterialStorage::get_singleton();

	const bool use_reactive = p_params.opaque_only.is_valid();
	if (use_reactive && p_context->reactive.is_null()) {
		RD::TextureFormat tf;
		tf.width = p_params.internal_size.width;
		tf.height = p_params.internal_size.height;
		tf.format = RD::DATA_FORMAT_R8_UNORM;
		tf.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT;
		p_context->reactive = rd->texture_create(tf, RD::TextureView());
		rd->set_resource_name(p_context->reactive, "DLSS reactive");
	}

	RID shader = prepare_shader.version_get_shader(shader_version, use_reactive ? 1 : 0);
	ERR_FAIL_COND(shader.is_null());
	RID sampler = material_storage->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);

	PushConstant push_constant = {};
	MaterialStorage::store_camera(p_params.reprojection, push_constant.reprojection);
	push_constant.size[0] = p_params.internal_size.width;
	push_constant.size[1] = p_params.internal_size.height;

	RD::Uniform u_velocity(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, { sampler, p_params.velocity });
	RD::Uniform u_depth(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 1, { sampler, p_params.depth });
	RD::Uniform u_motion(RD::UNIFORM_TYPE_IMAGE, 2, { p_context->motion });
	RD::Uniform u_depth_out(RD::UNIFORM_TYPE_IMAGE, 3, { p_context->depth });

	RID uniform_set;
	if (use_reactive) {
		RD::Uniform u_opaque(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 4, { sampler, p_params.opaque_only });
		RD::Uniform u_color(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 5, { sampler, p_params.color });
		RD::Uniform u_reactive_out(RD::UNIFORM_TYPE_IMAGE, 6, { p_context->reactive });
		uniform_set = uniform_set_cache->get_cache(shader, 0, u_velocity, u_depth, u_motion, u_depth_out, u_opaque, u_color, u_reactive_out);
	} else {
		uniform_set = uniform_set_cache->get_cache(shader, 0, u_velocity, u_depth, u_motion, u_depth_out);
	}

	RD::ComputeListID compute_list = rd->compute_list_begin();
	rd->compute_list_bind_compute_pipeline(compute_list, use_reactive ? pipeline_reactive : pipeline);
	rd->compute_list_bind_uniform_set(compute_list, uniform_set, 0);
	rd->compute_list_set_push_constant(compute_list, &push_constant, sizeof(PushConstant));
	rd->compute_list_dispatch_threads(compute_list, p_params.internal_size.width, p_params.internal_size.height, 1);
	rd->compute_list_end();

	CallbackArgs *args = args_allocator.alloc();
	args->owner = this;
	args->feature = p_context->feature;
	args->params.color = rd->texture_get_driver_id(p_params.color);
	args->params.depth = rd->texture_get_driver_id(p_context->depth);
	args->params.motion = rd->texture_get_driver_id(p_context->motion);
	args->params.reactive = use_reactive ? rd->texture_get_driver_id(p_context->reactive) : RDD::TextureID();
	args->params.output = rd->texture_get_driver_id(p_params.output);
	args->params.input_size = p_params.internal_size;
	args->params.jitter = p_params.jitter;
	args->params.reset = p_params.reset || p_context->fresh;
	p_context->fresh = false;

	RD::CallbackResource resources[5];
	int resource_count = 0;
	resources[resource_count++] = { p_params.color, RD::CALLBACK_RESOURCE_TYPE_TEXTURE, RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE };
	resources[resource_count++] = { p_context->depth, RD::CALLBACK_RESOURCE_TYPE_TEXTURE, RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE };
	resources[resource_count++] = { p_context->motion, RD::CALLBACK_RESOURCE_TYPE_TEXTURE, RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE };
	if (use_reactive) {
		resources[resource_count++] = { p_context->reactive, RD::CALLBACK_RESOURCE_TYPE_TEXTURE, RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE };
	}
	resources[resource_count++] = { p_params.output, RD::CALLBACK_RESOURCE_TYPE_TEXTURE, RD::CALLBACK_RESOURCE_USAGE_STORAGE_IMAGE_READ_WRITE };
	rd->driver_callback_add((RDD::DriverCallback)DLSSEffect::callback, args, VectorView<RD::CallbackResource>(resources, resource_count));
}

void DLSSEffect::callback(RDD *p_driver, RDD::CommandBufferID p_command_buffer, CallbackArgs *p_args) {
	DLSSFeature *feature = p_args->feature;
	if (backend) {
		if (!feature->handle && !feature->failed) {
			DLSSBackend::CreateParams create;
			create.input_size = feature->input_size;
			create.output_size = feature->output_size;
			feature->handle = backend->create(p_command_buffer, create);
			feature->failed = !feature->handle;
		}
		if (feature->handle) {
			p_args->params.output_size = feature->output_size;
			backend->evaluate(p_command_buffer, feature->handle, p_args->params);
		}
	}
	p_args->owner->args_allocator.free(p_args);
}

#endif // DLSS_ENABLED
