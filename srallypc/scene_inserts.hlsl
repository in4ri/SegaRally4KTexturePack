// The lines the add-on adds to srally_pc.exe's own 3D scene shader (its "psms").
// The add-on reads the game's shader text from srally_pc.exe at start-up (or, failing
// that, uses known_scene.hlsl when the game's shader is that exact version), adds each
// part below at its anchor and compiles the result; everything else stays the game's.
// If an anchor is missing (a new game version changed the shader), the textures are left
// alone and the log says so.
//
// Also put in front by the add-on:
//   #define NBUCKETS n         number of replacement texture arrays (one per image size)
//   #define BRIGHT x           [texture_pack] brightness, for colour-mode images
//   Texture2DArray R0 : register(t10); ...   one per bucket
//   #define BUCKET_SWITCH(SMP) [forcecase] switch (b) { case 0: return R0.SampleGrad(SMP, uvw, gx, gy); ... }

//@@DECLS  (after the line declaring struct PO)
Texture2D<uint> rp_atlasmap : register(t7);   // 64 x 64: the port's atlas (x >> 5, y >> 5) -> pack entry + 1
Texture2D<uint> rp_slotmap  : register(t8);   // 64 x 64: sheet (x >> 5, y >> 5) -> pack entry + 1
Buffer<uint4>   rp_slotinfo : register(t9);   // entry: (w | h << 16, bucket, layer, mode | uploaded << 8)
SamplerState    rp_clampa   : register(s14);  // anisotropic, clamped (port textures that don't repeat)
SamplerState    rp_aniso    : register(s15);  // anisotropic, repeating
// Old emulator mode_N.ps colour multipliers, normalised so mode 1 = 1.0 (as the add-on
// for Wanszai's earlier port uses them).
static const float kMul[16] = {
    1.0, 1.0, 2.0 / 1.2, 1.5 / 1.2, 0.8 / 1.2, 0.72 / 1.2, 1.36 / 1.2, 2.4 / 1.2,
    0.84 / 1.2, 0.84 / 1.2, 1.04 / 1.2, 0.68 / 1.2, 1.12 / 1.2, 1.08 / 1.2, 0.735 / 1.2, 2.85 / 1.2 };
#if NBUCKETS > 0
float4 SampleBucket(uint b, float3 uvw, float2 gx, float2 gy)
{
    BUCKET_SWITCH(rp_aniso)
    return float4(0, 0, 0, 0);
}
float4 SampleBucketClamp(uint b, float3 uvw, float2 gx, float2 gy)
{
    BUCKET_SWITCH(rp_clampa)
    return float4(0, 0, 0, 0);
}
#endif

//@@PACK_COLOUR  (before "float4 psms(")
// Colour of a pack image's pixel, through the game's own colour tables.
float3 pack_colour(float4 c, uint mode, uint4 info, uint3 c5)
{
  if (mode == 0) {
    // greyscale image: its grey is the texel brightness (old dumps store texel * 16),
    // coloured by the polygon's palette, luma table and lighting like any texel
    float idx = clamp(c.r * (255.0 / 16.0), 0.0, 14.0);
    uint lo = (uint)floor(idx);
    return lerp(entry(lo, info, c5).rgb, entry(min(lo + 1u, 14u), info, c5).rgb, idx - (float)lo);
  }
  // colour image: lit and faded like the game's own full-colour textures (the Stratos's):
  // each channel's level goes through the colour table at the polygon's light
  float3 L = saturate(c.rgb * kMul[min(mode, 15u)] * BRIGHT) * 31.0;
  uint lu = lumatex.Load(int3(120, (info.y >> 16) & 255, 0));
  uint col = coltex.Load(int3(lu, info.z, 0));
  float3 o;
  [unroll] for (uint ch = 0; ch < 3; ch++) {
    float l = L[ch];
    uint l0 = (uint)floor(l), l1 = min(l0 + 1u, 31u);
    o[ch] = lerp(scx(col, ch * 32u, l0), scx(col, ch * 32u, l1), l - (float)l0);
  }
  return o / 255.0;
}

// Colour of a pack image's pixel on one of the port's own textures (the atlas), the way
// the game colours the atlas texels (its sentry()): unlit polygons show the colour as it
// is, the rest go through the colour table at the polygon's light; mode 0 counts as 1.
float3 atlas_colour(float4 c, uint mode, uint4 info)
{
  float3 L = saturate(c.rgb * kMul[min(max(mode, 1u), 15u)] * BRIGHT) * 31.0;
  if ((info.x & 0x5000000) == 0x5000000) return L / 31.0;
  if (info.x & 0x8000000) L = (L * 14.0 + 15.0) / 31.0;
  uint lu = lumatex.Load(int3(120, (info.y >> 16) & 255, 0));
  uint col = coltex.Load(int3(lu, info.z, 0));
  float3 o;
  [unroll] for (uint ch = 0; ch < 3; ch++) {
    float l = L[ch];
    uint l0 = (uint)floor(l), l1 = min(l0 + 1u, 31u);
    o[ch] = lerp(scx(col, ch * 32u, l0), scx(col, ch * 32u, l1), l - (float)l0);
  }
  return o / 255.0;
}

//@@GRAD  (after "float2 dx = ddx(i.uv), dy = ddy(i.uv);")
  // the pack image's coordinates and their gradients (worked out where every pixel of
  // the quad runs the same code, so the gradients are valid)
  float2 rsz = float2(max(i.tex.z, 1u), max(i.tex.w, 1u));
  float2 ruv = i.uv / rsz, rgx = dx / rsz, rgy = dy / rsz;

//@@BLOCK  (after "uint3 c5 = uint3(pc & 31, (pc >> 5) & 31, (pc >> 10) & 31);")
#if NBUCKETS > 0
  // a texture from the sheet that the pack replaces is drawn from its image
  [branch] if ((attr & 0x1000001u) == 1u) {
    uint slot = rp_slotmap.Load(int3((i.tex.x >> 5) & 63u, (i.tex.y >> 5) & 63u, 0));
    [branch] if (slot != 0u) {
      uint4 si = rp_slotinfo.Load(slot - 1u);
      if ((si.w & 0x100u) && (si.x & 0xFFFFu) == i.tex.z && (si.x >> 16) == i.tex.w) {
        float4 c = SampleBucket(si.y, float3(ruv, (float)si.z), rgx, rgy);
        if (c.a < 0.5) discard;
        return float4(pack_colour(c, si.w & 0xFFu, i.info, c5), pm.y != 0 && pm.z != 4 ? 0.5 : 1.0);
      }
    }
  }
  // one of the port's own textures (Stratos, Lakeside card) that the pack replaces
  [branch] if ((attr & 0x1000001u) == 0x1000001u && i.tex.z != 0u) {
    uint aslot = rp_atlasmap.Load(int3((i.tex.x >> 5) & 63u, (i.tex.y >> 5) & 63u, 0));
    [branch] if (aslot != 0u) {
      uint4 si = rp_slotinfo.Load(aslot - 1u);
      if ((si.w & 0x100u) && (si.x & 0xFFFFu) == i.tex.z && (si.x >> 16) == i.tex.w) {
        float4 c;
        [branch] if (attr & 0x2000000u) c = SampleBucket(si.y, float3(ruv, (float)si.z), rgx, rgy);
        else c = SampleBucketClamp(si.y, float3(ruv, (float)si.z), rgx, rgy);
        if (c.a < 0.5) discard;
        return float4(atlas_colour(c, si.w & 0xFFu, i.info), pm.y != 0 && pm.z != 4 ? 0.5 : 1.0);
      }
    }
  }
#endif
//@@END
