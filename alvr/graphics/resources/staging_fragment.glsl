#version 300 es
#extension GL_OES_EGL_image_external_essl3 : enable

precision highp float;

uniform highp samplerExternalOES tex;

in vec2 uv;
out vec4 out_color;

void main() {
    vec3 color = texture(tex, uv).rgb;
#ifdef FIX_LIMITED_RANGE
    float luma = dot(color, vec3(0.2126, 0.7152, 0.0722));
    color = 16.0 / 255.0 + luma * (219.0 / 255.0) + (color - luma) * (224.0 / 255.0);
#endif
    out_color = vec4(color, 1.0);
}
