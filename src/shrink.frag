#version 450
// Reads the video chip's column layout (SAND128) straight from memory and writes one plane of a smaller NV12 or P010 picture.
// 10 bit in: a column is 128 bytes = 32 words = 96 samples wide, three 10-bit samples in a word.  8 bit in: 128 samples, four in a word.
layout(constant_id = 0) const int TEN = 1;      // samples coming in have 10 bits
layout(constant_id = 1) const int UV = 0;       // this pass writes the colour plane
layout(constant_id = 3) const int HALF = 0;     // exactly half the size, from the top left corner: far fewer steps
layout(std430, set = 0, binding = 0) readonly buffer S { uint word[]; };
layout(push_constant) uniform P { vec2 scale, off; ivec2 lo, hi; int base, colh; } p;
#ifdef WHOLE
layout(location = 0) out uvec4 o;        // P010: the same shader, writing whole numbers
#else
layout(location = 0) out vec4 o;
#endif

float one(int s, int y) {                       // sample number s of row y
  if (TEN == 1) {
    int c = int((float(s) + 0.5) * (1.0 / 96.0)), r = s - c * 96, w = int((float(r) + 0.5) * (1.0 / 3.0));
    return float((word[p.base + (c * p.colh + y) * 32 + w] >> uint((r - w * 3) * 10)) & 1023u);
  }
  int c = s >> 7, r = s & 127;
  return float((word[p.base + (c * p.colh + y) * 32 + (r >> 2)] >> uint((r & 3) * 8)) & 255u);
}
vec2 at(ivec2 q) {
  q = clamp(q, p.lo, p.hi);
  return UV == 1 ? vec2(one(q.x * 2, q.y), one(q.x * 2 + 1, q.y)) : vec2(one(q.x, q.y), 0.0);
}
// Half size: every new dot is made of samples that lie next to each other in two rows, so two reads are enough.
vec2 half_size(ivec2 g) {
  int s = g.x * (UV == 1 ? 4 : 2), a; uvec2 lo, hi;       // lo: the samples of both rows from s on, packed from bit 0; hi: the fourth one
  if (TEN == 1) {
    int c = int((float(s) + 0.5) * (1.0 / 96.0)), r = s - c * 96, w = int((float(r) + 0.5) * (1.0 / 3.0)); uint k = uint((r - w * 3) * 10);
    a = p.base + (c * p.colh + g.y * 2) * 32 + w;
    uvec2 m = uvec2(word[a], word[a + 1]), n = uvec2(word[a + 32], word[a + 33]);
    lo = (uvec2(m.x, n.x) >> k) | (uvec2(m.y, n.y) << (30u - k)); hi = (uvec2(m.y, n.y) >> k) & 1023u;
  } else {
    a = p.base + ((s >> 7) * p.colh + g.y * 2) * 32 + ((s & 127) >> 2); lo = uvec2(word[a], word[a + 32]) >> uint((s & 2) * 8); hi = lo >> 24;
  }
  const uint b = TEN == 1 ? 10u : 8u, f = TEN == 1 ? 1023u : 255u; uvec2 s0 = lo & f, s1 = (lo >> b) & f;
  if (UV == 0) return vec2(float(s0.x + s0.y + s1.x + s1.y) * 0.25, 0.0);
  uvec2 s2 = (lo >> (2u * b)) & f;                         // colour: three parts of the nearer sample, one of the next
  return vec2(float((s0.x + s0.y) * 3u + s2.x + s2.y), float((s1.x + s1.y) * 3u + hi.x + hi.y)) * 0.125;
}
void main() {
  vec2 v;
  if (HALF == 1) v = half_size(ivec2(gl_FragCoord.xy));
  else {
    vec2 f = gl_FragCoord.xy * p.scale + p.off; ivec2 i = ivec2(floor(f)); f -= vec2(i);
    v = mix(mix(at(i), at(i + ivec2(1, 0)), f.x), mix(at(i + ivec2(0, 1)), at(i + ivec2(1, 1)), f.x), f.y);
  }
#ifdef WHOLE
  o = uvec4(uvec2(v * (TEN == 1 ? 64.0 : 256.0) + 0.5), 0u, 1u);
#else
  o = vec4(v * ((TEN == 1 ? 0.25 : 1.0) / 255.0), 0.0, 1.0);
#endif
}
