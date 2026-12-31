// SPDX-License-Identifier: GPL-3.0-only
// One shader for each stage a pipeline can have, chosen with -D. test_elf_aot.py compiles them for elf_aot_radv.c and
// elf_aot_client.c: they only have to give the driver's compiler something of every kind to do.
#version 460
#if defined(TASK) || defined(MESH)
#extension GL_EXT_mesh_shader : require
#elif defined(RAYGEN) || defined(MISS) || defined(CLOSEST) || defined(ANYHIT) || defined(INTERSECTION) || defined(CALLABLE)
#extension GL_EXT_ray_tracing : require
#endif
layout(set = 0, binding = 0) uniform Frame { mat4 view; vec4 planes[6]; vec4 eye; uint count; } frame;
layout(set = 0, binding = 1) buffer Items { vec4 item[]; } items;
layout(set = 0, binding = 2) uniform sampler2D picture;
layout(push_constant) uniform Push { vec4 color; uint first; } push;
float light(vec3 n, vec3 at)
{
    float sum = 0.05;
    for (uint i = 0; i < min(frame.count, 32); ++i) {
        const vec3 d = items.item[push.first + i].xyz - at;
        sum += items.item[push.first + i].w * max(dot(n, normalize(d)), 0) / (1 + dot(d, d));
    }
    return sum;
}

#if defined(VERTEX)
layout(location = 0) in vec3 place;
layout(location = 1) in vec3 normal;
layout(location = 2) in vec2 uv;
layout(location = 0) out vec3 n;
layout(location = 1) out vec3 at;
layout(location = 2) out vec2 t;
void main()
{
    at = place + items.item[gl_InstanceIndex].xyz;
    n = normalize(mat3(frame.view) * normal);
    t = uv * push.color.xy + push.color.zw;
    gl_Position = frame.view * vec4(at, 1);
    gl_PointSize = 2;
}

#elif defined(CONTROL)
layout(vertices = 3) out;
layout(location = 0) in vec3 n[];
layout(location = 1) in vec3 at[];
layout(location = 2) in vec2 t[];
layout(location = 0) out vec3 on[];
layout(location = 1) out vec3 oat[];
layout(location = 2) out vec2 ot[];
void main()
{
    on[gl_InvocationID] = n[gl_InvocationID];
    oat[gl_InvocationID] = at[gl_InvocationID];
    ot[gl_InvocationID] = t[gl_InvocationID];
    gl_out[gl_InvocationID].gl_Position = gl_in[gl_InvocationID].gl_Position;
    if (gl_InvocationID == 0) {
        bool out_of_view = false;
        for (int i = 0; i < 6; ++i) {
            bool all_behind = true;
            for (int k = 0; k < 3; ++k) all_behind = all_behind && dot(frame.planes[i], vec4(at[k], 1)) < 0;
            out_of_view = out_of_view || all_behind;
        }
        for (int i = 0; i < 3; ++i) gl_TessLevelOuter[i] = out_of_view ? 0 : clamp(64 / distance(at[i], frame.eye.xyz), 1, 64);
        gl_TessLevelInner[0] = (gl_TessLevelOuter[0] + gl_TessLevelOuter[1] + gl_TessLevelOuter[2]) / 3;
    }
}

#elif defined(EVALUATION)
layout(triangles, fractional_odd_spacing, ccw) in;
layout(location = 0) in vec3 n[];
layout(location = 1) in vec3 at[];
layout(location = 2) in vec2 t[];
layout(location = 0) out vec3 on;
layout(location = 1) out vec3 oat;
layout(location = 2) out vec2 ot;
void main()
{
    ot = t[0] * gl_TessCoord.x + t[1] * gl_TessCoord.y + t[2] * gl_TessCoord.z;
    on = normalize(n[0] * gl_TessCoord.x + n[1] * gl_TessCoord.y + n[2] * gl_TessCoord.z);
    oat = at[0] * gl_TessCoord.x + at[1] * gl_TessCoord.y + at[2] * gl_TessCoord.z + on * textureLod(picture, ot, 0).x;
    gl_Position = frame.view * vec4(oat, 1);
}

#elif defined(GEOMETRY)
layout(triangles, invocations = 2) in;
layout(triangle_strip, max_vertices = 6) out;
layout(location = 0) in vec3 n[];
layout(location = 1) in vec3 at[];
layout(location = 2) in vec2 t[];
layout(location = 0) out vec3 on;
layout(location = 1) out vec3 oat;
layout(location = 2) out vec2 ot;
void main()
{
    for (int side = 0; side < 2; ++side) {
        for (int i = 0; i < 3; ++i) {
            on = side == 0 ? n[i] : -n[i];
            oat = at[i] + on * push.color.x * float(gl_InvocationID);
            ot = t[i];
            gl_Position = frame.view * vec4(oat, 1);
            gl_Layer = gl_InvocationID;
            gl_PrimitiveID = gl_PrimitiveIDIn * 2 + side;
            EmitVertex();
        }
        EndPrimitive();
    }
}

#elif defined(FRAGMENT)
layout(location = 0) in vec3 n;
layout(location = 1) in vec3 at;
layout(location = 2) in vec2 t;
layout(location = 0) out vec4 color;
void main()
{
    const vec4 c = texture(picture, t) * push.color;
    if (c.a < 0.1) discard;
    color = vec4(c.rgb * light(normalize(n), at) + fwidth(t.x), c.a);
}

#elif defined(COMPUTE)
layout(local_size_x = 8, local_size_y = 8) in;
shared vec4 group[64];
void main()
{
    group[gl_LocalInvocationIndex] = textureLod(picture, vec2(gl_GlobalInvocationID.xy) / 256, 0);
    memoryBarrierShared(); barrier();
    vec4 sum = vec4(0);
    for (int i = 0; i < 64; ++i) sum += group[i] * exp(-float(i & 7));
    items.item[gl_GlobalInvocationID.x + gl_GlobalInvocationID.y * 256] = sum * push.color + light(vec3(0, 1, 0), sum.xyz);
}

#elif defined(TASK)
layout(local_size_x = 32) in;
struct Work { uint which[32]; };
taskPayloadSharedEXT Work work;
shared uint used;
void main()
{
    if (gl_LocalInvocationIndex == 0) used = 0;
    memoryBarrierShared(); barrier();
    const uint i = gl_GlobalInvocationID.x;
    if (dot(frame.planes[0], vec4(items.item[i].xyz, 1)) > -items.item[i].w) work.which[atomicAdd(used, 1)] = i;
    memoryBarrierShared(); barrier();
    EmitMeshTasksEXT(used, 1, 1);
}

#elif defined(MESH)
layout(local_size_x = 32) in;
layout(triangles, max_vertices = 64, max_primitives = 62) out;
struct Work { uint which[32]; };
taskPayloadSharedEXT Work work;
layout(location = 0) out vec3 n[];
layout(location = 1) out vec3 at[];
layout(location = 2) out vec2 t[];
void main()
{
    SetMeshOutputsEXT(64, 62);
    const vec3 middle = items.item[work.which[gl_WorkGroupID.x]].xyz;
    for (uint k = 0; k < 2; ++k) {
        const uint i = gl_LocalInvocationIndex * 2 + k;
        const float angle = float(i) * 0.1;
        const vec3 side = vec3(cos(angle), float(k), sin(angle));
        n[i] = side;
        at[i] = middle + side;
        t[i] = vec2(angle, k);
        gl_MeshVerticesEXT[i].gl_Position = frame.view * vec4(middle + side, 1);
        if (i < 62) gl_PrimitiveTriangleIndicesEXT[i] = uvec3(i, i + 1, i + 2);
    }
}

#elif defined(RAYGEN)
layout(set = 0, binding = 3) uniform accelerationStructureEXT scene;
layout(location = 0) rayPayloadEXT vec4 found;
void main()
{
    vec4 sum = vec4(0);
    vec3 from = frame.eye.xyz, along = normalize(vec3(vec2(gl_LaunchIDEXT.xy) / vec2(gl_LaunchSizeEXT.xy) * 2 - 1, 1));
    for (int bounce = 0; bounce < 4; ++bounce) {
        traceRayEXT(scene, gl_RayFlagsNoneEXT, 0xff, 0, 0, 0, from, 0.001, along, 1000, 0);
        sum += found;
        if (found.w <= 0) break;
        from += along * found.w;
        along = reflect(along, normalize(found.xyz));
    }
    items.item[gl_LaunchIDEXT.x + gl_LaunchIDEXT.y * gl_LaunchSizeEXT.x] = sum;
}

#elif defined(MISS)
layout(location = 0) rayPayloadInEXT vec4 found;
void main() { found = vec4(push.color.rgb * max(gl_WorldRayDirectionEXT.y, 0), -1); }

#elif defined(CLOSEST)
layout(location = 0) rayPayloadInEXT vec4 found;
layout(location = 0) callableDataEXT vec4 shade;
hitAttributeEXT vec2 where;
void main()
{
    shade = vec4(where, gl_HitTEXT, gl_InstanceCustomIndexEXT);
    executeCallableEXT(0, 0);
    found = vec4(shade.rgb * light(vec3(0, 1, 0), gl_WorldRayOriginEXT + gl_WorldRayDirectionEXT * gl_HitTEXT), gl_HitTEXT);
}

#elif defined(ANYHIT)
hitAttributeEXT vec2 where;
void main() { if (textureLod(picture, where, 0).a < 0.5) ignoreIntersectionEXT; }

#elif defined(INTERSECTION)
hitAttributeEXT vec2 where;
void main()
{
    const vec4 ball = items.item[gl_PrimitiveID];
    const vec3 d = gl_ObjectRayOriginEXT - ball.xyz;
    const float b = dot(d, gl_ObjectRayDirectionEXT), c = dot(d, d) - ball.w * ball.w, h = b * b - c;
    if (h >= 0) { where = vec2(h, b); reportIntersectionEXT(-b - sqrt(h), 0); }
}

#elif defined(CALLABLE)
layout(location = 0) callableDataInEXT vec4 shade;
void main() { shade = textureLod(picture, shade.xy, shade.z * 0.01) * push.color; }
#endif
