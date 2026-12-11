// SPDX-License-Identifier: AGPL-3.0-only
//
// One triangle that covers the viewport, so no vertex buffer is needed.
// The texture coordinates run 0..1 across the viewport, top row first:
// clip space has y pointing up.
#version 460

layout (location = 0) out vec2 uv;

void main()
{
    vec2 corner = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    uv          = vec2(corner.x, 1.0 - corner.y);
    gl_Position = vec4(corner * 2.0 - 1.0, 0.0, 1.0);
}
