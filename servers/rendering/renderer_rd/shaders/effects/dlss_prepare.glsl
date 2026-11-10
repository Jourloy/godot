#[compute]

#version 450

#VERSION_DEFINES

// The inputs DLSS wants, from Godot's: motion in render pixels for every pixel (Godot leaves (-1, -1) where nothing
// moving was drawn, the sky: the camera's own motion there, from the reprojection, as FSR does it) and the depth as
// a plain R32F texture (NGX makes its own views of what it's given, which a depth format won't do on D3D12).

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform sampler2D source_velocity;
layout(set = 0, binding = 1) uniform sampler2D source_depth;
layout(rg16f, set = 0, binding = 2) uniform restrict writeonly image2D dest_motion;
layout(r32f, set = 0, binding = 3) uniform restrict writeonly image2D dest_depth;

layout(push_constant, std430) uniform Params {
	mat4 reprojection;
	vec2 size;
	vec2 pad;
}
params;

void main() {
	ivec2 pos = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(pos, ivec2(params.size)))) {
		return;
	}

	float depth = texelFetch(source_depth, pos, 0).r;
	vec2 velocity = texelFetch(source_velocity, pos, 0).xy;
	if (all(lessThanEqual(velocity, vec2(-1.0)))) {
		vec2 uv = (vec2(pos) + 0.5) / params.size;
		vec4 previous = params.reprojection * vec4(uv * 2.0 - 1.0, depth * 2.0 - 1.0, 1.0);
		velocity = 0.5 + (previous.xy / previous.w) * 0.5 - uv;
	}

	imageStore(dest_motion, pos, vec4(velocity * params.size, 0.0, 0.0));
	imageStore(dest_depth, pos, vec4(depth, 0.0, 0.0, 0.0));
}
