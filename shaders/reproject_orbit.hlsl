// SPDX-License-Identifier: GPL-3.0-only
// Based on the frame warp shader embedded in OptiScaler (GPL-3.0), extended with the orbiting camera of a
// 3rd person game. Replaces the original at run time, bindings and parameters have to stay the same.
// Rebuild with scripts/build_shaders.sh.

[[vk::binding(0)]] cbuffer Params
{
    uint ScreenWidth;
    uint ScreenHeight;
    float InvScreenWidth;
    float InvScreenHeight;
    
    uint DepthWidth;
    uint DepthHeight;
    float2 Mode; // x = debug view, y = unused
    
    float UiDiffThreshold;
    float DepthCutoff;
    float DitherWidthPx;
    uint CutoffExpandPx;
    
    uint EdgeMode;
    uint ShowStaticElements;
    uint InvertedDepth;
    uint FakeFrame; // need to provide fakePresent

    float TanHalfFovX;
    float TanHalfFovY;
    float InvTanHalfFovX;
    float InvTanHalfFovY;
    
    float4 CameraRight;
    float4 CameraUp;
    float4 CameraForward;
    float4 Calibration; // yawFromX, yawFromY, pitchFromX, pitchFromY

    float PixelAngle;
    float YawSign;
    float PitchSign;
    uint LateLatch;

    int2 MouseDelta;
    int2 SimStartMouse;

    float4 CameraDelta; // xyz = camera position - cache origin, zero when parallax correction is off

    float CameraNear;
    float CameraFar; // 0 = infinite
    uint CacheSize;
    float InvCacheSize;

    uint CacheEnabled;
    uint CacheReset;
    float CacheDecay;
    float CacheMaxDistance;

    // Motion vector statistics, see reproject_stats.hlsl
    float4 PrevViewX; // rows of the rotation from the current view to the view of the previous rendered frame
    float4 PrevViewY;
    float4 PrevViewZ;
    float4 PrevViewMove; // xyz = camera movement since the previous rendered frame in its view space, world units
                         // w = world units -> depth units (1 / parallax scale), 0 when not known

    float2 MvToUv; // motion vector -> uv offset to the previous frame
    uint MvWidth;
    uint MvHeight;

    float OrbitPivotDepth; // distance to the pivot of an orbiting camera in depth units, 0 when there is none
    float3 OrbitPivotRef; // where the pivot is expected, view space, units of 1 / depth. z = 0: rotation only
};

[[vk::binding(10)]] Texture2D<float3> Hudless;
[[vk::binding(11)]] Texture2D<float3> PresentCopy;
[[vk::binding(12)]] Texture2D<float> Depth;
[[vk::binding(13)]] Texture2D<float3> FakePresent;
[[vk::binding(14)]] Texture2D<float> DepthMask;

// Direction cache, see reproject_cache.hlsl
[[vk::binding(18)]] TextureCube<float3> CacheColor;
[[vk::binding(19)]] TextureCube<float2> CacheGeo;

#ifdef VK_MODE
[[vk::image_format("rgba16f")]]
#endif
[[vk::binding(30)]] RWTexture2D<float3> Present;

// Rows of the reprojection rotation, written once per dispatch by the latch pass
[[vk::binding(33)]] RWStructuredBuffer<float4> Latched;
[[vk::binding(50)]] SamplerState LinearClampSampler;
[[vk::binding(51)]] SamplerState BilinearClampSampler;

float Bayer4x4(uint2 p)
{
    static const float4x4 bayer =
    {
        0.0f / 16.0f, 8.0f / 16.0f, 2.0f / 16.0f, 10.0f / 16.0f,
       12.0f / 16.0f, 4.0f / 16.0f, 14.0f / 16.0f, 6.0f / 16.0f,
        3.0f / 16.0f, 11.0f / 16.0f, 1.0f / 16.0f, 9.0f / 16.0f,
       15.0f / 16.0f, 7.0f / 16.0f, 13.0f / 16.0f, 5.0f / 16.0f
    };

    return bayer[p.y & 3][p.x & 3];
}

float HashNoise(uint2 p)
{
    uint n = p.x * 374761393u + p.y * 668265263u;
    n = (n ^ (n >> 13u)) * 1274126177u;
    n ^= n >> 16u;

    return n * (1.0f / 4294967295.0f);
}

// Depth cutout mask is built by the reproject_mask_h/reproject_mask_v prepass (already expanded by CutoffExpandPx)
bool IsDepthCutout(float2 uv)
{
    int2 maskPixel = int2(uv * float2(DepthWidth - 1, DepthHeight - 1));
    return DepthMask.Load(int3(maskPixel, 0)) > 0.5f;
}

// Returns how much the cache can be trusted in that direction, color is only valid when > 0
float SampleCache(float3 dir, out float3 color)
{
    color = 0.0f;

    if (CacheEnabled == 0)
        return 0.0f;

    float2 geo = CacheGeo.SampleLevel(BilinearClampSampler, dir, 0.0f);

    if (geo.y < 0.01f)
        return 0.0f;

    color = CacheColor.SampleLevel(BilinearClampSampler, dir, 0.0f) / geo.y;

    // Fades out old data and softens the border of the area the cache knows about
    return smoothstep(0.0f, 0.3f, geo.y);
}

float3 SourcePoint(float2 uv)
{
    float3 color;

    if (FakeFrame == 1)
        color = FakePresent.SampleLevel(LinearClampSampler, uv, 0.0f);
    else
        color = Hudless.SampleLevel(LinearClampSampler, uv, 0.0f);

    return color;
}

float3 SourceBilinear(float2 uv)
{
    float3 color;

    if (FakeFrame == 1)
        color = FakePresent.SampleLevel(BilinearClampSampler, uv, 0.0f);
    else
        color = Hudless.SampleLevel(BilinearClampSampler, uv, 0.0f);

    return color;
}

// Camera ray (un-normalized) through a screen uv
float3 RayFromUV(float2 uv)
{
    float2 ndc = uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f);
    return float3(ndc * float2(TanHalfFovX, TanHalfFovY), 1.0f);
}

// Perspective divide, false when the ray points behind the camera
bool ProjectRay(float3 ray, out float2 uv)
{
    uv = 0.0f;

    if (ray.z <= 0.00001f)
        return false;

    float2 ndc = (ray.xy / ray.z) * float2(InvTanHalfFovX, InvTanHalfFovY);
    uv = ndc * float2(0.5f, -0.5f) + 0.5f;
    return true;
}

// Source landed on the hands, take the nearest scene pixel past them along the reprojection
bool StepPastCutout(float2 src, float2 uv, out float3 color)
{
    color = 0.0f;

    const float2 screenSize = float2(ScreenWidth, ScreenHeight);
    const float2 away = normalize((src - uv) * screenSize + float2(0.001f, 0.0f)) / screenSize;
    const float stepPx = max(2.0f, ScreenHeight / 540.0f);

    [loop]
    for (int k = 1; k <= 48; ++k)
    {
        [loop]
        for (int side = 0; side < 2; ++side)
        {
            float2 q = src + away * (side ? -k : k) * stepPx;

            if (all(q >= 0.0f) && all(q <= 1.0f) && !IsDepthCutout(q))
            {
                color = SourcePoint(q);
                return true;
            }
        }
    }

    return false;
}

// Outside the rendered frame, a blur of the pixels along the edge that widens with the distance past it
// Neighbouring rows get mixed so there are no streaks, hands are mostly left out so they don't smear into the edge
float3 SoftEdge(float2 src)
{
    const float2 px = float2(ScreenWidth, ScreenHeight);
    const float2 halfPx = 0.5f / px;
    const float2 inside = clamp(src, halfPx, 1.0f - halfPx);

    float2 beyond = (src - inside) * px;
    float d = length(beyond);
    float2 inward = -beyond / max(d, 0.001f);
    float2 along = float2(-inward.y, inward.x);
    float spread = min(4.0f + 0.6f * d, 192.0f);

    float3 color = 0.0f;
    float total = 0.0f;

    [loop]
    for (int i = -3; i <= 3; ++i)
    {
        [loop]
        for (int j = 0; j < 3; ++j)
        {
            float2 q = inside + (along * (float(i) * spread / 3.0f) + inward * (float(j) * spread * 0.5f + 0.5f)) / px;
            q = clamp(q, halfPx, 1.0f - halfPx);

            float w = 1.0f / (1.0f + 0.25f * float(i * i) + float(j));
            w *= IsDepthCutout(q) ? 0.01f : 1.0f;

            color += SourceBilinear(q) * w;
            total += w;
        }
    }

    return color / total;
}

// How well the cache covers the strip past an edge of the rendered frame around beyond, along is one pixel along the edge
// The least covered spot counts and only solid coverage does, the border of what the cache knows is patchy
// and following it closely would make the dithering come and go in streaks along the edge
float CacheCoverage(float2 beyond, float2 along)
{
    float coverage = 1.0f;

    [loop]
    for (int i = -2; i <= 2; ++i)
    {
        float3 ray = RayFromUV(beyond + along * (float(i) * 0.5f * DitherWidthPx));
        float3 dir = normalize(ray.x * CameraRight.xyz + ray.y * CameraUp.xyz + ray.z * CameraForward.xyz);

        float3 color;
        coverage = min(coverage, SampleCache(dir, color));
    }

    return smoothstep(0.5f, 1.0f, coverage);
}

// Fill for the parts of the screen the rendered frame doesn't cover, the direction cache goes over it where it can
float3 EdgeFill(float2 src, float3 hudless)
{
    if (EdgeMode == 0) // Debug
        return float3(0.0f, 1.0f, 0.0f);

    if (EdgeMode == 1) // Strech
        return SourcePoint(saturate(src));

    if (EdgeMode == 4) // Soft edge
        return SoftEdge(src);

    // Dithering and noise, the unprojected image
    return hudless;
}

// Point the camera turns around, checked against the depth by the latch pass. z = 0: rotation only
#define OrbitPivot float3(Latched[0].w, Latched[1].w, Latched[2].w)

// Distance along the view axis in units of 1 / depth, depth is inverted with a far plane that is as good as infinite
float SceneZ(float2 uv)
{
    // Nearest of the 4 around, so the blended pixels along an outline belong to the object in front
    float4 d = Depth.GatherRed(BilinearClampSampler, uv);
    return 1.0f / max(max(max(d.x, d.y), max(d.z, d.w)), 1e-7f);
}

// The camera turns around a pivot instead of its own position, so near things move less than far ones.
// Walks along the line the pixel's ray covers in the rendered frame, near to far, and takes the first surface it meets.
void OrbitSource(float3 ray, float3 move, inout float2 src)
{
    const float2 screen = float2(ScreenWidth, ScreenHeight);
    const float nearest = 0.35f * OrbitPivot.z;

    float2 nearSrc;
    if (!ProjectRay(ray * nearest + move, nearSrc))
        return;

    float len = length((nearSrc - src) * screen);
    if (len < 0.25f)
        return;

    const int steps = clamp(int(ceil(len / 1.5f)), 2, 32);
    float2 best = src;
    float bestZ = 0.0f;
    float prevGap = 0.0f, prevZ = 0.0f;
    float2 prevSrc = nearSrc;

    [loop]
    for (int i = 0; i <= steps; ++i)
    {
        // Even steps in 1 / distance are even steps on screen
        float w = (1.0f - float(i) / float(steps)) / nearest;
        float3 p = ray + move * w;
        float2 q;
        if (!ProjectRay(p, q))
            continue;

        float z = SceneZ(q);
        float rel = z * w / p.z - 1.0f; // > 0 while the ray is still in front of the scene

        if (rel <= 0.0f)
        {
            bool sameSurface = i == 0 ? rel > -0.1f : (prevGap > 0.0f && abs(z - prevZ) < 0.15f * min(z, prevZ));
            if (sameSurface)
            {
                src = i == 0 ? q : lerp(prevSrc, q, prevGap / max(prevGap - rel, 1e-6f));

                // Settle on the surface. Depth is linear on screen across a flat surface, so interpolating it is
                // exact there and keeps straight edges straight; not across outlines, where it's a mix of two
                [loop]
                for (int k = 0; k < 2; ++k)
                {
                    float d = Depth.SampleLevel(BilinearClampSampler, src, 0.0f);
                    if (abs(d * z - 1.0f) > 0.1f || !ProjectRay(ray + move * (d * p.z), q))
                        break;
                    src = q;
                }
                return;
            }
        }

        // Nothing met: what's behind an uncovered edge was never rendered, continue the background next to it.
        // The last of similar distances, picking the very farthest would scatter along the outline
        if (z > 0.8f * bestZ)
        {
            bestZ = max(z, bestZ);
            best = q;
        }

        prevGap = rel;
        prevZ = z;
        prevSrc = q;
    }

    src = best;
}

[numthreads(16, 16, 1)]
void CSMain(uint3 dispatchThreadID : SV_DispatchThreadID)
{
    uint2 pixelCoord = dispatchThreadID.xy;

    if (pixelCoord.x >= ScreenWidth || pixelCoord.y >= ScreenHeight)
        return;

    // Screen UV calculation
    float2 uv = (float2(pixelCoord) + 0.5f) * float2(InvScreenWidth, InvScreenHeight);

    if (Mode.x > 0.5f)
    {
        float l = clamp(log2(SceneZ(uv)), 0.0f, 31.0f) * 8.0f;
        Present[pixelCoord] = float3(floor(l) / 255.0f, frac(l), IsDepthCutout(uv) ? 1.0f : 0.0f);
        return;
    }

    // UI Mask extraction
    float3 hudless = Hudless.Load(int3(pixelCoord, 0));
    float3 present = PresentCopy.Load(int3(pixelCoord, 0));
    float3 diff = abs(hudless - present);
    float delta = max(diff.x, max(diff.y, diff.z));
    float uiMask = smoothstep(UiDiffThreshold, UiDiffThreshold * 2.0f, delta);

    // Add depth cutout mask to the uiMask
    bool isCutout = IsDepthCutout(uv);
    uiMask = max(uiMask, isCutout ? 1.0f : 0.0f);

    const float3 pink = float3(1.0, 0.4, 0.6);
    const float3 green = float3(0.0f, 1.0f, 0.0f);
    const float3 blue = float3(0.0f, 0.3f, 1.0f);

    if (FakeFrame == 1)
        hudless = FakePresent.Load(int3(pixelCoord, 0));

    // src is the reprojected position of the pixel that we want
    float3 sourceRay = RayFromUV(uv);
    sourceRay = sourceRay.x * Latched[0].xyz + sourceRay.y * Latched[1].xyz + sourceRay.z * Latched[2].xyz;

    float2 src;
    bool valid = ProjectRay(sourceRay, src);

    if (valid && OrbitPivot.z > 0.0f)
    {
        // Where the turned camera is, seen from the rendered one: pivot - R * pivot
        float3 turned = OrbitPivot.x * Latched[0].xyz + OrbitPivot.y * Latched[1].xyz + OrbitPivot.z * Latched[2].xyz;
        OrbitSource(sourceRay, OrbitPivot - turned, src);
    }

    // World direction of the pixel that we want, for the direction cache
    float3 worldDir = normalize(sourceRay.x * CameraRight.xyz + sourceRay.y * CameraUp.xyz + sourceRay.z * CameraForward.xyz);

    float3 cacheColor;
    float cacheWeight = SampleCache(worldDir, cacheColor);

    // Tint cache fills in debug mode
    if (EdgeMode == 0)
        cacheColor = lerp(cacheColor, blue, 0.3f);

    // Dithering and noise blend the reprojection into the unprojected image around the edges
    bool modeWithBackground = EdgeMode == 2 || EdgeMode == 3;

    float3 reprojectedGame = 0.0f; // Black

    if (!valid)
    {
        // Behind the rendered camera
        reprojectedGame = lerp(EdgeMode == 0 ? green : reprojectedGame, cacheColor, cacheWeight);
    }
    else if (all(src >= 0.0f) && all(src <= 1.0f))
    {
        if (!IsDepthCutout(src))
        {
            // the fun part
            reprojectedGame = SourcePoint(src);

            if (modeWithBackground)
            {
                // Only measure distance to reprojected edges that fall inside the screen bounds
                float distLeft = (src.x < uv.x) ? src.x * ScreenWidth : DitherWidthPx;
                float distRight = (src.x > uv.x) ? (1.0f - src.x) * ScreenWidth : DitherWidthPx;
                float distTop = (src.y < uv.y) ? src.y * ScreenHeight : DitherWidthPx;
                float distBottom = (src.y > uv.y) ? (1.0f - src.y) * ScreenHeight : DitherWidthPx;

                float edgeDistancePx = min(min(distLeft, distRight), min(distTop, distBottom));
                float projectedProbability = smoothstep(0.0f, DitherWidthPx, edgeDistancePx);

                // Where the cache continues the image past that edge there is no seam to hide
                // The cache at this pixel itself is no help, it always holds the same view as the reprojection
                if (edgeDistancePx < DitherWidthPx && CacheEnabled != 0)
                {
                    const float past = 0.125f * DitherWidthPx;

                    float2 beyond = src;
                    float2 along;
                    if (edgeDistancePx == distLeft)
                    {
                        beyond.x = -past * InvScreenWidth;
                        along = float2(0.0f, InvScreenHeight);
                    }
                    else if (edgeDistancePx == distRight)
                    {
                        beyond.x = 1.0f + past * InvScreenWidth;
                        along = float2(0.0f, InvScreenHeight);
                    }
                    else if (edgeDistancePx == distTop)
                    {
                        beyond.y = -past * InvScreenHeight;
                        along = float2(InvScreenWidth, 0.0f);
                    }
                    else
                    {
                        beyond.y = 1.0f + past * InvScreenHeight;
                        along = float2(InvScreenWidth, 0.0f);
                    }

                    projectedProbability = lerp(projectedProbability, 1.0f, CacheCoverage(beyond, along));
                }

                float pattern = EdgeMode == 2 ? Bayer4x4(pixelCoord) : HashNoise(pixelCoord);
                reprojectedGame = pattern < projectedProbability ? reprojectedGame : hudless;
            }
        }
        else
        {
            // Landed on the hands, what's behind them was never rendered
            float3 fill = green;
            if (EdgeMode != 0 && (modeWithBackground || !StepPastCutout(src, uv, fill)))
                fill = hudless;

            reprojectedGame = lerp(fill, cacheColor, cacheWeight);
        }
    }
    else
    {
        // Outside the rendered frame
        reprojectedGame = lerp(EdgeFill(src, hudless), cacheColor, cacheWeight);
    }

    // Final UI Blend
    float3 composedImage = lerp(reprojectedGame, present, uiMask);

    // Pink line on fake frames
    if (FakeFrame == 1 && EdgeMode == 0)
        composedImage = lerp(composedImage, pink, uv.x < 0.02);

    Present[pixelCoord] = lerp(composedImage, pink, uiMask * 0.6f * ShowStaticElements);
}
