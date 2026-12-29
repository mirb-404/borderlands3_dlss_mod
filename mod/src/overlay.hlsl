// Draws the mod's menu / notices: an opaque panel with a text grid. Pixel-shader version (from the
// skill template's compute overlay): it draws into the game's back buffer, which has no UAV. The mod
// sets the viewport to the panel rectangle and draws one full-viewport triangle.
cbuffer Overlay : register(b0)
{
    uint2 gOrigin; // top-left of the panel in output pixels
    uint gCols;
    uint gRows;
    float gWhite;  // output value for white (HDR scRGB: paper white, SDR: 1)
    uint gSrgb;    // 1: the render target view is sRGB (hardware encodes): output linear values
    float2 gPad;
};
Buffer<uint> gText : register(t0);     // char | colour << 8, gCols * gRows
Texture2D<float> gFont : register(t1); // 12x24 cells, ASCII 32..126 side by side

static const uint kCW = 12, kCH = 24, kMargin = 12;

float3 Palette(uint c)
{
    if (c == 1) return float3(0.62, 0.64, 0.68); // grey
    if (c == 2) return float3(0.46, 0.88, 0.46); // green
    if (c == 3) return float3(1.00, 0.84, 0.36); // yellow
    if (c == 4) return float3(0.40, 0.85, 1.00); // cyan
    return float3(0.95, 0.95, 0.95);             // white
}

float4 vs(uint i : SV_VertexID) : SV_Position
{
    float2 u = float2((i << 1) & 2, i & 2);
    return float4(u * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 ps(float4 pos : SV_Position) : SV_Target
{
    uint2 p = uint2(pos.xy) - gOrigin;
    uint w = gCols * kCW + 2 * kMargin, h = gRows * kCH + 2 * kMargin;
    float3 c = float3(0.035, 0.04, 0.05);
    if (p.x < 2 || p.y < 2 || p.x >= w - 2 || p.y >= h - 2)
        c = float3(0.40, 0.85, 1.00) * 0.6;
    int2 q = int2(p) - int(kMargin);
    if (q.x >= 0 && q.y >= 0 && q.x < int(gCols * kCW) && q.y < int(gRows * kCH))
    {
        uint v = gText[(q.y / kCH) * gCols + q.x / kCW];
        uint ch = v & 255;
        if (ch > 32 && ch < 127)
        {
            float cov = gFont[uint2((ch - 32) * kCW + q.x % kCW, q.y % kCH)];
            c = lerp(c, Palette(v >> 8), cov);
        }
    }
    if (gSrgb)
        c = pow(c, 2.2);
    return float4(c * gWhite, 1.0);
}
