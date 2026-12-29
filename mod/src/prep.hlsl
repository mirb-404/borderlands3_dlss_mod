// Borderlands 3: builds DLSS inputs from the game's TAA inputs, one thread per render pixel.
//  - depth: R32G8X24 depth (read through an R32_FLOAT_X8X24 view) -> R32_FLOAT, reversed Z
//  - motion: full per-pixel motion in pixels (R16G16_FLOAT). UE4 writes velocity only for moving
//    objects (raw.x == 0 means "not written"); everything else is camera motion, rebuilt from depth
//    with the View uniform buffer exactly as the game's TAA does (PS 9b05174aefe03f40):
//      screenPos = (2u - 1, 1 - 2v)
//      prevClip  = sx * V[127+k] + sy * V[128+k] + z * V[129+k] + V[130+k]   (.xyw)
//      k = 4 when z >= WeaponDepth (first-person weapon uses its own ClipToPrevClip), else 0
//      vel       = screenPos - prevClip.xy / prevClip.w
//    Written velocity: vel = raw.xy * 4.008016 - 2.003978 (UE EncodeVelocityToTexture inverse).
//    vel is an NDC delta current - previous with y up; DLSS wants pixels previous - current with y
//    down: mv = vel * MVScalePx, MVScalePx = (-0.5 * W, +0.5 * H) by default (ini MVScaleX/Y).
Texture2D<float> gDepth : register(t0);
Texture2D<float4> gVelocity : register(t1);
RWTexture2D<float> gOutDepth : register(u0);
RWTexture2D<float2> gOutMv : register(u1);

cbuffer Prep : register(b0)
{
    float2 gSize;      // render size in pixels
    float2 gInvSize;
    float2 gMvScalePx; // NDC delta -> DLSS pixels
    float gWeaponDepth;
    float gMvClamp;    // |vel| limit in NDC units (2 = one screen width)
};

cbuffer View : register(b1) // the game's View uniform buffer (4096 bytes)
{
    float4 V[256];
};

[numthreads(8, 8, 1)]
void main(uint2 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)gSize.x || id.y >= (uint)gSize.y)
        return;
    float z = gDepth[id];
    z = (z >= 0.0 && z <= 1.0) ? z : 0.0; // NaN fails both tests
    gOutDepth[id] = z;

    float4 raw = gVelocity[id];
    float2 vel;
    if (raw.x > 0.0)
    {
        vel = raw.xy * 4.008016 - 2.003978;
    }
    else
    {
        float2 uv = (float2(id) + 0.5) * gInvSize;
        float2 sp = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
        uint k = z >= gWeaponDepth ? 4 : 0;
        float3 pc = sp.x * V[127 + k].xyw + sp.y * V[128 + k].xyw + z * V[129 + k].xyw + V[130 + k].xyw;
        vel = abs(pc.z) > 1e-8 ? sp - pc.xy / pc.z : float2(0.0, 0.0);
    }
    vel = (vel == vel) ? vel : float2(0.0, 0.0);        // NaN -> 0
    vel = clamp(vel, -gMvClamp, gMvClamp);
    gOutMv[id] = vel * gMvScalePx;
}
