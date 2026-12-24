#version 300 es
#extension GL_EXT_YUV_target : require

precision highp float;
precision highp int;

uniform highp __samplerExternal2DY2YEXT tex;
uniform vec2 frame_size;
out vec4 out_color;

vec3 fetch_yuv(ivec2 pixel) {
    vec3 code = texture(tex, (vec2(pixel) + 0.5) / frame_size).rgb;
    return floor(code * CODE_MAX + 0.5) / CODE_MAX;
}

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy) * 2;
    vec3 yuv = fetch_yuv(p);
    float mean = (yuv.r + fetch_yuv(p + ivec2(1, 0)).r
                        + fetch_yuv(p + ivec2(0, 1)).r
                        + fetch_yuv(p + ivec2(1, 1)).r) * 0.25;
    // Bias quarter-code means by 1/8 code so UNORM rounds ties up without crossing any other rounding boundary.
    out_color = vec4(yuv.gb, mean + 0.125 / CODE_MAX, 1.0);
}
