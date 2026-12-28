#version 450
// The quick way for 10-bit pictures made exactly half as big (4K film on a 1080p screen): four new samples in one go.
// The new plane is drawn as if it had 64-bit dots. The graphics chip keeps pictures in 64-byte tiles, 16 bytes a row for a 16-bit plane (8x4) and
// for a two-colour plane (4x4), but 32 bytes a row for 64-bit dots (4x2). The bytes lie in the same order, so only the position has to be worked out.
layout(constant_id = 1) const int UV = 0;
layout(std430, set = 0, binding = 0) readonly buffer S { uint word[]; };
layout(push_constant) uniform P { vec2 scale, off; ivec2 lo, hi; int base, colh; } p;
layout(location = 0) out uvec4 o;

void main() {
  ivec2 g = ivec2(gl_FragCoord.xy);
  // the dot's bytes start 'col' samples into row y of the real plane; s is the first source sample: two for each new one, side by side
  int col = (g.x & ~7) * 2 + (g.x & 4) * 2 + (g.x & 1) * 4, y = (g.y & ~3) * 2 + (g.y & 2) * 2 + (g.y & 1) * 2 + ((g.x >> 1) & 1), s = col * 2;
  int c = int((float(s) + 0.5) * (1.0 / 96.0)), r = s - c * 96, w = int((float(r) + 0.5) * (1.0 / 3.0)); uint k = uint((r - w * 3) * 10), q = 30u - k;
  int a = p.base + (c * p.colh + y * 2) * 32 + w;
  uvec4 m = uvec4(word[a], word[a + 1], word[a + 2], word[a + 3]), n = uvec4(word[a + 32], word[a + 33], word[a + 34], word[a + 35]);
  uvec3 t = (m.xyz >> k) | (m.yzw << q), u = (n.xyz >> k) | (n.yzw << q);      // eight samples of each row, three in a word, from bit 0
  uvec3 e = (t & 0x3FF003FFu) + (u & 0x3FF003FFu), d = ((t >> 10) & 1023u) + ((u >> 10) & 1023u);   // both rows added: e holds samples 0 2 3 5 6, d holds 1 4 7
  uvec3 l = e & 2047u, h = e >> 20;
  if (UV == 0) o = uvec4(l.x + d.x, h.x + l.y, d.y + h.y, l.z + d.z) << 4;     // sum of four 10-bit samples, average, moved up 6 bits
  else o = uvec4(l.x * 3u + h.x, d.x * 3u + l.y, d.y * 3u + l.z, h.y * 3u + d.z) << 3;   // colour: three parts of the nearer sample, one of the next
}
