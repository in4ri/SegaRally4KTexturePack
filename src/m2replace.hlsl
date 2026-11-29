// Replacement for the native port's Model 2 3D pixel shader (the one binding
// s_texsheet). The original path is a line-by-line rebuild of the game's shader
// from its disassembly; the replacement path samples pack images.
//
// The proxy prepends generated lines before compiling:
//   #define NBUCKETS n            number of replacement texture arrays
//   #define BRIGHT x              global brightness for colour modes
//   Texture2DArray R0 : register(t5); ... (one per bucket)
//   #define BUCKET_SWITCH [forcecase] switch (b) { case 0: return R0.SampleGrad(...); ... }

Texture2DArray      s_texsheet : register(t0);   // 4-bit texels in .x (value/15)
Texture2D           s_palette  : register(t1);   // 16 x 8192 colour ramps
Texture2D<uint>     s_slotmap  : register(t2);   // 64 x 128: (x>>5, bank*64 + (y>>5)) -> entry+1
Buffer<uint4>       s_slotinfo : register(t3);   // entry: (w | h<<16, bucket, layer, mode | ready<<8)
Texture2D<float2>   s_fade     : register(t4);   // 1 x 8192 per palette row: (fade to white t, brightness k)
SamplerState        s_point    : register(s0);
SamplerState        s_aniso    : register(s1);

struct PSIn {
    float4 pos : SV_Position;
    float2 tc  : TEXCOORD0;                      // texel coords at level 0
    nointerpolation float4 t1 : TEXCOORD1;       // x+2048, y+1024, w, h
    nointerpolation float4 t2 : TEXCOORD2;       // textured, transparent, mesh, palette row
    nointerpolation float4 t3 : TEXCOORD3;       // mirror x, mirror y, sheet, mip bias
};

// Old emulator mode_N.ps colour multipliers, normalised so mode 1 = 1.0.
static const float kMul[16] = {
    1.0, 1.0, 2.0 / 1.2, 1.5 / 1.2, 0.8 / 1.2, 0.72 / 1.2, 1.36 / 1.2, 2.4 / 1.2,
    0.84 / 1.2, 0.84 / 1.2, 1.04 / 1.2, 0.68 / 1.2, 1.12 / 1.2, 1.08 / 1.2, 0.735 / 1.2, 2.85 / 1.2 };

float4 Pal(float idx, float row)
{
    return s_palette.SampleLevel(s_point, float2((idx + 0.5) * 0.0625, row), 0);
}

float Nib(float2 c, float slice)
{
    return floor(s_texsheet.SampleLevel(s_point, float3(c * 0.00048828125, slice), 0).x * 15.0 + 0.5);
}

float2 WrapCoord(float2 p, float2 size, bool2 mir)
{
    float2 tile  = floor(p / size);
    float2 local = p - tile * size;
    float2 par   = tile - floor(tile * 0.5) * 2.0;
    bool2  odd   = abs(par) > 0.5;
    float2 m     = odd ? (size - 1.0) - local : local;
    return mir ? m : local;
}

float4 Original(PSIn i)
{
    int4 r0 = (int4)round(i.t1.zwxy);
    int2 sz = max(r0.xy, 1);
    int  maxl = (int)firstbithigh((uint)min(sz.y, sz.x)) - 1;
    int  lv = ((int)(log2(max(i.pos.w, 0.0)) * 256.0) - (int)round(i.t3.w)) >> 7;
    lv = min(max(maxl, 0), max(lv, 0));

    int4 q = int4(sz, r0.zw - int2(2048, 1024)) >> lv;
    q.zw &= int2(2047, 1023);
    q.xy = max(q.xy, 1);
    float2 size = (float2)q.xy, org = (float2)q.zw;

    float slice = (float)((lv & 1) ^ (int)(i.t3.z + 0.5));
    float2 t  = i.tc / (float)(1 << lv) - 0.5;
    float2 b  = floor(t);
    float2 fr = t - b;
    bool2 mir = i.t3.xy > 0.5;
    float2 ca = WrapCoord(b, size, mir) + org + 0.5;
    float2 cb = WrapCoord(b + 1.0, size, mir) + org + 0.5;

    float n00 = Nib(ca, slice);
    float n10 = Nib(float2(cb.x, ca.y), slice);
    float n01 = Nib(float2(ca.x, cb.y), slice);
    float n11 = Nib(cb, slice);
    float row = i.t2.w;

    [branch] if (i.t2.y > 0.5) {
        bool t00 = n00 > 14.5, t10 = n10 > 14.5, t01 = n01 > 14.5, t11 = n11 > 14.5;
        float e00 = t00 ? n10 : n00;
        float e10 = t10 ? e00 : n10;
        float e01 = t01 ? n11 : n01;
        float e11 = t11 ? e01 : n11;
        float4 top = lerp(Pal(e00, row), Pal(e10, row), fr.x);
        float  aT  = lerp(t00 ? 0.0 : 1.0, t10 ? 0.0 : 1.0, fr.x);
        float4 bot = lerp(Pal(e01, row), Pal(e11, row), fr.x);
        float  aB  = lerp(t01 ? 0.0 : 1.0, t11 ? 0.0 : 1.0, fr.x);
        float4 top2 = (aT <= 0.0) ? bot : top;
        float4 bot2 = (aB <= 0.0) ? top2 : bot;
        if (lerp(aT, aB, fr.y) - 0.5 < 0.0) discard;
        return lerp(top2, bot2, fr.y);
    }
    float4 top = lerp(Pal(n00, row), Pal(n10, row), fr.x);
    float4 bot = lerp(Pal(n01, row), Pal(n11, row), fr.x);
    return lerp(top, bot, fr.y);
}

#if NBUCKETS > 0
// BUCKET_SWITCH is generated: a switch over b returning Rn.SampleGrad(s_aniso, uvw, gx, gy).
float4 SampleBucket(uint b, float3 uvw, float2 gx, float2 gy)
{
    BUCKET_SWITCH
    return float4(0, 0, 0, 0);
}
#endif

float4 PSMain(PSIn i) : SV_Target
{
    // Gradients first, in uniform control flow.
    float2 szf = max(round(i.t1.zw), 1.0);
    float2 uvt = i.tc / szf;
    float2 gx = ddx(uvt), gy = ddy(uvt);

    // Meshed (screen-door) transparency.
    if (i.t2.z > 0.5 && frac((floor(i.pos.x) + floor(i.pos.y)) * 0.5) - 0.25 < 0.0) discard;

    // Untextured: flat colour from palette entry 15.
    if (i.t2.x < 0.5)
        return s_palette.SampleLevel(s_point, float2(0.96875, i.t2.w), 0);

#if NBUCKETS > 0
    int2 k = (int2)round(i.t1.xy);
    uint x0 = (uint)(k.x - 2048) & 2047u;
    uint y0 = (uint)(k.y - 1024) & 1023u;
    uint bank = (uint)(int)(i.t3.z + 0.5) & 1u;
    uint slot = s_slotmap.Load(int3(x0 >> 5, bank * 64 + (y0 >> 5), 0));
    [branch] if (slot != 0) {
        uint4 si = s_slotinfo.Load(slot - 1);
        if ((si.w & 0x100u) && (si.x & 0xFFFFu) == (uint)szf.x && (si.x >> 16) == (uint)szf.y) {
            float2 tile = floor(uvt);
            float2 f = uvt - tile;
            bool2 odd = frac(tile * 0.5) > 0.25;
            if (i.t3.x > 0.5 && odd.x) f.x = 1.0 - f.x;
            if (i.t3.y > 0.5 && odd.y) f.y = 1.0 - f.y;
            float4 c = SampleBucket(si.y, float3(f, (float)si.z), gx, gy);
            if (c.a < 0.5) discard;
            uint mode = si.w & 0xFFu;
            float row = i.t2.w;
            if (mode == 0) {
                // Greyscale through the game's colour ramp (old dumps store value*16).
                float idx = clamp(c.r * (255.0 / 16.0), 0.0, 14.0);
                float lo = floor(idx);
                float4 o = lerp(Pal(lo, row), Pal(min(lo + 1.0, 14.0), row), idx - lo);
                return float4(o.rgb, 1.0);
            }
            // Colour: the native port has no separate lighting value, only the
            // polygon's colour ramp. A neutral grey ramp (roads, scenery) encodes
            // lighting in its brightness; a tinted, flat or black ramp is a surface
            // colour (e.g. spectators' clothes), so use the default full light.
            // Fades: the game lifts/shrinks the ramps; s_fade holds per row how far
            // toward white (t) and how much darker (k) the ramp is than its recent normal.
            // (Optional, follow_fades=1 in the ini; off by default because it
            // washed out/flickered tinted textures in testing.)
            float3 top = Pal(15.0, row).rgb, low = Pal(0.0, row).rgb;
            float tmax = max(top.r, max(top.g, top.b)), tmin = min(top.r, min(top.g, top.b));
            float lmax = max(low.r, max(low.g, low.b));
            bool neutral = (tmax - tmin) < 0.08 && tmax > lmax + 0.05;
#if FOLLOW_FADES
            float2 fk = s_fade.Load(int3(0, (int)(row * 8192.0), 0));
            float light = neutral ? saturate((tmax - fk.x) / max(1.0 - fk.x, 0.001)) : DEFAULT_LIGHT * fk.y;
            float3 col = saturate(c.rgb * light * kMul[min(mode, 15u)] * BRIGHT);
            return float4(lerp(col, 1.0, fk.x), 1.0);
#else
            float light = neutral ? tmax : DEFAULT_LIGHT;
            return float4(saturate(c.rgb * light * kMul[min(mode, 15u)] * BRIGHT), 1.0);
#endif
        }
    }
#endif
    return Original(i);
}
