// SPDX-License-Identifier: AGPL-3.0-only
//
// NV12 to RGB. The console sends BT.709 with limited range.
#version 460

layout (location = 0) in vec2 uv;
layout (location = 0) out vec4 color;

layout (binding = 0) uniform sampler2D luma;
layout (binding = 1) uniform sampler2D chroma;

void main()
{
    float y   = (texture(luma, uv).r - 16.0 / 255.0) * (255.0 / 219.0);
    vec2 cbcr = (texture(chroma, uv).rg - 128.0 / 255.0) * (255.0 / 224.0);
    color     = vec4(y + 1.5748 * cbcr.y,
                     y - 0.1873 * cbcr.x - 0.4681 * cbcr.y,
                     y + 1.8556 * cbcr.x,
                     1.0);
}
