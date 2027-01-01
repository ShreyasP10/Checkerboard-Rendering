/**
 * RDR2 Checkerboard Rendering Mod (CBR) - Variable-Ratio 1x Pre-Tonemap Temporal Upscaler (DirectX 12)
 * HLSL port of shaders/cbr_temporal_1x.comp (Vulkan). Keep math/bindings in sync with the GLSL original:
 *   t0 color (render res), t1 depth, t2 history color, t3 history depth, t4 velocity,
 *   t5 reactive mask, t6 transparency/composition mask; u0 history color write, u1 history depth write.
 * DX12 host differences vs the Vulkan path (intentional, documented):
 *   - LDS tile stores FP32 float4 color instead of packed FP16 uvec2 (same values, more LDS pressure).
 *   - Full-res history depth is written by this shader (u1); the Vulkan host instead maintains a
 *     separate render-res prevDepth copy. The depth test scales by the bound texture size, so both
 *     contracts are equivalent for the disocclusion test.
 *   - No DIRECT_OUT variant: the DX12 host copies the history write into the FSR 2 output.
 * Compile with -DCBR_NO_LDS=1 for the hardware-bilinear no-LDS fast path (mirrors the GLSL variant).
 * Compile with -DCBR_USE_FP16=1 (SM 6.2) for half-typed Karis/clamp math with +/-65000 clamps.
 */

#define THREADGROUP_SIZE_X 16
#define THREADGROUP_SIZE_Y 16

#ifdef CBR_USE_FP16
#define CBR_F16 half
#define CBR_F16V3 half3
#define CBR_F16_C(x) ((half)(x))
#else
#define CBR_F16 float
#define CBR_F16V3 float3
#define CBR_F16_C(x) (x)
#endif

Texture2D<float4> g_QuarterColor : register(t0);       // Variable-ratio 1x HDR color
Texture2D<float>  g_QuarterDepth : register(t1);       // Variable-ratio 1x depth (SRV-mapped typeless)
Texture2D<float4> g_HistoryColor : register(t2);       // Full-res previous HDR color
Texture2D<float>  g_HistoryDepth : register(t3);       // Previous depth (full-res on DX12)
Texture2D<float2> g_Velocity     : register(t4);       // Variable-ratio 1x motion vectors
Texture2D<float>  g_ReactiveMask : register(t5);       // FSR 2 reactive mask (1x1 zero dummy if absent)
Texture2D<float>  g_TransCompMask : register(t6);      // FSR 2 transparency & composition mask

SamplerState g_LinearClampSampler : register(s0);
SamplerState g_PointClampSampler  : register(s1);

RWTexture2D<float4> g_OutputImage : register(u0);      // Full-res history color write
RWTexture2D<float>  g_OutputDepth : register(u1);      // Full-res history depth write (DX12 host contract)

cbuffer CBRConstants : register(b0)
{
    float2 g_TargetResolution;
    float2 g_InvTargetResolution;
    uint   g_FrameIndex;
    float  g_DepthTolerance;
    float  g_HistoryWeight;
    uint   g_DebugView;
    uint   g_EnableColorClamping;
    float  g_MipLodBias;
    uint   g_ColorSpace;          // 0 = YCoCg, 1 = RGB, 2 = ICtCp
    uint   g_EnableSpatialFallback;
    float2 g_JitterDelta;
    uint   g_EnableMotionDilation;
    float  g_JitterCompensation;
    int    g_ShiftDirection;
    uint   g_DepthMode;           // 0 = Standard, 1 = Reversed
    float  g_DepthNear;
    float  g_DepthFar;
};

cbuffer CBRCameraData : register(b1)
{
    column_major float4x4 g_CurrViewProjInv;
    column_major float4x4 g_PrevViewProj;
    float  g_SharpeningStrength;
    uint   g_EnableCameraFallback;
    uint   g_HasCameraMatrices;
    uint   g_CameraReserved;       // bit 4 (16u) = forceHistoryReset, bit 5 (32u) = suppressRCAS
    float2 g_VelocityScale;
    float2 g_JitterOffset;
};

#ifndef CBR_NO_LDS
// Dynamic 18x18 max shared tile (constant stride 18): FP32 color + FP32 depth.
groupshared float4 s_col[324];
groupshared float s_dep[324];
#endif

CBR_F16V3 ClampColorF16(float3 c)
{
    return CBR_F16V3(clamp(c, float3(-65000.0f, -65000.0f, -65000.0f), float3(65000.0f, 65000.0f, 65000.0f)));
}

CBR_F16V3 RGBtoYCoCg16(CBR_F16V3 rgb)
{
    CBR_F16 Y  = dot(rgb, CBR_F16V3(CBR_F16_C(0.25f), CBR_F16_C(0.50f), CBR_F16_C(0.25f)));
    CBR_F16 Co = dot(rgb, CBR_F16V3(CBR_F16_C(0.50f), CBR_F16_C(0.00f), CBR_F16_C(-0.50f)));
    CBR_F16 Cg = dot(rgb, CBR_F16V3(CBR_F16_C(-0.25f), CBR_F16_C(0.50f), CBR_F16_C(-0.25f)));
    return CBR_F16V3(Y, Co, Cg);
}

float3 YCoCgtoRGB16(CBR_F16V3 ycocg)
{
    // Evaluate in FP32 so extreme corners cannot overflow FP16.
    float Y  = (float)ycocg.x;
    float Co = (float)ycocg.y;
    float Cg = (float)ycocg.z;
    return max(float3(0.0f, 0.0f, 0.0f), float3(Y + Co - Cg, Y + Cg, Y - Co - Cg));
}

float3 RGBtoICtCp(float3 rgb)
{
    float3 lms;
    lms.x = dot(rgb, float3(0.3593094f, 0.6976081f, -0.0358878f));
    lms.y = dot(rgb, float3(0.0828188f, 0.7938356f, 0.1233592f));
    lms.z = dot(rgb, float3(0.0125411f, 0.0767544f, 0.9107026f));
    float3 lmsPrime = sign(lms) * sqrt(sqrt(abs(lms)));
    float3 ictcp;
    ictcp.x = dot(lmsPrime, float3(0.5f, 0.5f, 0.0f));
    ictcp.y = dot(lmsPrime, float3(1.613769f, -3.323439f, 1.709670f));
    ictcp.z = dot(lmsPrime, float3(4.378183f, -4.245536f, -0.132647f));
    return ictcp;
}

float3 ICtCptoRGB(float3 ictcp)
{
    float3 lmsPrime;
    lmsPrime.x = ictcp.x + 0.00861421f * ictcp.y + 0.11102749f * ictcp.z;
    lmsPrime.y = ictcp.x - 0.00861421f * ictcp.y - 0.11102749f * ictcp.z;
    lmsPrime.z = ictcp.x + 0.56003196f * ictcp.y - 0.32062666f * ictcp.z;
    float3 lms = sign(lmsPrime) * (lmsPrime * lmsPrime * lmsPrime * lmsPrime);
    float3 rgb;
    rgb.x = dot(lms, float3(3.4811960f, -3.1132484f, 0.5588873f));
    rgb.y = dot(lms, float3(-0.3604555f, 1.5987806f, -0.2307671f));
    rgb.z = dot(lms, float3(-0.0175594f, -0.0918741f, 1.1098062f));
    return max(float3(0.0f, 0.0f, 0.0f), rgb);
}

CBR_F16V3 ToClampSpace16(float3 rgb)
{
    CBR_F16V3 c16 = ClampColorF16(rgb);
    if (g_ColorSpace == 0u) return RGBtoYCoCg16(c16);
    if (g_ColorSpace == 2u && (g_CameraReserved & 64u) != 0u) return ClampColorF16(RGBtoICtCp(rgb)); // Defect #100
    return c16;
}

float3 FromClampSpace16(CBR_F16V3 c)
{
    if (g_ColorSpace == 0u) return YCoCgtoRGB16(c);
    if (g_ColorSpace == 2u && (g_CameraReserved & 64u) != 0u) return ICtCptoRGB(float3(c)); // Defect #100
    return max(float3(0.0f, 0.0f, 0.0f), float3(c));
}

float LinearizeDepth(float d)
{
    if (isnan(d) || isinf(d) || d < 0.0f || g_DepthNear <= 0.0f) return asfloat(0x7fc00000u);
    float n = g_DepthNear;
    float f = g_DepthFar;
    if (g_DepthMode == 1u)
    {
        if (f <= 0.0f) return n / max(d, 1e-7f);
        float denom = (n + d * (f - n));
        if (abs(denom) < 1e-7f || isnan(denom) || isinf(denom)) return asfloat(0x7fc00000u);
        return (n * f) / denom;
    }
    float denom = (f - d * (f - n));
    if (abs(denom) < 1e-7f || isinf(denom) || isnan(denom)) return asfloat(0x7fc00000u);
    return (n * f) / denom;
}

bool IsNearer(float a, float b)
{
    return (g_DepthMode == 1u) ? (a > b) : (a < b);
}

float3 SafeColor(float3 c)
{
    // Also clamp above: >65504 overflows fp16 storage to +Inf on store.
    return (any(isnan(c)) || any(isinf(c))) ? float3(0.0f, 0.0f, 0.0f)
                                            : clamp(c, float3(0.0f, 0.0f, 0.0f), float3(65000.0f, 65000.0f, 65000.0f));
}

// Perceptual scale uses the MAX component, not luma: a saturated highlight
// (e.g. pure blue, luma ~0.07*value) would otherwise escape compression and
// spike history. Max is still degree-1 homogeneous, so the pair stays
// exactly reversible: expand(compress(x)) == x for x >= 0.
float KarisScale(float3 rgb)
{
    return max(max(rgb.r, rgb.g), rgb.b);
}

float3 KarisCompress(float3 c)
{
    float3 s = SafeColor(c);
    return s / (1.0f + KarisScale(s));
}

float3 KarisExpand(float3 c)
{
    float3 s = clamp(SafeColor(c), float3(0.0f, 0.0f, 0.0f), float3(0.9999f, 0.9999f, 0.9999f));
    return SafeColor(s / max(1.0f - KarisScale(s), 1e-4f));
}

// 5-tap bilinear-hardware Catmull-Rom history filter (skips the 4 outer corner taps).
float3 SampleHistoryCatmullRom(float2 uv, float2 texSize)
{
    float2 invSize = 1.0f / max(texSize, float2(1.0f, 1.0f));
    float2 samplePos = uv * texSize;
    float2 texPos1 = floor(samplePos - 0.5f) + 0.5f;
    float2 f = samplePos - texPos1;
    float2 w0 = f * (-0.5f + f * (1.0f - 0.5f * f));
    float2 w1 = 1.0f + f * f * (-2.5f + 1.5f * f);
    float2 w2 = f * (0.5f + f * (2.0f - 1.5f * f));
    float2 w3 = f * f * (-0.5f + 0.5f * f);
    float2 w12 = w1 + w2;
    float2 offset12 = w2 / max(w12, float2(1e-5f, 1e-5f));
    float2 texPos0 = clamp((texPos1 - 1.0f) * invSize, 0.5f * invSize, float2(1.0f, 1.0f) - 0.5f * invSize);
    float2 texPos3 = clamp((texPos1 + 2.0f) * invSize, 0.5f * invSize, float2(1.0f, 1.0f) - 0.5f * invSize);
    float2 texPos12 = clamp((texPos1 + offset12) * invSize, 0.5f * invSize, float2(1.0f, 1.0f) - 0.5f * invSize);
    float3 result = float3(0.0f, 0.0f, 0.0f);
    result += SafeColor(g_HistoryColor.SampleLevel(g_LinearClampSampler, float2(texPos12.x, texPos0.y), 0.0f).rgb) * (w12.x * w0.y);
    result += SafeColor(g_HistoryColor.SampleLevel(g_LinearClampSampler, float2(texPos0.x, texPos12.y), 0.0f).rgb) * (w0.x * w12.y);
    result += SafeColor(g_HistoryColor.SampleLevel(g_LinearClampSampler, texPos12, 0.0f).rgb) * (w12.x * w12.y);
    result += SafeColor(g_HistoryColor.SampleLevel(g_LinearClampSampler, float2(texPos3.x, texPos12.y), 0.0f).rgb) * (w3.x * w12.y);
    result += SafeColor(g_HistoryColor.SampleLevel(g_LinearClampSampler, float2(texPos12.x, texPos3.y), 0.0f).rgb) * (w12.x * w3.y);
    float wSum = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    return SafeColor(result / max(wSum, 1e-4f));
}

float SanitizeMask(float m)
{
    return (isnan(m) || isinf(m)) ? 0.0f : clamp(m, 0.0f, 1.0f);
}

float4 FetchColorDirect(int2 rc)
{
    float3 raw = g_QuarterColor.Load(int3(rc, 0)).rgb;
    bool ok = !any(isnan(raw)) && !any(isinf(raw));
    return ok ? float4(clamp(max(raw, float3(0.0f, 0.0f, 0.0f)), float3(0.0f, 0.0f, 0.0f),
                                float3(65000.0f, 65000.0f, 65000.0f)), 1.0f)
              : float4(0.0f, 0.0f, 0.0f, -1.0f);
}

#ifndef CBR_NO_LDS
void StoreTileTexel(int2 dst, int2 tileOrigin, int2 rMax)
{
    int2 rc = clamp(tileOrigin + dst, int2(0, 0), rMax);
    uint idx = (uint)(dst.y * 18 + dst.x);
    s_col[idx] = FetchColorDirect(rc);
    s_dep[idx] = g_QuarterDepth.Load(int3(rc, 0)).r;
}
#endif

float4 LoadColorCached(int2 rc, int2 tileOrigin, int2 tileSize)
{
#ifndef CBR_NO_LDS
    int2 off = rc - tileOrigin;
    if (g_DebugView == 0u && off.x >= 0 && off.x < tileSize.x && off.y >= 0 && off.y < tileSize.y)
    {
        return s_col[(uint)(off.y * 18 + off.x)];
    }
#endif
    return FetchColorDirect(rc);
}

float LoadDepthCached(int2 rc, int2 tileOrigin, int2 tileSize)
{
#ifndef CBR_NO_LDS
    int2 off = rc - tileOrigin;
    if (g_DebugView == 0u && off.x >= 0 && off.x < tileSize.x && off.y >= 0 && off.y < tileSize.y)
    {
        return s_dep[(uint)(off.y * 18 + off.x)];
    }
#endif
    return g_QuarterDepth.Load(int3(rc, 0)).r;
}

[numthreads(THREADGROUP_SIZE_X, THREADGROUP_SIZE_Y, 1)]
void CSMain(uint3 dispatchThreadId : SV_DispatchThreadID,
            uint3 groupThreadId : SV_GroupThreadID,
            uint3 groupId : SV_GroupID)
{
    int2 pixelCoord = int2(dispatchThreadId.xy);
    int2 targetSize = int2(g_TargetResolution);
    uint renderW = 0, renderH = 0;
    g_QuarterColor.GetDimensions(renderW, renderH);
    int2 renderSize = int2((int)renderW, (int)renderH);

    // Guard degenerate input before any group sync (uniform across the group).
    if (renderSize.x <= 0 || renderSize.y <= 0)
    {
        if (pixelCoord.x < targetSize.x && pixelCoord.y < targetSize.y)
        {
            g_OutputImage[pixelCoord] = float4(0.0f, 0.0f, 0.0f, 1.0f);
            g_OutputDepth[pixelCoord] = 0.0f;
        }
        return;
    }

    int2 rMax = renderSize - int2(1, 1);
    float2 renderSizeF = float2(renderSize);

    int2 tileOrigin = int2(0, 0);
    int2 tileSize = int2(0, 0);
#ifndef CBR_NO_LDS
    // Must execute before the bounds-check return so partial edge groups never diverge.
    if (g_DebugView == 0u)
    {
        int2 wgOrigin = int2(groupId.xy) * int2(THREADGROUP_SIZE_X, THREADGROUP_SIZE_Y);
        float2 wgMinPos = (float2(wgOrigin) + 0.5f) * g_InvTargetResolution * renderSizeF - 0.5f;
        float2 wgMaxPos = (float2(wgOrigin + int2(15, 15)) + 0.5f) * g_InvTargetResolution * renderSizeF - 0.5f;
        tileOrigin = clamp(int2(floor(wgMinPos)) - int2(2, 2), int2(0, 0), rMax);
        int2 tileEnd = clamp(int2(floor(wgMaxPos)) + int2(2, 2), tileOrigin, rMax);
        tileSize = min(tileEnd - tileOrigin + int2(1, 1), int2(18, 18));

        int2 local = int2(groupThreadId.xy);
        if (local.x < tileSize.x && local.y < tileSize.y)
        {
            StoreTileTexel(local, tileOrigin, rMax);
        }
        if (tileSize.x > 16 && local.x < (tileSize.x - 16) && local.y < tileSize.y)
        {
            StoreTileTexel(int2(local.x + 16, local.y), tileOrigin, rMax);
        }
        if (tileSize.y > 16 && local.y < (tileSize.y - 16) && local.x < tileSize.x)
        {
            StoreTileTexel(int2(local.x, local.y + 16), tileOrigin, rMax);
        }
        if (tileSize.x > 16 && tileSize.y > 16 && local.x < (tileSize.x - 16) && local.y < (tileSize.y - 16))
        {
            StoreTileTexel(local + int2(16, 16), tileOrigin, rMax);
        }
        GroupMemoryBarrierWithGroupSync();
    }
#endif

    if (pixelCoord.x >= targetSize.x || pixelCoord.y >= targetSize.y)
    {
        return;
    }

    float2 uv = (float2(pixelCoord) + 0.5f) * g_InvTargetResolution;
    float2 jitterPx = (any(isnan(g_JitterOffset)) || any(isinf(g_JitterOffset)))
        ? float2(0.0f, 0.0f)
        : clamp(g_JitterOffset, float2(-1.0f, -1.0f), float2(1.0f, 1.0f));
    float2 rPos = uv * renderSizeF - 0.5f;
    float2 rSamplePos = rPos + jitterPx;
    int2 centerRC = clamp(int2(floor(rSamplePos + 0.5f)), int2(0, 0), rMax);

    float3 currentColor;
#ifdef CBR_NO_LDS
    float2 colorUV = clamp((rSamplePos + 0.5f) / renderSizeF, float2(0.5f, 0.5f) / renderSizeF,
                           float2(1.0f, 1.0f) - float2(0.5f, 0.5f) / renderSizeF);
    currentColor = SafeColor(g_QuarterColor.SampleLevel(g_LinearClampSampler, colorUV, 0.0f).rgb);
#else
    int2 baseRC = int2(floor(rSamplePos));
    float2 f = clamp(rSamplePos - float2(baseRC), float2(0.0f, 0.0f), float2(1.0f, 1.0f));
    int2 r00 = clamp(baseRC, int2(0, 0), rMax);
    int2 r10 = clamp(baseRC + int2(1, 0), int2(0, 0), rMax);
    int2 r01 = clamp(baseRC + int2(0, 1), int2(0, 0), rMax);
    int2 r11 = clamp(baseRC + int2(1, 1), int2(0, 0), rMax);
    float3 c00 = LoadColorCached(r00, tileOrigin, tileSize).rgb;
    float3 c10 = LoadColorCached(r10, tileOrigin, tileSize).rgb;
    float3 c01 = LoadColorCached(r01, tileOrigin, tileSize).rgb;
    float3 c11 = LoadColorCached(r11, tileOrigin, tileSize).rgb;
    currentColor = lerp(lerp(c00, c10, f.x), lerp(c01, c11, f.x), f.y);
#endif

    float currentDepth = LoadDepthCached(centerRC, tileOrigin, tileSize);
    float currentLinear = LinearizeDepth(currentDepth);

    // Closest-depth 3x3 motion dilation in render space.
    int2 motionRC = centerRC;
    if (g_EnableMotionDilation != 0u)
    {
        float bestDepth = currentDepth;
        for (int dy = -1; dy <= 1; ++dy)
        {
            for (int dx = -1; dx <= 1; ++dx)
            {
                if (dx == 0 && dy == 0) continue;
                int2 nc = clamp(centerRC + int2(dx, dy), int2(0, 0), rMax);
                float d = LoadDepthCached(nc, tileOrigin, tileSize);
                if (!isnan(d) && !isinf(d) && (isnan(bestDepth) || isinf(bestDepth) || IsNearer(d, bestDepth)))
                {
                    bestDepth = d;
                    motionRC = nc;
                }
            }
        }
    }

    float2 rawVel = g_Velocity.Load(int3(motionRC, 0)).xy;
    bool velFinite = !isnan(rawVel.x) && !isinf(rawVel.x) && !isnan(rawVel.y) && !isinf(rawVel.y);
    float2 scaledVel = velFinite ? (rawVel * g_VelocityScale) : float2(0.0f, 0.0f);
    velFinite = velFinite && !isnan(scaledVel.x) && !isinf(scaledVel.x) && !isnan(scaledVel.y) && !isinf(scaledVel.y);
    float2 velocity = velFinite ? clamp(scaledVel, float2(-0.5f, -0.5f), float2(0.5f, 0.5f)) : float2(0.0f, 0.0f);
    bool velocityBad = !velFinite || isnan(uv.x) || isinf(uv.x) || isnan(uv.y) || isinf(uv.y);

    // FSR 2 convention: prevUV = currUV + motionVector (VelocityScaleX/Y flips axis live via cbr.ini).
    float2 rawHistoryUV = uv + velocity;
    bool offScreen = rawHistoryUV.x < 0.0f || rawHistoryUV.x > 1.0f || rawHistoryUV.y < 0.0f || rawHistoryUV.y > 1.0f;
    float2 minUV = 0.5f * g_InvTargetResolution;
    float2 maxUV = float2(1.0f, 1.0f) - minUV;
    float2 historyUV = clamp(rawHistoryUV, minUV, maxUV);
    bool historyUVBad = velocityBad || offScreen || isnan(historyUV.x) || isinf(historyUV.x) ||
                        isnan(historyUV.y) || isinf(historyUV.y);

    bool isDisoccluded = false;
    bool historyValid = false;
    float previousDepth = currentDepth;
    float depthDelta = 0.0f;
    float4 historyColor = float4(0.0f, 0.0f, 0.0f, 0.0f);
    bool forceHistoryReset = (g_CameraReserved & 16u) != 0u;
    bool isStatic = false;

    if (historyUVBad || g_FrameIndex == 0u || forceHistoryReset)
    {
        isDisoccluded = true;
    }
    else if (g_DebugView == 0u || g_DebugView == 2u)
    {
        uint prevW = 0, prevH = 0;
        g_HistoryDepth.GetDimensions(prevW, prevH);
        int2 prevDepthSize = int2((int)prevW, (int)prevH);
        int2 historyCoord = clamp(int2(historyUV * float2(prevDepthSize)), int2(0, 0),
                                  max(prevDepthSize - int2(1, 1), int2(0, 0)));
        previousDepth = g_HistoryDepth.Load(int3(historyCoord, 0)).r;
        historyValid = previousDepth >= 0.0f;
        float prevLin = LinearizeDepth(previousDepth);
        bool depthBad = !historyValid || isnan(currentLinear) || isinf(currentLinear) || isnan(prevLin) || isinf(prevLin);
        depthDelta = depthBad ? 10.0f : abs(currentLinear - prevLin) / max(currentLinear, 1e-5f);
        bool currIsSky = (g_DepthMode == 1u) ? (currentDepth <= 1e-6f) : (currentDepth >= 1.0f - 1e-6f);
        bool prevIsSky = (g_DepthMode == 1u) ? (previousDepth <= 1e-6f) : (previousDepth >= 1.0f - 1e-6f);
        float linScale = (depthBad || isnan(currentLinear)) ? 1.0f : clamp(1.0f + 0.0005f * currentLinear, 1.0f, 5.0f);
        float dynamicTolerance = g_DepthTolerance * linScale;
        isStatic = (dot(velocity, velocity) < 1e-9f) && (depthDelta < 0.05f * g_DepthTolerance);
        if (depthBad || currIsSky != prevIsSky || (!currIsSky && depthDelta > dynamicTolerance))
        {
            isDisoccluded = true;
        }
        else
        {
            historyColor = float4(SampleHistoryCatmullRom(historyUV, g_TargetResolution), 1.0f);
            if (any(isnan(historyColor.rgb)) || any(isinf(historyColor.rgb)))
            {
                isDisoccluded = true;
            }
        }
    }

    // Karis reversible perceptual space suppresses bright HDR/sky spikes during clip & blend.
    float3 currPercep = KarisCompress(currentColor);
    float3 histPercep = (!isDisoccluded && historyValid) ? KarisCompress(historyColor.rgb) : currPercep;

    // 3x3 render-space YCoCg variance clipping from the tile (reuses cardinal taps for RCAS).
    float3 rL = float3(0.0f, 0.0f, 0.0f), rR = float3(0.0f, 0.0f, 0.0f);
    float3 rU = float3(0.0f, 0.0f, 0.0f), rD = float3(0.0f, 0.0f, 0.0f);
    bool haveCardinalRcas = false;
    if (g_DebugView == 0u && !isDisoccluded && historyValid && g_EnableColorClamping != 0u)
    {
        CBR_F16V3 colorMin = CBR_F16V3(CBR_F16_C(65000.0f), CBR_F16_C(65000.0f), CBR_F16_C(65000.0f));
        CBR_F16V3 colorMax = CBR_F16V3(CBR_F16_C(-65000.0f), CBR_F16_C(-65000.0f), CBR_F16_C(-65000.0f));
        float3 m1 = float3(0.0f, 0.0f, 0.0f);
        float3 m2 = float3(0.0f, 0.0f, 0.0f);
        float wSum = 0.0f;
        float sampleCount = 0.0f;
        haveCardinalRcas = true;

        for (int dy = -1; dy <= 1; ++dy)
        {
            for (int dx = -1; dx <= 1; ++dx)
            {
                int2 nc = clamp(centerRC + int2(dx, dy), int2(0, 0), rMax);
                float4 sc = LoadColorCached(nc, tileOrigin, tileSize);
                if (dx == -1 && dy == 0) rL = sc.rgb;
                else if (dx == 1 && dy == 0) rR = sc.rgb;
                else if (dx == 0 && dy == -1) rU = sc.rgb;
                else if (dx == 0 && dy == 1) rD = sc.rgb;
                if (sc.w < 0.0f) continue;

                float3 scPercep = KarisCompress(sc.rgb);
                CBR_F16V3 c16 = ToClampSpace16(scPercep);
                float3 c = float3(c16);
                colorMin = min(colorMin, c16);
                colorMax = max(colorMax, c16);
                CBR_F16 luma16 = (g_ColorSpace == 1u)
                    ? max(CBR_F16_C(0.0f), dot(c16, CBR_F16V3(CBR_F16_C(0.299f), CBR_F16_C(0.587f), CBR_F16_C(0.114f))))
                    : max(CBR_F16_C(0.0f), c16.x);
                float hdrWeight = 1.0f / (1.0f + (float)luma16);
                m1 += c * hdrWeight;
                m2 += (c * c) * hdrWeight;
                wSum += hdrWeight;
                sampleCount += 1.0f;
            }
        }

        if (sampleCount >= 2.0f && wSum > 1e-4f)
        {
            float3 mean = m1 / wSum;
            float3 rawStdDev = sqrt(max(float3(0.0f, 0.0f, 0.0f), (m2 / wSum) - (mean * mean)));
            float3 stdDev = max(rawStdDev, max(float3(0.005f, 0.005f, 0.005f), abs(mean) * 0.01f));
            float gamma = isStatic ? 2.0f : 1.25f;
            CBR_F16V3 mean16 = ClampColorF16(mean);
            CBR_F16V3 ext16 = ClampColorF16(gamma * stdDev);
            CBR_F16V3 vMin = max(colorMin, mean16 - ext16);
            CBR_F16V3 vMax = max(vMin, min(colorMax, mean16 + ext16));
            histPercep = clamp(FromClampSpace16(clamp(ToClampSpace16(histPercep), float3(vMin), float3(vMax))),
                               float3(0.0f, 0.0f, 0.0f), float3(0.9999f, 0.9999f, 0.9999f));
        }
    }

    // Temporal resolve in Karis perceptual space, dampened by FSR 2 reactive/transComp masks.
    float3 finalColor = currentColor;
    if (!isDisoccluded && historyValid)
    {
        float2 maskUV = clamp((rSamplePos + 0.5f) / renderSizeF, float2(0.0f, 0.0f), float2(1.0f, 1.0f));
        float reactiveMask = SanitizeMask(g_ReactiveMask.SampleLevel(g_LinearClampSampler, maskUV, 0.0f).r);
        float transMask = SanitizeMask(g_TransCompMask.SampleLevel(g_LinearClampSampler, maskUV, 0.0f).r);
        float maskDamp = 1.0f - clamp(max(reactiveMask, transMask), 0.0f, 0.95f);
        float w = clamp(g_HistoryWeight * maskDamp, 0.0f, 0.95f);
        finalColor = KarisExpand(lerp(currPercep, histPercep, w));
    }
    finalColor = SafeColor(finalColor);

    // Optional 5-tap RCAS sharpening (reuses cardinal tile samples from the clip step).
    if (g_SharpeningStrength > 0.0f && g_DebugView == 0u && (g_CameraReserved & 32u) == 0u)
    {
        if (!haveCardinalRcas)
        {
            rL = LoadColorCached(clamp(centerRC + int2(-1, 0), int2(0, 0), rMax), tileOrigin, tileSize).rgb;
            rR = LoadColorCached(clamp(centerRC + int2(1, 0), int2(0, 0), rMax), tileOrigin, tileSize).rgb;
            rU = LoadColorCached(clamp(centerRC + int2(0, -1), int2(0, 0), rMax), tileOrigin, tileSize).rgb;
            rD = LoadColorCached(clamp(centerRC + int2(0, 1), int2(0, 0), rMax), tileOrigin, tileSize).rgb;
        }
        float3 mn4 = min(min(rL, rR), min(rU, rD));
        float3 mx4 = max(max(rL, rR), max(rU, rD));
        float3 mn5 = min(mn4, finalColor);
        float3 mx5 = max(mx4, finalColor);
        float3 amp = sqrt(clamp(min(max(mn5, float3(0.0f, 0.0f, 0.0f)), max(mx5 - mn5, float3(0.0f, 0.0f, 0.0f))) / max(mx5, float3(1e-4f, 1e-4f, 1e-4f)),
                              float3(0.0f, 0.0f, 0.0f), float3(1.0f, 1.0f, 1.0f)));
        float w = max(-0.1875f * clamp(g_SharpeningStrength, 0.0f, 1.0f) * min(amp.r, min(amp.g, amp.b)), -0.1875f);
        float3 sharpened = max((finalColor + w * (rL + rR + rU + rD)) / max(1.0f + 4.0f * w, 1e-3f), float3(0.0f, 0.0f, 0.0f));
        if (!any(isnan(sharpened)) && !any(isinf(sharpened)))
        {
            finalColor = sharpened;
        }
    }

    // Debug views 1..7 (temporal-shader semantics, mirroring the GLSL original).
    if (g_DebugView == 1u)
    {
        finalColor = isDisoccluded ? float3(0.05f, 0.05f, 0.05f) : float3(1.0f, 1.0f, 1.0f);
    }
    else if (g_DebugView == 2u)
    {
        float t = clamp(depthDelta / max(g_DepthTolerance, 1e-4f), 0.0f, 1.0f);
        finalColor = isDisoccluded ? float3(1.0f, 0.1f, 0.1f) : lerp(float3(0.1f, 0.9f, 0.1f), float3(1.0f, 0.9f, 0.1f), t);
    }
    else if (g_DebugView == 3u)
    {
        float2 normVel = velocity * 20.0f;
        finalColor = float3(clamp(normVel * 0.5f + 0.5f, 0.0f, 1.0f), clamp(length(normVel), 0.0f, 1.0f));
    }
    else if (g_DebugView == 4u)
    {
        finalColor = LoadColorCached(centerRC, tileOrigin, tileSize).rgb;
    }
    else if (g_DebugView == 5u)
    {
        finalColor = currentColor;
    }
    else if (g_DebugView == 6u)
    {
        float3 hdr6 = max(finalColor * 1.15f, float3(0.0f, 0.0f, 0.0f));
        finalColor = hdr6 / (1.0f + hdr6);
    }
    else if (g_DebugView == 7u)
    {
        finalColor = float3(0.0f, 0.0f, 0.08f);
    }

    finalColor = SafeColor(finalColor);
    g_OutputImage[pixelCoord] = float4(finalColor, 1.0f);
    // DX12 host contract: write full-res history depth for the next frame's test.
    float outDepth = currentDepth;
    if (isnan(outDepth) || isinf(outDepth))
    {
        outDepth = (g_DepthMode == 1u) ? 0.0f : 1.0f;
    }
    g_OutputDepth[pixelCoord] = outDepth;
}
