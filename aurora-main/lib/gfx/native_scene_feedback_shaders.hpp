#pragma once
// Scene feedback shaders. Standard library only: the GXM shader bank
// generator compiles every copy mode and the glare brightness program
// (docs/optimizations/rendering/offline-shader-bank.md).
#include <string>
#include <string_view>

namespace aurora::gfx::scene_feedback::shaders {
// Copy modes:
//   0/1: 1-tap copy (bit 0 RGB565 quantization)
//   2/3: 4-tap +/-0.5 source-texel box filter (bit 0 RGB565 quantization)
//   4/5: full-footprint multi-tap area box downsample for >2x reductions (bit 0 RGB565)
//   6:   13-tap overlapping bloom downsample (Jimenez 2014) for glare pyramid levels
inline constexpr unsigned AreaMode = 4;
inline constexpr unsigned GlareDownsampleMode = 6;
inline constexpr unsigned CopyModes = 7;
inline std::string copy_label(unsigned mode) {
  return "Native scene feedback capture " + std::to_string(mode);
}

inline constexpr std::string_view BrightLabel = "Native scene glare brightness";
inline constexpr std::string_view Vertex = R"(
out vec2 v_uv;
const vec2 positions[3] = vec2[3](vec2(-1.0, 1.0), vec2(-1.0, -3.0), vec2(3.0, 1.0));
const vec2 uvs[3] = vec2[3](vec2(0.0, 0.0), vec2(0.0, 2.0), vec2(2.0, 0.0));
void main() { gl_Position = aur_position(vec4(positions[gl_VertexID], 0.0, 1.0)); v_uv = uvs[gl_VertexID]; }
)";
inline constexpr std::string_view SampleVertex = R"(
uniform vec4 source_rect;
uniform vec4 options;
out vec2 v_sample0;
const vec2 positions[3] = vec2[3](vec2(-1.0, 1.0), vec2(-1.0, -3.0), vec2(3.0, 1.0));
const vec2 uvs[3] = vec2[3](vec2(0.0, 0.0), vec2(0.0, 2.0), vec2(2.0, 0.0));
void main() {
  gl_Position=aur_position(vec4(positions[gl_VertexID],0.0,1.0));
  v_sample0=source_rect.xy+uvs[gl_VertexID]*source_rect.zw;
}
)";
inline std::string copy_vertex(unsigned mode) {
  const bool box4 = mode == 2 || mode == 3;
  std::string source(SampleVertex);

  if (!box4)
    return source;

  source.insert(source.find("const vec2 positions"), "out vec2 v_sample1;\nout vec2 v_sample2;\nout vec2 v_sample3;\n");
  source.insert(source.rfind('}'),
                "  vec2 uv=v_sample0;\n  v_sample0=uv-options.xy;\n  v_sample1=uv+vec2(options.x,-options.y);\n  v_sample2=uv+vec2(-options.x,options.y);\n  v_sample3=uv+options.xy;\n");
  return source;
}

inline std::string copy_fragment(unsigned mode) {
  if (mode == GlareDownsampleMode) {
    return R"(uniform sampler2D tex0;
uniform vec4 options;
in vec2 v_sample0;
layout(location = 0) out vec4 frag_color;
void main() {
  vec2 h = options.xy;
  vec2 d = 2.0 * h;
  vec2 lim = options.zw;
  vec4 c = 0.125 * texture(tex0, min(v_sample0, lim));
  c += 0.125 * (
    texture(tex0, min(max(v_sample0 + vec2(-h.x, -h.y), vec2(0.0)), lim)) +
    texture(tex0, min(max(v_sample0 + vec2( h.x, -h.y), vec2(0.0)), lim)) +
    texture(tex0, min(max(v_sample0 + vec2(-h.x,  h.y), vec2(0.0)), lim)) +
    texture(tex0, min(max(v_sample0 + vec2( h.x,  h.y), vec2(0.0)), lim)));
  c += 0.0625 * (
    texture(tex0, min(max(v_sample0 + vec2(-d.x, 0.0), vec2(0.0)), lim)) +
    texture(tex0, min(max(v_sample0 + vec2( d.x, 0.0), vec2(0.0)), lim)) +
    texture(tex0, min(max(v_sample0 + vec2(0.0, -d.y), vec2(0.0)), lim)) +
    texture(tex0, min(max(v_sample0 + vec2(0.0,  d.y), vec2(0.0)), lim)));
  c += 0.03125 * (
    texture(tex0, min(max(v_sample0 + vec2(-d.x, -d.y), vec2(0.0)), lim)) +
    texture(tex0, min(max(v_sample0 + vec2( d.x, -d.y), vec2(0.0)), lim)) +
    texture(tex0, min(max(v_sample0 + vec2(-d.x,  d.y), vec2(0.0)), lim)) +
    texture(tex0, min(max(v_sample0 + vec2( d.x,  d.y), vec2(0.0)), lim)));
  frag_color = c;
}
)";
  }

  const bool rgb565 = (mode & 1) != 0;

  if (mode == AreaMode || mode == (AreaMode | 1u)) {
    std::string source = R"(uniform sampler2D tex0;
uniform vec4 options;
in vec2 v_sample0;
layout(location = 0) out vec4 frag_color;
void main() {
  vec2 step_uv = options.xy;
  vec2 count = options.zw;
  vec2 origin = v_sample0 - 0.5 * step_uv * (count - 1.0);
  vec4 acc = vec4(0.0);
  for (int y = 0; y < 8; ++y) {
    if (float(y) >= count.y) break;
    for (int x = 0; x < 8; ++x) {
      if (float(x) >= count.x) break;
      acc += texture(tex0, origin + vec2(float(x), float(y)) * step_uv);
    }
  }
  vec4 c = acc / (count.x * count.y);
)";
    if (rgb565)
      source += "  c=vec4(floor(clamp(c.rgb,0.0,1.0)*vec3(31.0,63.0,31.0)+0.5)/vec3(31.0,63.0,31.0),1.0);\n";
    source += "  frag_color=c;\n}\n";
    return source;
  }

  const bool box = (mode & 2) != 0;
  std::string source = "uniform sampler2D tex0;\nin vec2 v_sample0;\n";

  if (box)
    source += "in vec2 v_sample1;\nin vec2 v_sample2;\nin vec2 v_sample3;\n";

  source += "layout(location = 0) out vec4 frag_color;\nvoid main() {\n  vec4 c=";
  source += box ? "0.25*(texture(tex0,v_sample0)+texture(tex0,v_sample1)+texture(tex0,v_sample2)+texture(tex0,v_sample3));\n" : "texture(tex0,v_sample0);\n";

  if (rgb565)
    source += "  c=vec4(floor(clamp(c.rgb,0.0,1.0)*vec3(31.0,63.0,31.0)+0.5)/vec3(31.0,63.0,31.0),1.0);\n";

  source += "  frag_color=c;\n}\n";
  return source;
}

inline constexpr std::string_view Bright = R"(
uniform sampler2D tex0;
uniform vec4 thresholds;
uniform vec4 scale;
in vec2 v_uv;
layout(location = 0) out vec4 frag_color;
void main() {
  float intensity = scale.y;
  if (intensity <= 0.0001) {
    frag_color = vec4(0.0);
    return;
  }
  vec3 rgb = texture(tex0, v_uv).rgb;
  float l = dot(rgb, vec3(77.0, 150.0, 29.0) / 256.0);
  float bloom = l;
  if (l < thresholds.x) {
    float t = clamp(l / max(thresholds.x, 0.001), 0.0, 1.0);
    bloom = l * (1.0 - thresholds.z * (1.0 - t * t));
  } else if (l > thresholds.y) {
    bloom = l + l * thresholds.w;
  }
  bloom = clamp(bloom, 0.0, 1.0) * scale.x * intensity;
  vec3 bloomRgb = mix(vec3(bloom), rgb * (bloom / max(l, 0.001)), 0.65);
  frag_color = vec4(bloomRgb, 1.0);
}
)";
} // namespace aurora::gfx::scene_feedback::shaders
