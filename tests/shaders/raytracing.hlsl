// SPDX-License-Identifier: GPL-3.0-or-later
// Ray tracing test libraries (DXIL, lib_6_3), compiled into tests/dxil_shaders.h
// by tools/dxil_shaders.ps1. RT_GLOBAL: every ray tracing kind on the bindings
// of the test's serialized game root signature (SRV table in space 1, UAV u0).
// RT_LOCAL: a closest hit shader reading root constants from a local root
// signature (b1), which the collection only accepts with that root signature.
struct Payload { float4 color; };
struct Sphere { float2 uv; };

#ifdef RT_GLOBAL
RaytracingAccelerationStructure scene : register(t0, space1);
RWTexture2D<float4> output : register(u0);

[shader("raygeneration")]
void raygen() {
    RayDesc ray;
    ray.Origin = float3(DispatchRaysIndex().xy, -1);
    ray.Direction = float3(0, 0, 1);
    ray.TMin = 0;
    ray.TMax = 100;
    Payload p = {float4(0, 0, 0, 0)};
    TraceRay(scene, RAY_FLAG_NONE, 0xFF, 0, 1, 0, ray, p);
    output[DispatchRaysIndex().xy] = p.color;
}

[shader("miss")]
void miss(inout Payload p) { p.color = float4(0, 0, 1, 1); }

[shader("closesthit")]
void closest(inout Payload p, in BuiltInTriangleIntersectionAttributes a) { p.color = float4(a.barycentrics, 0, 1); }

[shader("anyhit")]
void any_hit(inout Payload p, in BuiltInTriangleIntersectionAttributes a) {
    if (a.barycentrics.x > 0.5) IgnoreHit();
}

[shader("intersection")]
void sphere() {
    Sphere s = {float2(0, 0)};
    ReportHit(RayTCurrent(), 0, s);
}
#endif

#ifdef RT_LOCAL
struct Tint { float4 color; };
ConstantBuffer<Tint> tint : register(b1);

[shader("closesthit")]
void tinted(inout Payload p, in BuiltInTriangleIntersectionAttributes a) { p.color = tint.color * a.barycentrics.x; }
#endif
