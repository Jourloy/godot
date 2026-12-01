# RUGS! export template profile (`scons profile=rugs_template.py ...`).
# Strips engine modules unused at runtime by RUGS! while keeping core renderer shader
# feature flags identical to the editor so Shader Baker containers match 1:1.
# The raycast module stays: it is occlusion culling (Embree), which the town's occluders need.

module_camera_enabled = "no"
module_csg_enabled = "no"
module_fbx_enabled = "no"
module_gltf_enabled = "no"
module_godot_physics_2d_enabled = "no"
module_godot_physics_3d_enabled = "no"
module_gridmap_enabled = "no"
module_interactive_music_enabled = "no"
module_jsonrpc_enabled = "no"
module_lightmapper_rd_enabled = "no"
module_mobile_vr_enabled = "no"
module_navigation_2d_enabled = "no"
module_navigation_3d_enabled = "no"
module_openxr_enabled = "no"
module_upnp_enabled = "no"
module_vhacd_enabled = "no"
module_visual_shader_enabled = "no"
module_webrtc_enabled = "no"
module_websocket_enabled = "no"
module_webxr_enabled = "no"
module_xatlas_unwrap_enabled = "no"
