#version 460
// Fullscreen quad from gl_VertexID (0..3), for the EFB copy and present passes.
void main()
{
    if ((gl_VertexID & 2) == 0)
        gl_Position.x = -1.0;
    else
        gl_Position.x = +1.0;

    if (((gl_VertexID + 1) & 2) == 0)
        gl_Position.y = +1.0;
    else
        gl_Position.y = -1.0;

    gl_Position.zw = vec2(0.5, 1.0);
}
