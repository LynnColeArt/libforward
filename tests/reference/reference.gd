extends SceneTree
## Stock-only adapter for the Forward+ fixture. All scene objects use server RIDs.

const SIZE := 640
const WARMUP := 24
const STEP := 1.0 / 60.0
const TEXTURE_SIZE := 256
const PATCH := Rect2i(112, 112, 16, 16)
const TILE_SHADER := """
shader_type spatial;
uniform sampler2D base_map : source_color, filter_nearest;
uniform sampler2D normal_tex : hint_normal, filter_nearest;
void fragment() {
    ALBEDO = texture(base_map, UV).rgb;
    NORMAL_MAP = texture(normal_tex, UV).rgb;
    float region = step(0.5, UV.x);
    METALLIC = mix(0.05, 0.85, region);
    ROUGHNESS = mix(0.75, 0.24, region);
}
"""
const CUTOUT_SHADER := """
shader_type spatial;
render_mode cull_disabled;
void fragment() {
    vec2 cell = fract(UV * vec2(7.0, 5.0));
    ALBEDO = vec3(0.15, 0.68, 0.28);
    ROUGHNESS = 0.72;
    ALPHA = float(cell.x < 0.65 && cell.y < 0.65);
    ALPHA_SCISSOR_THRESHOLD = 0.5;
}
"""
const BLEND_SHADER := """
shader_type spatial;
render_mode cull_disabled, shadows_disabled;
void fragment() {
    ALBEDO = vec3(0.12, 0.27, 0.82);
    ROUGHNESS = 0.45;
    ALPHA = 0.48;
}
"""
const RECEIVER_SHADER := """
shader_type spatial;
uniform vec4 receiver_color : source_color, color_conversion_disabled = vec4(0.34, 0.35, 0.37, 1.0);
uniform float receiver_roughness = 0.88;
void fragment() {
    ALBEDO = receiver_color.rgb;
    ROUGHNESS = receiver_roughness;
}
"""

var owned: Array[RID] = []
var scenario: RID
var camera: RID
var viewport: RID
var tile: RID
var tile_mesh: RID
var base_texture: RID
var base_image: Image
var tile_arrays: Array
var public_meshes := []
var material_ids := {}
var mesh_ids := {}
var instance_ids := {}
var fixture := {
    "version": 1, "size": Vector2i(SIZE, SIZE), "step": STEP,
    "materials": [], "meshes": [], "textures": [], "instances": [], "lights": [],
}


func _initialize() -> void:
    run.call_deferred()


func own(rid: RID) -> RID:
    assert(rid.is_valid())
    owned.append(rid)
    return rid


func material(code: String) -> RID:
    var shader := own(RenderingServer.shader_create())
    RenderingServer.shader_set_code(shader, code)
    var result := own(RenderingServer.material_create())
    RenderingServer.material_set_shader(result, shader)
    material_ids[result] = fixture.materials.size()
    fixture.materials.append({"code": code, "textures": {}})
    return result


func make_arrays(vertices: PackedVector3Array, uv: PackedVector2Array,
        indices: PackedInt32Array) -> Array:
    var normals := PackedVector3Array()
    var tangents := PackedFloat32Array()
    for i in vertices.size():
        normals.append(Vector3(0.03, -0.06, 1.0).normalized())
        tangents.append_array(PackedFloat32Array([1.0, 0.0, -0.03, 1.0]))
    var arrays := []
    arrays.resize(RenderingServer.ARRAY_MAX)
    arrays[RenderingServer.ARRAY_VERTEX] = vertices
    arrays[RenderingServer.ARRAY_NORMAL] = normals
    arrays[RenderingServer.ARRAY_TANGENT] = tangents
    arrays[RenderingServer.ARRAY_TEX_UV] = uv
    arrays[RenderingServer.ARRAY_INDEX] = indices
    return arrays


func mesh_from(arrays: Array, surface_material: RID) -> RID:
    var mesh := own(RenderingServer.mesh_create())
    RenderingServer.mesh_add_surface_from_arrays(mesh, RenderingServer.PRIMITIVE_TRIANGLES,
        arrays, [], {}, RenderingServer.ARRAY_FLAG_USE_DYNAMIC_UPDATE)
    RenderingServer.mesh_surface_set_material(mesh, 0, surface_material)
    mesh_ids[mesh] = {"slot": fixture.meshes.size(), "material": material_ids[surface_material], "arrays": arrays}
    fixture.meshes.append({})
    public_meshes.append({})
    return mesh


func instance(base: RID, position: Vector3) -> RID:
    var rid := own(RenderingServer.instance_create())
    RenderingServer.instance_set_base(rid, base)
    RenderingServer.instance_set_scenario(rid, scenario)
    var pose := Transform3D(Basis.IDENTITY, position)
    RenderingServer.instance_set_transform(rid, pose)
    if mesh_ids.has(base):
        instance_ids[rid] = fixture.instances.size()
        fixture.instances.append({"mesh": mesh_ids[base].slot, "pose": pose})
    return rid


func quad(width: float, height: float) -> Array:
    var w := width * 0.5
    var h := height * 0.5
    return make_arrays(PackedVector3Array([
        Vector3(-w, -h, 0), Vector3(-w, h, 0), Vector3(w, h, 0), Vector3(w, -h, 0)
    ]), PackedVector2Array([Vector2(0, 1), Vector2(0, 0), Vector2(1, 0), Vector2(1, 1)]),
        PackedInt32Array([0, 1, 2, 0, 2, 3]))


func make_tile() -> void:
    var surface_material := material(TILE_SHADER)
    base_image = Image.create_empty(TEXTURE_SIZE, TEXTURE_SIZE, false, Image.FORMAT_RGBA8)
    var normal_map := Image.create_empty(TEXTURE_SIZE, TEXTURE_SIZE, false, Image.FORMAT_RGBA8)
    for y in TEXTURE_SIZE:
        for x in TEXTURE_SIZE:
            var stripe := (x / 32 + y / 64) % 2
            base_image.set_pixel(x, y, Color8(147 + 25 * stripe, 93 + 20 * stripe, 65))
            normal_map.set_pixel(x, y, Color8(97 if (x / 24) % 2 == 0 else 163, 139, 246))
    base_texture = own(RenderingServer.texture_2d_create(base_image))
    var normal_texture := own(RenderingServer.texture_2d_create(normal_map))
    RenderingServer.material_set_param(surface_material, &"base_map", base_texture)
    RenderingServer.material_set_param(surface_material, &"normal_tex", normal_texture)
    fixture.textures.append({"size": base_image.get_size(), "rgba": base_image.get_data()})
    fixture.textures.append({"size": normal_map.get_size(), "rgba": normal_map.get_data()})
    fixture.materials[material_ids[surface_material]].textures = {"base_map": 0, "normal_tex": 1}

    var vertices := PackedVector3Array()
    var uv := PackedVector2Array()
    var indices := PackedInt32Array()
    for y in 4:
        for x in 4:
            var edge := x == 0 or x == 3 or y == 0 or y == 3
            var z := 0.0 if edge else 0.12
            z += float(x + y * 4) * 0.000003
            vertices.append(Vector3([-1.1, -0.98, 0.98, 1.1][x],
                [-0.87, -0.75, 0.75, 0.87][y], z))
            uv.append(Vector2([0.0, 0.06, 0.94, 1.0][x], [1.0, 0.93, 0.07, 0.0][y]))
            if x < 3 and y < 3:
                var i := y * 4 + x
                indices.append_array(PackedInt32Array([i, i + 4, i + 5, i, i + 5, i + 1]))
    tile_arrays = make_arrays(vertices, uv, indices)
    tile_mesh = mesh_from(tile_arrays, surface_material)
    tile = instance(tile_mesh, Vector3(-0.34, 0.06, 0.08))


func add_light(settings: Dictionary) -> void:
    var light: RID
    if settings.kind == "directional":
        light = own(RenderingServer.directional_light_create())
    else:
        light = own(RenderingServer.spot_light_create())
        RenderingServer.light_set_param(light, RenderingServer.LIGHT_PARAM_RANGE, settings.range)
        RenderingServer.light_set_param(light, RenderingServer.LIGHT_PARAM_SPOT_ANGLE, settings.angle)
    RenderingServer.light_set_shadow(light, settings.shadow)
    RenderingServer.light_set_param(light, RenderingServer.LIGHT_PARAM_ENERGY, settings.energy)
    RenderingServer.instance_set_transform(instance(light, Vector3.ZERO), settings.pose)
    fixture.lights.append(settings)


func setup_fixture() -> void:
    scenario = own(RenderingServer.scenario_create())
    var environment := own(RenderingServer.environment_create())
    fixture.environment = {"background": Color(0.09, 0.10, 0.13),
        "ambient": Color.WHITE, "ambient_energy": 0.20, "exposure": 1.0, "white": 1.0}
    RenderingServer.environment_set_background(environment, RenderingServer.ENV_BG_COLOR)
    RenderingServer.environment_set_bg_color(environment, fixture.environment.background)
    RenderingServer.environment_set_ambient_light(environment, fixture.environment.ambient,
        RenderingServer.ENV_AMBIENT_SOURCE_COLOR, fixture.environment.ambient_energy, 0.0)
    RenderingServer.environment_set_tonemap(environment, RenderingServer.ENV_TONE_MAPPER_LINEAR,
        fixture.environment.exposure, fixture.environment.white)
    RenderingServer.scenario_set_environment(scenario, environment)

    camera = own(RenderingServer.camera_create())
    var camera_pose := Transform3D(Basis.IDENTITY, Vector3(0, 0, 6))
    fixture.camera = {"size": 4.6, "near": 0.05, "far": 30.0, "pose": camera_pose}
    RenderingServer.camera_set_orthogonal(camera, fixture.camera.size, fixture.camera.near, fixture.camera.far)
    RenderingServer.camera_set_transform(camera, camera_pose)

    var receiver := material(RECEIVER_SHADER)
    var receiver_color := Color(0.34, 0.35, 0.37)
    RenderingServer.material_set_param(receiver, &"receiver_color", receiver_color)
    RenderingServer.material_set_param(receiver, &"receiver_roughness", 0.88)
    fixture.materials[material_ids[receiver]].colors = {"receiver_color": receiver_color}
    fixture.materials[material_ids[receiver]].floats = {"receiver_roughness": 0.88}
    instance(mesh_from(quad(4.1, 3.6), receiver), Vector3(0, 0, -0.40))
    make_tile()
    instance(mesh_from(quad(0.93, 1.06), material(CUTOUT_SHADER)), Vector3(0.98, 0.56, 0.48))
    instance(mesh_from(quad(1.15, 0.79), material(BLEND_SHADER)), Vector3(0.67, -0.58, 0.64))

    var sun_pose := Transform3D(Basis.IDENTITY, Vector3(-2.2, 3.5, 5.0)).looking_at(Vector3.ZERO)
    add_light({"kind": "directional", "shadow": true, "energy": 1.5, "pose": sun_pose})
    var spot_pose := Transform3D(Basis.IDENTITY, Vector3(1.5, -2.0, 3.2)).looking_at(Vector3.ZERO)
    add_light({"kind": "spot", "shadow": true, "energy": 4.0,
        "range": 9.0, "angle": 38.0, "pose": spot_pose})

    viewport = own(RenderingServer.viewport_create())
    RenderingServer.viewport_set_size(viewport, SIZE, SIZE)
    RenderingServer.viewport_set_disable_2d(viewport, true)
    RenderingServer.viewport_set_scaling_3d_scale(viewport, 1.0)
    RenderingServer.viewport_set_msaa_3d(viewport, RenderingServer.VIEWPORT_MSAA_DISABLED)
    RenderingServer.viewport_set_use_taa(viewport, false)
    RenderingServer.viewport_set_scenario(viewport, scenario)
    RenderingServer.viewport_attach_camera(viewport, camera)
    fixture.shadow_atlas_size = 2048
    fixture.shadow_atlas_16_bits = false
    RenderingServer.viewport_set_positional_shadow_atlas_size(viewport,
        fixture.shadow_atlas_size, fixture.shadow_atlas_16_bits)
    RenderingServer.viewport_set_update_mode(viewport, RenderingServer.VIEWPORT_UPDATE_ALWAYS)
    RenderingServer.viewport_set_measure_render_time(viewport, true)
    RenderingServer.viewport_set_active(viewport, true)


func geometry_metrics() -> Dictionary:
    var actual := RenderingServer.mesh_surface_get_arrays(tile_mesh, 0)
    var src_vertices: PackedVector3Array = tile_arrays[RenderingServer.ARRAY_VERTEX]
    var src_normals: PackedVector3Array = tile_arrays[RenderingServer.ARRAY_NORMAL]
    var actual_vertices: PackedVector3Array = actual[RenderingServer.ARRAY_VERTEX]
    var actual_normals: PackedVector3Array = actual[RenderingServer.ARRAY_NORMAL]
    var max_error := 0.0
    var min_dot := 1.0
    var indices_match: bool = actual[RenderingServer.ARRAY_INDEX] == tile_arrays[RenderingServer.ARRAY_INDEX]
    for i in src_vertices.size():
        max_error = maxf(max_error, src_vertices[i].distance_to(actual_vertices[i]))
        min_dot = minf(min_dot, src_normals[i].dot(actual_normals[i]))
    return {"max_position_error_m": max_error, "min_normal_dot": min_dot,
        "indices_match": indices_match}


func edit_fixture() -> void:
    # Stock texture storage takes a full image, using the same logical patch in both hosts.
    var color := Color8(38, 166, 215)
    base_image.fill_rect(PATCH, color)
    RenderingServer.texture_2d_update(base_texture, base_image, 0)
    var vertices: PackedVector3Array = tile_arrays[RenderingServer.ARRAY_VERTEX]
    vertices[0].x -= 0.19
    tile_arrays[RenderingServer.ARRAY_VERTEX] = vertices
    var vertex_bytes := PackedVector3Array([vertices[0]]).to_byte_array()
    RenderingServer.mesh_surface_update_vertex_region(tile_mesh, 0, 0, vertex_bytes)
    var bounds := AABB(Vector3(-1.30, -0.88, -0.01), Vector3(2.41, 1.76, 0.15))
    var tile_pose := Transform3D(Basis.IDENTITY, Vector3(-0.31, 0.08, 0.11))
    var camera_pose := Transform3D(Basis.IDENTITY, Vector3(0.11, -0.08, 6.0))
    RenderingServer.instance_set_custom_aabb(tile, bounds)
    RenderingServer.instance_set_transform(tile, tile_pose)
    RenderingServer.camera_set_transform(camera, camera_pose)
    fixture.edit = {"texture": 0, "rect": PATCH, "color": color, "mesh": mesh_ids[tile_mesh].slot,
        "vertices": vertex_bytes, "instance": instance_ids[tile], "bounds": bounds,
        "pose": tile_pose, "camera": camera_pose}


func vector_data(value: Vector3) -> Array:
    return [value.x, value.y, value.z]


func color_data(value: Color) -> Array:
    return [value.r, value.g, value.b, value.a]


func pose_data(value: Transform3D) -> Array:
    return [vector_data(value.basis.x), vector_data(value.basis.y),
        vector_data(value.basis.z), vector_data(value.origin)]


func record_surfaces() -> void:
    for mesh: RID in mesh_ids:
        var mapping: Dictionary = mesh_ids[mesh]
        var surface := RenderingServer.mesh_get_surface(mesh, 0)
        surface["material"] = mapping.material
        fixture.meshes[mapping.slot] = surface
        var arrays: Array = mapping.arrays
        var positions := Array(arrays[RenderingServer.ARRAY_VERTEX]).map(vector_data)
        var normals := Array(arrays[RenderingServer.ARRAY_NORMAL]).map(vector_data)
        var uv := Array(arrays[RenderingServer.ARRAY_TEX_UV]).map(func(point: Vector2) -> Array:
            return [point.x, point.y])
        public_meshes[mapping.slot] = {"material": mapping.material, "positions": positions,
            "normals": normals, "uv": uv, "tangents": Array(arrays[RenderingServer.ARRAY_TANGENT]),
            "indices": Array(arrays[RenderingServer.ARRAY_INDEX])}


func save_public_fixture(path: String) -> Error:
    var data := fixture.duplicate(true)
    data.size = [SIZE, SIZE]
    data.meshes = public_meshes
    for settings: Dictionary in data.materials:
        if settings.has("colors"):
            for name: String in settings.colors:
                settings.colors[name] = color_data(settings.colors[name])
    for texture: Dictionary in data.textures:
        texture.size = [texture.size.x, texture.size.y]
        texture.rgba = Marshalls.raw_to_base64(texture.rgba)
    for object: Dictionary in data.instances:
        object.pose = pose_data(object.pose)
    for light: Dictionary in data.lights:
        light.pose = pose_data(light.pose)
        light.color = color_data(Color.WHITE)
    data.camera.pose = pose_data(data.camera.pose)
    data.environment.background = color_data(data.environment.background)
    data.environment.ambient = color_data(data.environment.ambient)
    var rect: Rect2i = data.edit.rect
    data.edit.rect = [rect.position.x, rect.position.y, rect.size.x, rect.size.y]
    var color: Color = data.edit.color
    data.edit.color = [color.r8, color.g8, color.b8, color.a8]
    data.edit.vertices = vector_data(tile_arrays[RenderingServer.ARRAY_VERTEX][0])
    data.edit.bounds = [vector_data(data.edit.bounds.position), vector_data(data.edit.bounds.size)]
    data.edit.pose = pose_data(data.edit.pose)
    data.edit.camera = pose_data(data.edit.camera)
    var file := FileAccess.open(path, FileAccess.WRITE)
    if file == null:
        return FileAccess.get_open_error()
    file.store_string(JSON.stringify(data, "", true, true))
    return file.get_error()




func render_frame() -> float:
    var start := Time.get_ticks_usec()
    RenderingServer.force_draw(false, STEP)
    return (Time.get_ticks_usec() - start) / 1000.0


func save_capture(path: String) -> Error:
    var image := RenderingServer.texture_2d_get(RenderingServer.viewport_get_texture(viewport))
    if image == null or image.get_size() != Vector2i(SIZE, SIZE):
        return ERR_CANT_ACQUIRE_RESOURCE
    return image.save_png(path)


func local_device_probe() -> Dictionary:
    # This device has no surface, but uses the stock application's Vulkan context.
    var device := RenderingServer.create_local_rendering_device()
    if device == null:
        return {}
    var format := RDTextureFormat.new()
    format.format = RenderingDevice.DATA_FORMAT_R8G8B8A8_UNORM
    format.width = 8
    format.height = 8
    format.usage_bits = (RenderingDevice.TEXTURE_USAGE_CAN_COPY_TO_BIT
        | RenderingDevice.TEXTURE_USAGE_CAN_COPY_FROM_BIT)
    var texture := device.texture_create(format, RDTextureView.new())
    var expected := [PackedByteArray([255, 0, 0, 255]), PackedByteArray([0, 255, 0, 255])]
    var fence_ms: Array[float] = []
    var passed := texture.is_valid()
    if passed:
        for i in expected.size():
            var color := Color.RED if i == 0 else Color.GREEN
            if device.texture_clear(texture, color, 0, 1, 0, 1) != OK:
                passed = false
                break
            device.submit()
            var start := Time.get_ticks_usec()
            device.sync()
            fence_ms.append((Time.get_ticks_usec() - start) / 1000.0)
            var pixels := device.texture_get_data(texture, 0)
            if pixels.size() != format.width * format.height * 4:
                passed = false
                break
            for offset in range(0, pixels.size(), 4):
                if pixels.slice(offset, offset + 4) != expected[i]:
                    passed = false
                    break
            if not passed:
                break
        device.free_rid(texture)
        device.submit()
        device.sync()
    device.free()
    return {"clear_frames": expected.size(), "sync_wait_ms": fence_ms} if passed else {}


func distribution(values: Array[float]) -> Dictionary:
    values.sort()
    var half := values.size() / 2
    var median := values[half]
    if values.size() % 2 == 0:
        median = 0.5 * (values[half] + values[half - 1])
    return {"median": median, "p95": values[ceili(0.95 * values.size()) - 1]}


func finish(code: int) -> void:
    for i in range(owned.size() - 1, -1, -1):
        RenderingServer.free_rid(owned[i])
    quit(code)


func run() -> void:
    var args := OS.get_cmdline_user_args()
    if args.size() != 2 or int(args[1]) < 2:
        push_error("Expected an output directory and sample count of at least two")
        quit(1)
        return
    RenderingServer.render_loop_enabled = false
    setup_fixture()
    for i in WARMUP:
        render_frame()
    var cpu_ms: Array[float] = []
    var viewport_cpu_ms: Array[float] = []
    var gpu_ms: Array[float] = []
    for i in int(args[1]):
        cpu_ms.append(render_frame())
        viewport_cpu_ms.append(RenderingServer.viewport_get_measured_render_time_cpu(viewport))
        gpu_ms.append(RenderingServer.viewport_get_measured_render_time_gpu(viewport))
    var geometry := geometry_metrics()
    if save_capture(args[0].path_join("baseline.png")) != OK:
        finish(1)
        return

    record_surfaces()
    fixture.baseline_frames = WARMUP + gpu_ms.size()
    var edit_start := Time.get_ticks_usec()
    edit_fixture()
    var update_ms := (Time.get_ticks_usec() - edit_start) / 1000.0
    render_frame()
    var edited_geometry := geometry_metrics()
    if save_capture(args[0].path_join("edited.png")) != OK:
        finish(1)
        return

    var replay := FileAccess.open(args[0].path_join("fixture.variant"), FileAccess.WRITE)
    if replay == null:
        finish(1)
        return
    replay.store_buffer(var_to_bytes(fixture))
    replay.close()
    if save_public_fixture(args[0].path_join("scene.json")) != OK:
        finish(1)
        return
    var local_rd := local_device_probe()
    if local_rd.is_empty():
        push_error("Local Vulkan RenderingDevice clear/readback failed")
        finish(1)
        return
    var adapter := RenderingServer.get_video_adapter_type()
    var adapter_type := "unsupported"
    if adapter == RenderingDevice.DEVICE_TYPE_DISCRETE_GPU:
        adapter_type = "discrete"
    elif adapter == RenderingDevice.DEVICE_TYPE_INTEGRATED_GPU:
        adapter_type = "integrated"
    var report := {
        "renderer": RenderingServer.get_current_rendering_method(),
        "driver": RenderingServer.get_current_rendering_driver_name(),
        "adapter": RenderingServer.get_video_adapter_name(),
        "adapter_type": adapter_type,
        "adapter_api_version": RenderingServer.get_video_adapter_api_version(),
        "capture": {"size": [SIZE, SIZE], "format": "RGB8 PNG, Godot viewport output"},
        "local_rd": local_rd,
        "warmup_count": WARMUP,
        "sample_count": gpu_ms.size(),
        "force_draw_cpu_ms": distribution(cpu_ms),
        "viewport_cpu_ms": distribution(viewport_cpu_ms),
        "gpu_ms": distribution(gpu_ms),
        "single_edit_update_cpu_ms": update_ms,
        "max_position_error_m": maxf(geometry.max_position_error_m, edited_geometry.max_position_error_m),
        "min_normal_dot": minf(geometry.min_normal_dot, edited_geometry.min_normal_dot),
        "indices_match": geometry.indices_match and edited_geometry.indices_match,
    }
    var file := FileAccess.open(args[0].path_join("report.json"), FileAccess.WRITE)
    if file == null:
        finish(1)
        return
    file.store_string(JSON.stringify(report, "  ") + "\n")
    file.close()
    finish(0)
