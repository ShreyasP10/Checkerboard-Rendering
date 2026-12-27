/**
 * RDR2 Checkerboard Rendering Mod (CBR) - DX12 1x -> MSAA blit (P0-4)
 *
 * CopyTextureRegion requires identical SampleDesc.Count on both resources,
 * so a 1x reconstruction cannot be copied into a 2x MSAA game target.
 * This fullscreen-triangle graphics pass legally renders the 1x history
 * texture into an MSAA RTV (hardware resolves per-sample on write).
 * The RTV format (incl. *_SRGB) is carried by the pipeline state, so
 * sRGB swapchain-style targets are handled without a UAV bind.
 */

Texture2D<float4> g_Source : register(t0);
SamplerState g_LinearClampSampler : register(s0);

struct VSOut
{
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint vertexId : SV_VertexID)
{
    // Fullscreen triangle: (0,0), (2,0), (0,2) in UV space (y-down).
    float2 p = float2((vertexId & 1u) ? 2.0f : 0.0f, (vertexId & 2u) ? 2.0f : 0.0f);
    VSOut o;
    o.pos = float4(p.x * 2.0f - 1.0f, 1.0f - p.y * 2.0f, 0.0f, 1.0f);
    o.uv = p;
    return o;
}

float4 PSMain(VSOut input) : SV_Target
{
    return g_Source.Sample(g_LinearClampSampler, input.uv);
}
