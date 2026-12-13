cbuffer S : register(b0) { float4 vps[64]; float4 org; };
cbuffer P : register(b1) { uint4 pm; };
Texture2D<uint> sheet : register(t0);
Texture2D<uint> paltex : register(t1);
Texture2D<uint> cxtex : register(t2);
Texture2D<uint> lumatex : register(t3);
Texture2D<uint> coltex : register(t4);
Texture2D<uint> sttex : register(t6);
Texture2D<uint> ltabtex : register(t5);
struct VI { float3 pos : POSITION; float3 n : NORMAL; float3 pc0 : CORNER0; float3 pc1 : CORNER1; float3 pc2 : CORNER2; float3 pc3 : CORNER3; float3 fc : CORNER4;
            float2 uv : TEXCOORD1; uint4 tex : TEXCOORD2; uint3 acr : TEXCOORD3;
            float4 m0 : INST0; float4 m1 : INST1; float4 m2 : INST2; float3 light : INST3; float4 eye : INST4; uint4 idx : INST5; };
struct PO { float4 pos : SV_Position; float2 uv : TEXCOORD0; nointerpolation uint4 tex : TEXCOORD1; nointerpolation uint4 info : TEXCOORD2; float cz : TEXCOORD3; };
#ifdef MS_DDIV
#define KDIV(a, b) ((float)((double)(a) / (double)(b)))
#else
#define KDIV(a, b) ((a) / (b))
#endif
float sort_key(float z[4], uint nv, bool far, bool nearest) {
  uint k, n = 0;
  if (far) { float m = z[0]; for (k = 1; k < nv; k++) if (z[k] > m) m = z[k]; return m; }
  if (nearest) { float m = z[0]; for (k = 1; k < nv; k++) if (z[k] < m) m = z[k]; return m < 0.01f ? 0.01f : m; }
  precise float sum = 0.0f;
  for (k = 0; k < nv; k++) {
    precise float zp = z[k], zq = z[(k + 1) % nv], dp = zp - 0.01f, dq = zq - 0.01f;
    if (dp >= 0) { sum = sum + zp; n++; }
    if ((dp >= 0) != (dq >= 0)) { precise float dd = dp - dq; precise float tt = KDIV(dp, dd); sum = sum + (zp + (zq - zp) * tt); n++; }
  }
  if (n >= 3) { precise float r = KDIV(sum, (float)n); return r; }
  precise float s2 = 0.0f;
  for (k = 0; k < nv; k++) s2 = s2 + z[k];
  precise float r2 = KDIV(s2, (float)nv); return r2;
}
uint depth_code(float key, uint tb) {
  uint K = key > 0.0f ? asuint(key) >> 11 : 0;
  K = min(K, 0xfffffu);
  return 0x3f000000u - (K * 32u + (31u - (tb & 31u)));
}
PO vsms(VI i) {
  PO o;
  float3 c0 = i.m0.xyz, c1 = float3(i.m0.w, i.m1.xy), c2 = float3(i.m1.zw, i.m2.x), t = i.m2.yzw;
  float3 q = c0 * i.pos.x + c1 * i.pos.y + c2 * i.pos.z + t;
  precise float3 p0 = c0 * i.fc.x + c1 * i.fc.y + c2 * i.fc.z + t;
  uint attr = i.acr.x;
  float3 pc[4] = { i.pc0, i.pc1, i.pc2, i.pc3 };
  float zc[4];
  [unroll] for (uint k = 0; k < 4; k++) { precise float zz = c0.z * pc[k].x + c1.z * pc[k].y + c2.z * pc[k].z + t.z; zc[k] = zz; }
  uint dep = depth_code(sort_key(zc, ((attr & 32) != 0) != ((attr & 0x200000) != 0) ? 4 : 3, (attr & 64) != 0, (attr & 0x2000) != 0), attr >> 16);
  precise float3 n;
  if (attr & 16) {
    precise float3 a0 = cross(c1, c2), a1 = cross(c2, c0), a2 = cross(c0, c1);
    n = a0 * i.n.x + a1 * i.n.y + a2 * i.n.z;
    precise float l2 = n.x * n.x + n.y * n.y + n.z * n.z; precise float l = sqrt(l2);
    if (l > 0) n = float3(KDIV(n.x, l), KDIV(n.y, l), KDIV(n.z, l));
  } else n = c0 * i.n.x + c1 * i.n.y + c2 * i.n.z;
  bool culled = false;
  precise float side = n.x * p0.x + n.y * p0.y + n.z * p0.z;
  if (side < 0) { if (attr & 8) n = -n; else culled = true; }
  uint w = ltabtex.Load(int3((attr >> 8) & 31, i.idx.w, 0));
  precise float d = n.x * i.light.x + n.y * i.light.y + n.z * i.light.z;
  if (d < 0.0f) d = 0.0f;
  precise float inten = KDIV((float)((w >> 8) & 255), 255.0f) + KDIV((float)(w & 255), 255.0f) * d;
  if (inten > 1.0f) inten = 1.0f;
  precise float lf = saturate(inten) * 255.0f + 0.5f;
  uint level = (uint)lf;
  float4 vp = vps[i.idx.y];
  float z = q.z;
  o.pos = float4(((i.eye.x - vp.x) * z + i.eye.z * q.x) / vp.z * 2.0 - z, z - ((i.eye.y - vp.y) * z - i.eye.w * q.y) / vp.w * 2.0, 0.01, z);
  if (culled || (attr & pm.x) != 0) o.pos = float4(2, 2, 0, 1);
  o.cz = z;
  o.uv = i.uv; o.tex = i.tex; o.info = uint4(attr | (culled ? 0x80000000u : 0u), i.acr.y, level, dep);
  return o;
}
float4 entry(uint t, uint4 info, uint3 c5) {
  uint lu = lumatex.Load(int3((t * 8) & 127, (info.y >> 16) & 255, 0));
  uint col = coltex.Load(int3(lu, info.z, 0));
  float3 c = float3(cxtex.Load(int3(col, c5.x, 0)), cxtex.Load(int3(col, 32 + c5.y, 0)), cxtex.Load(int3(col, 64 + c5.z, 0)));
  return float4(c / 255.0, ((info.x & 2) && t == 15) ? 0.0 : 1.0);
}
float scx(uint col, uint ch, uint l) {
  if (l < 20u && (l & 1u)) return 0.5 * (float)(cxtex.Load(int3(col, ch + l - 1u, 0)) + cxtex.Load(int3(col, ch + l + 1u, 0)));
  return (float)cxtex.Load(int3(col, ch + l, 0));
}
float4 sentry(uint t, uint4 info) {
  if ((info.x & 0x5000000) == 0x5000000) return float4(float3(t & 31u, (t >> 5) & 31u, (t >> 10) & 31u) / 31.0, (float)((t >> 15) & 1));
  uint lu = lumatex.Load(int3(120, (info.y >> 16) & 255, 0));
  uint col = coltex.Load(int3(lu, info.z, 0));
  uint3 l = uint3(t & 31u, (t >> 5) & 31u, (t >> 10) & 31u);
  if (info.x & 0x8000000) l = (l * 14u + 15u) / 31u;
  float3 c = float3(scx(col, 0u, l.x), scx(col, 32u, l.y), scx(col, 64u, l.z));
  return float4(c / 255.0, (float)((t >> 15) & 1));
}
uint stexel(int ix, int iy, uint4 tex, uint attr) {
  int w = (int)max(tex.z, 1u), h = (int)max(tex.w, 1u);
  return sttex.Load(int3((int)tex.x + clamp(ix, 0, w - 1), (int)tex.y + clamp(iy, 0, h - 1), 0));
}
float2 stuv(float2 p, uint4 tex, uint attr) {
  if (attr & 0x2000000) { float2 s = float2(max(tex.z, 1u), max(tex.w, 1u)); p -= floor(p / s) * s; }
  return p;
}
uint texel(int ix, int iy, uint4 tex) {
  uint w = max(tex.z, 1u), h = max(tex.w, 1u);
  uint x = (uint)ix & (w - 1), y = (uint)iy & (h - 1);
  uint col = (tex.x + x) & 2047, row = (tex.y & 1024) | ((tex.y + y) & 1023);
  return sheet.Load(int3(col, row, 0));
}
float4 tent(int ix, int iy, uint4 tex, uint4 info, uint3 c5) {
  [branch] if (info.x & 0x1000000) return sentry(stexel(ix, iy, tex, info.x), info);
  return entry(texel(ix, iy, tex), info, c5);
}
float4 psms(PO i, out float depth : SV_Depth) : SV_Target {
  uint attr = i.info.x;
  float2 dx = ddx(i.uv), dy = ddy(i.uv);
  depth = asfloat(i.info.w);
  if ((attr & 0x11000000) == 0x1000000 || (attr & 0x20000000)) depth = asfloat(depth_code(i.cz, attr >> 16));
  if (pm.z == 1) return float4(1, 0, 1, 1);
  if (pm.z == 2) discard;
  if (pm.z == 3) return float4(0, 0, 0, 0.5);
  if ((attr & 4) && pm.y == 0) { int2 n = (int2)floor((i.pos.xy - org.xy) / org.z); if (((n.x + n.y) & 1) != 1) discard; }
  uint pc = paltex.Load(int3(i.info.y & 1023, 0, 0));
  uint3 c5 = uint3(pc & 31, (pc >> 5) & 31, (pc >> 10) & 31);
  float3 rgb;
  int ns = 0; float2 ax = 0;
  [branch] if ((attr & 1) && org.w > 1.0) {
    float px = dot(dx, dx), py = dot(dy, dy);
    if (max(px, py) > 1.0) { float n = min(ceil(sqrt(max(px, py) / max(min(px, py), 1e-12))), org.w); if (n > 1.0) { ns = (int)n; ax = px >= py ? dx : dy; } }
  }
  [branch] if (ns > 1) {
    float3 acc = 0; float wsum = 0;
    [loop] for (int k = 0; k < ns; k++) {
      float2 f = i.uv + ax * (((float)k + 0.5) / (float)ns - 0.5); if (attr & 0x1000000) f = stuv(f, i.tex, attr);
      f -= 0.5; float2 b = floor(f); float2 a = f - b; int2 q = (int2)b;
      float4 c00 = tent(q.x, q.y, i.tex, i.info, c5), c10 = tent(q.x + 1, q.y, i.tex, i.info, c5);
      float4 c01 = tent(q.x, q.y + 1, i.tex, i.info, c5), c11 = tent(q.x + 1, q.y + 1, i.tex, i.info, c5);
      float w00 = (1 - a.x) * (1 - a.y) * c00.a, w10 = a.x * (1 - a.y) * c10.a, w01 = (1 - a.x) * a.y * c01.a, w11 = a.x * a.y * c11.a;
      acc += c00.rgb * w00 + c10.rgb * w10 + c01.rgb * w01 + c11.rgb * w11; wsum += w00 + w10 + w01 + w11;
    }
    if (wsum <= 0.0) discard;
    rgb = acc / wsum;
    if (wsum < 0.5 * (float)ns) discard;
  } else if ((attr & 0x1000000) && (attr & 1)) {
    float2 f = stuv(i.uv, i.tex, attr) - 0.5; float2 b = floor(f); float2 a = f - b; int2 q = (int2)b;
    float4 c00 = sentry(stexel(q.x, q.y, i.tex, attr), i.info), c10 = sentry(stexel(q.x + 1, q.y, i.tex, attr), i.info);
    float4 c01 = sentry(stexel(q.x, q.y + 1, i.tex, attr), i.info), c11 = sentry(stexel(q.x + 1, q.y + 1, i.tex, attr), i.info);
    float w00 = (1 - a.x) * (1 - a.y) * c00.a, w10 = a.x * (1 - a.y) * c10.a, w01 = (1 - a.x) * a.y * c01.a, w11 = a.x * a.y * c11.a;
    float ws = w00 + w10 + w01 + w11;
    if (ws <= 0.0) discard;
    rgb = (c00.rgb * w00 + c10.rgb * w10 + c01.rgb * w01 + c11.rgb * w11) / ws;
    if (ws < 0.5) discard;
  } else if (attr & 0x1000000) rgb = sentry(i.tex.x | 0x8000u, i.info).rgb;
  else if (attr & 1) {
    float2 f = i.uv - 0.5; float2 b = floor(f); float2 a = f - b; int2 q = (int2)b;
    float4 c00 = entry(texel(q.x, q.y, i.tex), i.info, c5), c10 = entry(texel(q.x + 1, q.y, i.tex), i.info, c5);
    float4 c01 = entry(texel(q.x, q.y + 1, i.tex), i.info, c5), c11 = entry(texel(q.x + 1, q.y + 1, i.tex), i.info, c5);
    float w00 = (1 - a.x) * (1 - a.y) * c00.a, w10 = a.x * (1 - a.y) * c10.a, w01 = (1 - a.x) * a.y * c01.a, w11 = a.x * a.y * c11.a;
    float ws = w00 + w10 + w01 + w11;
    if (ws <= 0.0) discard;
    rgb = (c00.rgb * w00 + c10.rgb * w10 + c01.rgb * w01 + c11.rgb * w11) / ws;
    if (ws < 0.5) discard;
  } else rgb = entry(15, i.info, c5).rgb;
  return float4(rgb, pm.y != 0 && pm.z != 4 ? 0.5 : 1.0);
}
