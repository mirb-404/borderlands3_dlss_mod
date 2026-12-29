// Borderlands 3: DLSS result -> the game's TAA output format, one thread per output pixel.
// The game's TAA writes alpha = 1 where the velocity buffer has a written value at that pixel
// (moving objects), else 0 (`and o0.w, (raw.x > 0), 1.0` in PS 9b05174aefe03f40). Later passes read
// that alpha, so it is rebuilt here from the velocity buffer (at render resolution when upscaling).
Texture2D<float4> gIn : register(t0);
Texture2D<float4> gVelocity : register(t1);
RWTexture2D<float4> gOut : register(u0);

cbuffer Finish : register(b0)
{
    float2 gOutSize;
    float2 gVelScale; // render size / output size
};

[numthreads(8, 8, 1)]
void main(uint2 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)gOutSize.x || id.y >= (uint)gOutSize.y)
        return;
    float3 c = gIn[id].rgb;
    c = (c == c) ? clamp(c, 0.0, 64512.0) : float3(0.0, 0.0, 0.0);
    uint2 vp = uint2((float2(id) + 0.5) * gVelScale);
    float a = gVelocity[vp].x > 0.0 ? 1.0 : 0.0;
    gOut[id] = float4(c, a);
}
