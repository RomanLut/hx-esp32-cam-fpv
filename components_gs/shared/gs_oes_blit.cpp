#include "gs_oes_blit.h"

#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#include "Log.h"

namespace gs::render
{

namespace
{

const char* kVertexShader =
    "attribute vec2 a_pos;\n"
    "uniform mat4 u_st;\n"
    "varying vec2 v_uv;\n"
    "void main()\n"
    "{\n"
    // Target row 0 (bottom of the viewport, a_pos.y = -1) receives the top of the
    // image: SurfaceTexture coordinates have v = 1 at the top, the CPU frame path
    // uploads the top row first, and the shader renderer expects that orientation.
    "    vec2 uv = vec2(a_pos.x * 0.5 + 0.5, 0.5 - a_pos.y * 0.5);\n"
    "    v_uv = (u_st * vec4(uv, 0.0, 1.0)).xy;\n"
    "    gl_Position = vec4(a_pos, 0.0, 1.0);\n"
    "}\n";

const char* kFragmentShader =
    "#extension GL_OES_EGL_image_external : require\n"
    "precision mediump float;\n"
    "uniform samplerExternalOES u_tex;\n"
    "varying vec2 v_uv;\n"
    "void main()\n"
    "{\n"
    "    gl_FragColor = vec4(texture2D(u_tex, v_uv).rgb, 1.0);\n"
    "}\n";

//===================================================================================
//===================================================================================
// Compiles one shader stage; returns 0 and logs on failure.
GLuint compileShader(GLenum type, const char* source)
{
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok == 0)
    {
        char log[512] = {};
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        LOGE("OES blit shader compile failed: {}", log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

}

//===================================================================================
//===================================================================================
// Builds the blit program once per GL context.
bool OesBlitter::ensureProgram()
{
    if (m_program != 0)
    {
        return true;
    }
    const GLuint vs = compileShader(GL_VERTEX_SHADER, kVertexShader);
    const GLuint fs = compileShader(GL_FRAGMENT_SHADER, kFragmentShader);
    if (vs == 0 || fs == 0)
    {
        glDeleteShader(vs);
        glDeleteShader(fs);
        return false;
    }
    GLuint program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, fs);
    glLinkProgram(program);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (ok == 0)
    {
        LOGE("OES blit program link failed");
        glDeleteProgram(program);
        return false;
    }
    m_program = program;
    m_attr_pos = glGetAttribLocation(program, "a_pos");
    m_uniform_transform = glGetUniformLocation(program, "u_st");
    m_uniform_texture = glGetUniformLocation(program, "u_tex");
    glGenFramebuffers(1, &m_fbo);
    return true;
}

//===================================================================================
//===================================================================================
// Draws the OES image into target_texture (allocated as RGBA width x height).
bool OesBlitter::blit(unsigned int oes_texture,
                      const float st_transform[16],
                      unsigned int target_texture,
                      int width,
                      int height,
                      bool allocate)
{
    if (width <= 0 || height <= 0 || target_texture == 0 || !ensureProgram())
    {
        return false;
    }
    if (allocate || m_target_texture != target_texture || m_target_width != width || m_target_height != height)
    {
        glBindTexture(GL_TEXTURE_2D, target_texture);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindFramebuffer(GL_FRAMEBUFFER, m_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target_texture, 0);
        const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (status != GL_FRAMEBUFFER_COMPLETE)
        {
            LOGE("OES blit framebuffer incomplete: 0x{:04x}", static_cast<unsigned int>(status));
            m_target_texture = 0;
            return false;
        }
        m_target_texture = target_texture;
        m_target_width = width;
        m_target_height = height;
    }

    static const GLfloat kQuad[] = {-1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f};
    glBindFramebuffer(GL_FRAMEBUFFER, m_fbo);
    glViewport(0, 0, width, height);
    glDisable(GL_BLEND);
    glUseProgram(m_program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, oes_texture);
    glUniform1i(m_uniform_texture, 0);
    glUniformMatrix4fv(m_uniform_transform, 1, GL_FALSE, st_transform);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glVertexAttribPointer(static_cast<GLuint>(m_attr_pos), 2, GL_FLOAT, GL_FALSE, 0, kQuad);
    glEnableVertexAttribArray(static_cast<GLuint>(m_attr_pos));
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(static_cast<GLuint>(m_attr_pos));
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    // The renderer draws its overlays with blending enabled globally
    // (applyPendingSurfaceLocked); restore it.
    glEnable(GL_BLEND);
    return true;
}

//===================================================================================
//===================================================================================
// Reads the last blit target back (RGBA). Texture row 0 is the picture's top row, and
// glReadPixels returns row 0 first, so the rows come out in CPU frame order.
bool OesBlitter::readPixels(uint8_t* out, size_t size) const
{
    if (out == nullptr || m_fbo == 0 || m_target_texture == 0 ||
        size < static_cast<size_t>(m_target_width) * static_cast<size_t>(m_target_height) * 4)
    {
        return false;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, m_fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, m_target_width, m_target_height, GL_RGBA, GL_UNSIGNED_BYTE, out);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return glGetError() == GL_NO_ERROR;
}

//===================================================================================
//===================================================================================
// Deletes the GL objects; call on the GL thread before the context goes away.
void OesBlitter::release()
{
    if (m_program != 0)
    {
        glDeleteProgram(m_program);
        m_program = 0;
    }
    if (m_fbo != 0)
    {
        glDeleteFramebuffers(1, &m_fbo);
        m_fbo = 0;
    }
    m_target_texture = 0;
    m_target_width = 0;
    m_target_height = 0;
}

}
