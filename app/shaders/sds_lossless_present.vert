#version 450

layout(push_constant) uniform PresentPush {
    vec4 rectNdc; // {left, top, right, bottom}
} pc;

layout(location = 0) out vec2 outUv;

void main()
{
    vec2 uv = vec2(float(gl_VertexIndex & 1), float((gl_VertexIndex >> 1) & 1));
    vec2 pos = mix(pc.rectNdc.xy, pc.rectNdc.zw, uv);
    gl_Position = vec4(pos, 0.0, 1.0);
    outUv = uv;
}
