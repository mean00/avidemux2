#version 450
// NV12 / P010 / P012: luma plane + interleaved CbCr plane
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 outColor;
layout(set = 0, binding = 0) uniform sampler2D lumaTex;
layout(set = 0, binding = 1) uniform sampler2D chromaTex;
layout(push_constant) uniform PC
{
    mat4 yuv2rgb;       // range expansion, bit depth scale and matrix, applied to (y, cb, cr, 1)
    vec2 lumaScale;     // visible size / allocated texture size
    vec2 chromaScale;
    vec2 chromaOffset;  // chroma siting, in chroma texture coordinates
    vec2 lumaMax;       // last visible texel centre, keeps linear filtering out of the coded-size padding
    vec2 chromaMax;
} pc;
void main()
{
    float y = texture(lumaTex, min(uv * pc.lumaScale, pc.lumaMax)).r;
    vec2 c = texture(chromaTex, min(uv * pc.chromaScale + pc.chromaOffset, pc.chromaMax)).rg;
    vec3 rgb = (pc.yuv2rgb * vec4(y, c, 1.0)).rgb;
    outColor = vec4(clamp(rgb, 0.0, 1.0), 1.0);
}
