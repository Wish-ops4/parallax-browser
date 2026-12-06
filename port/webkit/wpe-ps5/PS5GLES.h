/*
 * PS5GLES.h - the title renders on ANGLE (OpenGL ES 3.1 on Vulkan, over RADV;
 * HANDOVER-radv.md Phase 2): its shaders, written for desktop GL 4.6 core
 * (the retired ps5-opengl build's context), and its BGRA textures.
 */
#pragma once

#include <epoxy/gl.h>
#include <string>
#include <string.h>

// The title's shaders are written as "#version 430 core" (std430 SSBOs,
// unpackUnorm4x8, gl_VertexID): all of it is in ES 3.1, which also wants
// default precisions.
static inline std::string ps5ShaderSource(const char* source)
{
    static const char desktop[] = "#version 430 core";
    if (strncmp(source, desktop, sizeof(desktop) - 1))
        return source;
    return std::string("#version 310 es\nprecision highp float;\nprecision highp int;\n") + (source + sizeof(desktop) - 1);
}
// ES takes BGRA pixels only into BGRA textures (EXT_texture_format_BGRA8888:
// the internal format is GL_BGRA_EXT too).
static constexpr GLenum kPS5BGRAInternalFormat = GL_BGRA_EXT;

// glShaderSource with ps5ShaderSource's text.
static inline void ps5ShaderSourceGL(GLuint shader, const char* source)
{
    std::string text = ps5ShaderSource(source);
    const char* p = text.c_str();
    glShaderSource(shader, 1, &p, nullptr);
}
