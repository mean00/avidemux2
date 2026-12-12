#version 450
// YV12 / I420 (software upload path): three single-channel planes, binding 1 = Cb, binding 2 = Cr
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 outColor;
layout(set = 0, binding = 0) uniform sampler2D lumaTex;
layout(set = 0, binding = 1) uniform sampler2D cbTex;
layout(set = 0, binding = 2) uniform sampler2D crTex;
layout(push_constant) uniform PC
{
    mat4 yuv2rgb;
    vec2 lumaScale;
    vec2 chromaScale;
    vec2 chromaOffset;
    vec2 lumaMax;
    vec2 chromaMax;
} pc;
void main()
{
    float y = texture(lumaTex, min(uv * pc.lumaScale, pc.lumaMax)).r;
    vec2 cuv = min(uv * pc.chromaScale + pc.chromaOffset, pc.chromaMax);
    float cb = texture(cbTex, cuv).r;
    float cr = texture(crTex, cuv).r;
    vec3 rgb = (pc.yuv2rgb * vec4(y, cb, cr, 1.0)).rgb;
    outColor = vec4(clamp(rgb, 0.0, 1.0), 1.0);
}
