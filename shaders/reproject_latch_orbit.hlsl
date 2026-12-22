// SPDX-License-Identifier: GPL-3.0-only
// Based on the frame warp shader embedded in OptiScaler (GPL-3.0), extended with the orbiting camera of a
// 3rd person game. Replaces the original at run time, bindings and parameters have to stay the same.
// Rebuild with scripts/build_shaders.sh.

// Only the members used here, at their offsets in OptiScaler's Params, to fit the original's size
struct ParamsUsed
{
    [[vk::offset(16)]] uint2 DepthSize;
    [[vk::offset(72)]] float2 InvTanHalfFov;
    [[vk::offset(128)]] float4 Calibration; // yawFromX, yawFromY, pitchFromX, pitchFromY
    [[vk::offset(144)]] float PixelAngle;
    [[vk::offset(148)]] float YawSign;
    [[vk::offset(152)]] float PitchSign;
    [[vk::offset(156)]] uint LateLatch;
    [[vk::offset(160)]] int2 MouseDelta;
    [[vk::offset(168)]] int2 SimStartMouse;
    [[vk::offset(308)]] float3 OrbitPivotRef; // where the pivot is expected, view space, units of 1 / depth. z = 0: rotation only
};
[[vk::binding(0)]] ConstantBuffer<ParamsUsed> P;

// Running mouse total, written by the CPU on every mouse event
[[vk::binding(1)]] cbuffer LiveInput
{
    int2 LiveMouse;
    int2 _LivePad;
};

[[vk::binding(12)]] Texture2D<float> Depth;
[[vk::binding(33)]] RWStructuredBuffer<float4> Latched;

// The camera turns around the player's hero. Looks for the hero where it should be on screen and
// returns the scale of the expected pivot: below 1 when a wall pushes the camera in, 0 without a hero (spectating)
float FindPivotScale()
{
    const float2 center = P.OrbitPivotRef.xy / P.OrbitPivotRef.z;
    float scale = 1.0f;

    [loop]
    for (int s = 0; s < 9; ++s)
    {
        int hits = 0;

        [loop]
        for (int i = 0; i < 24; ++i)
        {
            float2 ray = float2(center.x - 0.06f + 0.06f * float(i & 3), -0.08f * float(i / 4 + 1));
            float2 uv = ray * P.InvTanHalfFov * float2(0.5f, -0.5f) + 0.5f;
            float d = Depth.Load(int3(int2(uv * float2(P.DepthSize)), 0));
            float rel = 1.0f / max(d * P.OrbitPivotRef.z * scale, 1e-6f);

            if (abs(rel - 1.0f) < 0.2f)
                ++hits;
        }

        if (hits >= 6)
            return scale;

        scale *= 0.87f;
    }

    return 0.0f;
}

// Late latch pass, runs right before the reprojection so that it can use the newest mouse data
// that has reached the GPU, and builds the rotation once so the whole image uses the same value
[numthreads(1, 1, 1)]
void CSMain(uint3 dispatchThreadID : SV_DispatchThreadID)
{
    // int subtraction wraps around just like the running total on the CPU
    int2 delta = P.LateLatch != 0 ? LiveMouse - P.SimStartMouse : P.MouseDelta;

    float2 mouse = float2(delta) * P.PixelAngle;
    float yaw = mouse.x * P.Calibration.x + mouse.y * P.Calibration.y;
    float pitch = mouse.x * P.Calibration.z + mouse.y * P.Calibration.w;

    // The plugin always supplies the same camera basis (forward +X, right +Y, up +Z), which reduces the original's
    // viewToWorld * pitch * yaw * transpose(viewToWorld) to this
    float sp, cp, sy, cy;
    sincos(pitch * P.PitchSign, sp, cp);
    sincos(yaw * P.YawSign, sy, cy);

    float3 pivot = 0.0f;
    if (P.OrbitPivotRef.z > 0.0f && any(delta != 0))
        pivot = P.OrbitPivotRef * FindPivotScale();

    Latched[0] = float4(cy, 0.0f, -sy, pivot.x);
    Latched[1] = float4(sp * sy, cp, sp * cy, pivot.y);
    Latched[2] = float4(cp * sy, -sp, cp * cy, pivot.z);
    Latched[3] = float4(float2(delta), 0.0f, 0.0f); // for debugging
}
