// SPDX-License-Identifier: MIT
// The shaders of test_app_rays.c. app_rays.ll is what Apple's compiler makes of them, but for the last three (app_tables.ll):
//   xcrun metal -std=metal3.1 -O2 -S -emit-llvm app_rays.metal -o app_rays.ll
#include <metal_stdlib>
#include <metal_raytracing>
using namespace metal;
using namespace metal::raytracing;

struct Ray { packed_float3 o; float tmin; packed_float3 d; float tmax; };
struct Settings { uint winding, cull, geometry_cull, opacity_cull, opacity, mask, any; };
struct Hit {
    uint type; float t; uint primitive, geometry, instance, user; packed_float2 bary; uint front, data;
    packed_float3 to_object[4], to_world[4], origin, direction;
};
static ray make(Ray r) { return ray(float3(r.o), float3(r.d), r.tmin, r.tmax); }

// one of two primitive acceleration structures, with the primitives' own data
kernel void closest(primitive_acceleration_structure a [[buffer(0)]], primitive_acceleration_structure b [[buffer(1)]],
                    device const Ray *rays [[buffer(2)]], device Hit *out [[buffer(3)]], constant uint &both [[buffer(4)]],
                    uint i [[thread_position_in_grid]]) {
    intersector<triangle_data> x;
    auto h = x.intersect(make(rays[i]), both && (i & 1) ? b : a);
    out[i].type = uint(h.type);
    out[i].t = h.distance;
    if (h.type == intersection_type::none) return;
    out[i].primitive = h.primitive_id;
    out[i].geometry = h.geometry_id;
    out[i].bary = h.triangle_barycentric_coord;
    out[i].front = h.triangle_front_facing;
    out[i].data = *(const device uint *)h.primitive_data;
}
// everything an intersector can be told, and everything it answers
kernel void settings(instance_acceleration_structure as [[buffer(0)]], device const Ray *rays [[buffer(2)]],
                     device Hit *out [[buffer(3)]], constant Settings &s [[buffer(4)]], uint i [[thread_position_in_grid]]) {
    intersector<instancing, triangle_data, world_space_data> x;
    x.set_triangle_front_facing_winding(winding(s.winding));
    x.set_triangle_cull_mode(triangle_cull_mode(s.cull));
    x.set_geometry_cull_mode(geometry_cull_mode(s.geometry_cull));
    x.set_opacity_cull_mode(opacity_cull_mode(s.opacity_cull));
    x.force_opacity(forced_opacity(s.opacity));
    x.accept_any_intersection(s.any != 0);
    auto h = x.intersect(make(rays[i]), as, s.mask);
    out[i].type = uint(h.type);
    out[i].t = h.distance;
    if (h.type == intersection_type::none) return;
    out[i].primitive = h.primitive_id;
    out[i].geometry = h.geometry_id;
    out[i].instance = h.instance_id;
    out[i].user = h.user_instance_id;
    out[i].bary = h.triangle_barycentric_coord;
    out[i].front = h.triangle_front_facing;
    for (uint c = 0; c < 4; c++) {
        out[i].to_object[c] = h.world_to_object_transform[c];
        out[i].to_world[c] = h.object_to_world_transform[c];
    }
}
// The same with a query, which judges what is not opaque: a triangle counts if its number and its instance's add up to an even
// one, and in a box there is a sphere
kernel void query(instance_acceleration_structure as [[buffer(0)]], device const Ray *rays [[buffer(2)]], device Hit *out [[buffer(3)]],
                  constant Settings &s [[buffer(4)]], device const packed_float4 *spheres [[buffer(5)]], uint i [[thread_position_in_grid]]) {
    intersection_params p;
    p.set_triangle_front_facing_winding(winding(s.winding));
    p.set_triangle_cull_mode(triangle_cull_mode(s.cull));
    p.set_geometry_cull_mode(geometry_cull_mode(s.geometry_cull));
    p.set_opacity_cull_mode(opacity_cull_mode(s.opacity_cull));
    p.force_opacity(forced_opacity(s.opacity));
    p.accept_any_intersection(s.any != 0);
    intersection_query<instancing, triangle_data> q(make(rays[i]), as, s.mask, p);
    while (q.next()) {
        const uint n = q.get_candidate_primitive_id() + q.get_candidate_instance_id();
        if (q.get_candidate_intersection_type() == intersection_type::triangle) {
            if (!(n & 1)) q.commit_triangle_intersection();
            continue;
        }
        const float4 ball = spheres[q.get_candidate_primitive_id()];
        const float3 o = q.get_candidate_ray_origin() - ball.xyz, d = q.get_candidate_ray_direction();
        const float a = dot(d, d), b = dot(o, d), c = dot(o, o) - ball.w * ball.w, e = b * b - a * c;
        const float t = (-b - sqrt(max(e, 0.0f))) / a;
        if (e >= 0 && t >= q.get_ray_min_distance() && t < q.get_committed_distance()) q.commit_bounding_box_intersection(t);
    }
    out[i].type = uint(q.get_committed_intersection_type());
    out[i].t = q.get_committed_distance();
    if (q.get_committed_intersection_type() == intersection_type::none) return;
    out[i].primitive = q.get_committed_primitive_id();
    out[i].geometry = q.get_committed_geometry_id();
    out[i].instance = q.get_committed_instance_id();
    out[i].user = q.get_committed_user_instance_id();
    if (q.get_committed_intersection_type() == intersection_type::triangle) {
        out[i].bary = q.get_committed_triangle_barycentric_coord();
        out[i].front = q.is_committed_triangle_front_facing();
    }
    out[i].origin = q.get_committed_ray_origin();
    out[i].direction = q.get_committed_ray_direction();
    for (uint c = 0; c < 4; c++) {
        out[i].to_object[c] = q.get_committed_world_to_object_transform()[c];
        out[i].to_world[c] = q.get_committed_object_to_world_transform()[c];
    }
}
// in an argument buffer, beside a buffer
struct Scene { instance_acceleration_structure as [[id(0)]]; device Hit *out [[id(1)]]; };
kernel void scene(constant Scene &s [[buffer(0)]], device const Ray *rays [[buffer(2)]], uint i [[thread_position_in_grid]]) {
    intersector<instancing> x;
    auto h = x.intersect(make(rays[i]), s.as);
    s.out[i].type = uint(h.type);
    s.out[i].t = h.distance;
    s.out[i].instance = s.as.get_instance_count();
}
// from a fragment function: what a ray straight down from each pixel meets first
struct V { float4 p [[position]]; float2 w; };
vertex V sky(uint i [[vertex_id]]) { float2 p = float2((i << 1) & 2, i & 2); return { float4(p * 2 - 1, 0, 1), p * 2 - 1 }; }
fragment float4 ground(V in [[stage_in]], instance_acceleration_structure as [[buffer(1)]]) {
    intersector<instancing, triangle_data> x;
    auto h = x.intersect(ray(float3(in.w * 4, 20), float3(0, 0, -1)), as);
    return h.type == intersection_type::none ? float4(0, 0, 1, 1) : float4(float(h.instance_id + 1) / 255, h.triangle_front_facing, 0, 1);
}
// what query judges, by functions out of a table instead; the last sphere that was hit is in the ray's payload
[[intersection(triangle, instancing, triangle_data, world_space_data)]]
bool even(uint p [[primitive_id]], uint i [[instance_id]]) { return !((p + i) & 1); }
struct Judged { bool accept [[accept_intersection]]; float t [[distance]]; };
[[intersection(bounding_box, instancing, triangle_data, world_space_data)]]
Judged ball(float3 from [[origin]], float3 d [[direction]], float nearest [[min_distance]], float farthest [[max_distance]],
            uint p [[primitive_id]], ray_data uint &last [[payload]], device const packed_float4 *spheres [[buffer(0)]]) {
    const float4 s = spheres[p];
    const float3 o = from - s.xyz;
    const float a = dot(d, d), b = dot(o, d), c = dot(o, o) - s.w * s.w, e = b * b - a * c;
    const float t = (-b - sqrt(max(e, 0.0f))) / a;
    const bool hit = e >= 0 && t >= nearest && t < farthest;
    if (hit) last = p;
    return {hit, t};
}
kernel void judged(instance_acceleration_structure as [[buffer(0)]], device const Ray *rays [[buffer(2)]],
                   device Hit *out [[buffer(3)]], constant Settings &s [[buffer(4)]],
                   intersection_function_table<instancing, triangle_data, world_space_data> table [[buffer(6)]],
                   uint i [[thread_position_in_grid]]) {
    intersector<instancing, triangle_data, world_space_data> x;
    x.set_triangle_front_facing_winding(winding(s.winding));
    x.set_triangle_cull_mode(triangle_cull_mode(s.cull));
    x.set_geometry_cull_mode(geometry_cull_mode(s.geometry_cull));
    x.set_opacity_cull_mode(opacity_cull_mode(s.opacity_cull));
    x.force_opacity(forced_opacity(s.opacity));
    x.accept_any_intersection(s.any != 0);
    uint last = ~0u;
    auto h = x.intersect(make(rays[i]), as, s.mask, table, last);
    out[i].type = uint(h.type);
    out[i].t = h.distance;
    if (h.type == intersection_type::none) return;
    const bool box = h.type == intersection_type::bounding_box;
    out[i].primitive = box ? last : h.primitive_id;
    out[i].geometry = h.geometry_id;
    out[i].instance = h.instance_id;
    out[i].user = h.user_instance_id;
    out[i].bary = box ? float2(0) : h.triangle_barycentric_coord;
    out[i].front = box ? 0 : h.triangle_front_facing;
    for (uint c = 0; c < 4; c++) {
        out[i].to_object[c] = h.world_to_object_transform[c];
        out[i].to_world[c] = h.object_to_world_transform[c];
    }
}
