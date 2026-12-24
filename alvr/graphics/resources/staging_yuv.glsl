#version 300 es
#extension GL_EXT_YUV_target : require

precision highp float;
precision highp int;

uniform highp __samplerExternal2DY2YEXT tex;
uniform highp sampler2D chroma;
uniform vec2 frame_size;
uniform int view_idx;
out vec4 out_color;

vec3 fetch_yuv(ivec2 pixel) {
    vec3 code = texture(tex, (vec2(pixel) + 0.5) / frame_size).rgb;
    return floor(code * CODE_MAX + 0.5) / CODE_MAX;
}

void main() {
    int eye_width = int(frame_size.x) / 2;
    int offset_x = view_idx * eye_width;
    ivec2 p = ivec2(gl_FragCoord.xy) + ivec2(offset_x, 0);
    float y = fetch_yuv(p).r;
    ivec2 c = p / 2;
    ivec2 d = (p & 1) * 2 - 1;
    ivec2 lo = ivec2(offset_x / 2, 0);
    ivec2 hi = lo + ivec2(eye_width, int(frame_size.y)) / 2 - 1;
    ivec2 neighbor = clamp(c + d, lo, hi);

    vec3 a = texelFetch(chroma, c, 0).rgb;
    vec3 b = texelFetch(chroma, ivec2(neighbor.x, c.y), 0).rgb;
    vec3 e = texelFetch(chroma, ivec2(c.x, neighbor.y), 0).rgb;
    vec3 f = texelFetch(chroma, neighbor, 0).rgb;

    // Keep these normalized-luma coefficients in sync with the server's chroma precomputation in rgbtoyuv420.hlsl.
    vec4 means = vec4(a.b, b.b, e.b, f.b);
    vec4 delta = 16.0 * (means - y);
    vec4 w = vec4(9.0, 3.0, 3.0, 1.0) / (1.0 + delta * delta);
    w /= dot(w, vec4(1.0));
    float mu = dot(w, means);
    vec4 centered = means - mu;
    // Amplifying small differences from coding noise between block means discolors thin strokes.
    const float sigma = 6.0 / 255.0;
    float variance = dot(w, centered * centered);
    vec4 k = w * (1.0 + centered * (y - mu) / (variance + sigma * sigma));
    vec2 uv = vec2(dot(k, vec4(a.r, b.r, e.r, f.r)),
                   dot(k, vec4(a.g, b.g, e.g, f.g)));
    uv -= (CODE_MAX + 1.0) * 0.5 / CODE_MAX;
    vec3 rgb = vec3(y + 1.5748 * uv.y,
                    y - 0.187324 * uv.x - 0.468124 * uv.y,
                    y + 1.8556 * uv.x);
    out_color = vec4(clamp(rgb, 0.0, 1.0), 1.0);
}
