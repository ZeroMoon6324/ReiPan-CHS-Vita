// The render thread's GL front end (vita_glrt.cpp).
//
// Included after <vitaGL.h> by the renderer's three files only: every GL call
// they make goes through rt_*.  While the render thread runs, the calls that
// return nothing are recorded -- with copies of the client data they point at
// -- and run in order on the render thread, a frame behind the game; the few
// that return something first wait for the render thread to finish what is
// queued, then run here.  Before the thread starts, and with debug bit
// 2147483648 set at start-up, every call goes straight through.
#pragma once

#include <vitaGL.h>

void VitaRtStart(void);          // after vglInitExtended; no-op when disabled
// vglSwapBuffers hands the frame to the render thread, after waiting for the
// frame before it to finish there.
void VitaRtSync(void);           // everything issued so far has run
bool VitaRtActive(void);
void VitaRtLogStats(unsigned frames);

// A whole draw run on the render thread: fn(payload), in order with the
// recorded calls.  fn calls vitaGL itself (its file does not include this
// header), on the render thread -- or here, at VitaRtCallEnd, while the layer
// is off.  Between Begin and End nothing else may record: fill the payload,
// then End (or Cancel, which drops it).  The payload is 4-byte aligned.
typedef void (*VitaRtFn)(const void *payload);
// fn leaves GL_ARRAY_BUFFER and GL_ELEMENT_ARRAY_BUFFER unbound and generic
// attribute arrays 0..3 disabled, whatever they were.
#define VITA_RT_CALL_RESETS_ARRAYS 1u
void *VitaRtCallBegin(VitaRtFn fn, size_t bytes, unsigned flags);
void VitaRtCallEnd(void);
void VitaRtCallCancel(void);

// A draw held back to be merged with the ones after it (vita_draw3d.cpp's
// effect quads, a menu sends ~900 a frame).  Every rt_* call and
// VitaRtCallBegin() send it first, so nothing overtakes it.
extern bool g_vita_rt_pending;
void VitaFlushPendingDraws(void);
#define VITA_RT_FLUSH_PENDING()      \
    do                               \
    {                                \
        if (g_vita_rt_pending)       \
            VitaFlushPendingDraws(); \
    } while (0)

void rt_glEnable(GLenum cap);
void rt_glDisable(GLenum cap);
void rt_glTexParameteri(GLenum target, GLenum pname, GLint param);
void rt_glEnableVertexAttribArray(GLuint index);
void rt_glDisableVertexAttribArray(GLuint index);
void rt_glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized,
                              GLsizei stride, const void *pointer);
void rt_glBindTexture(GLenum target, GLuint texture);
void rt_glBindBuffer(GLenum target, GLuint buffer);
void rt_glBlendFunc(GLenum sfactor, GLenum dfactor);
void rt_glBlendEquation(GLenum mode);
void rt_glTexEnvi(GLenum target, GLenum pname, GLint param);
void rt_glBindFramebuffer(GLenum target, GLuint framebuffer);
void rt_glViewport(GLint x, GLint y, GLsizei width, GLsizei height);
void rt_glTexImage2D(GLenum target, GLint level, GLint internalformat, GLsizei width,
                     GLsizei height, GLint border, GLenum format, GLenum type,
                     const GLvoid *data);
void rt_glTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                        GLsizei width, GLsizei height, GLenum format, GLenum type,
                        const GLvoid *pixels);
GLenum rt_glGetError(void);
void rt_glGenTextures(GLsizei n, GLuint *textures);
void rt_glDeleteTextures(GLsizei n, const GLuint *textures);
void rt_glEnableClientState(GLenum array);
void rt_glDisableClientState(GLenum array);
void rt_glMatrixMode(GLenum mode);
void rt_glLoadIdentity(void);
void rt_glGenBuffers(GLsizei n, GLuint *buffers);
void rt_glDeleteBuffers(GLsizei n, const GLuint *buffers);
void rt_glDrawArrays(GLenum mode, GLint first, GLsizei count);
void rt_glDrawElements(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices);
void rt_glDepthMask(GLboolean flag);
void rt_glBufferData(GLenum target, GLsizei size, const GLvoid *data, GLenum usage);
void rt_glVertexPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *pointer);
void rt_glTexCoordPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *pointer);
void rt_glColorPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *pointer);
void rt_glUseProgram(GLuint program);
void rt_glUniform4fv(GLint location, GLsizei count, const GLfloat *value);
void rt_glUniform1i(GLint location, GLint v0);
void rt_glScissor(GLint x, GLint y, GLsizei width, GLsizei height);
void rt_glOrthof(GLfloat left, GLfloat right, GLfloat bottom, GLfloat top, GLfloat nearVal,
                 GLfloat farVal);
void rt_glFinish(void);
void rt_glClearColor(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha);
void rt_glClear(GLbitfield mask);
void rt_glFrontFace(GLenum mode);
void rt_glDepthFunc(GLenum func);
void rt_glCullFace(GLenum mode);
void rt_glColorMask(GLboolean red, GLboolean green, GLboolean blue, GLboolean alpha);
void rt_glColor4f(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha);
void rt_glClearDepth(GLdouble depth);
void rt_glAlphaFunc(GLenum func, GLfloat ref);
void rt_glActiveTexture(GLenum texture);
void rt_glGenFramebuffers(GLsizei n, GLuint *ids);
void rt_glDeleteFramebuffers(GLsizei n, const GLuint *ids);
void rt_glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget,
                               GLuint texture, GLint level);
void rt_glGenRenderbuffers(GLsizei n, GLuint *ids);
void rt_glDeleteRenderbuffers(GLsizei n, const GLuint *ids);
void rt_glBindRenderbuffer(GLenum target, GLuint renderbuffer);
void rt_glRenderbufferStorage(GLenum target, GLenum internalformat, GLsizei width,
                              GLsizei height);
void rt_glFramebufferRenderbuffer(GLenum target, GLenum attachment,
                                  GLenum renderbuffertarget, GLuint renderbuffer);
GLenum rt_glCheckFramebufferStatus(GLenum target);
GLint rt_glGetUniformLocation(GLuint program, const GLchar *name);
GLint rt_glGetAttribLocation(GLuint program, const GLchar *name);
void rt_glBindAttribLocation(GLuint program, GLuint index, const GLchar *name);
GLuint rt_glCreateShader(GLenum shaderType);
void rt_glShaderSource(GLuint handle, GLsizei count, const GLchar *const *string,
                       const GLint *length);
void rt_glCompileShader(GLuint handle);
void rt_glGetShaderiv(GLuint handle, GLenum pname, GLint *params);
void rt_glGetShaderInfoLog(GLuint handle, GLsizei maxLength, GLsizei *length,
                           GLchar *infoLog);
void rt_glDeleteShader(GLuint shad);
GLuint rt_glCreateProgram(void);
void rt_glAttachShader(GLuint prog, GLuint shad);
void rt_glLinkProgram(GLuint progr);
void rt_glGetProgramiv(GLuint program, GLenum pname, GLint *params);
size_t rt_vglMemFree(vglMemType type);
size_t rt_vglMemTotal(vglMemType type);
void *rt_vglGetTexDataPointer(GLenum target);
void rt_vglSwapBuffers(GLboolean has_commondialog);

#ifndef VITA_GLRT_IMPL
#define glEnable rt_glEnable
#define glDisable rt_glDisable
#define glTexParameteri rt_glTexParameteri
#define glEnableVertexAttribArray rt_glEnableVertexAttribArray
#define glDisableVertexAttribArray rt_glDisableVertexAttribArray
#define glVertexAttribPointer rt_glVertexAttribPointer
#define glBindTexture rt_glBindTexture
#define glBindBuffer rt_glBindBuffer
#define glBlendFunc rt_glBlendFunc
#define glBlendEquation rt_glBlendEquation
#define glTexEnvi rt_glTexEnvi
#define glBindFramebuffer rt_glBindFramebuffer
#define glViewport rt_glViewport
#define glTexImage2D rt_glTexImage2D
#define glTexSubImage2D rt_glTexSubImage2D
#define glGetError rt_glGetError
#define glGenTextures rt_glGenTextures
#define glDeleteTextures rt_glDeleteTextures
#define glEnableClientState rt_glEnableClientState
#define glDisableClientState rt_glDisableClientState
#define glMatrixMode rt_glMatrixMode
#define glLoadIdentity rt_glLoadIdentity
#define glGenBuffers rt_glGenBuffers
#define glDeleteBuffers rt_glDeleteBuffers
#define glDrawArrays rt_glDrawArrays
#define glDrawElements rt_glDrawElements
#define glDepthMask rt_glDepthMask
#define glBufferData rt_glBufferData
#define glVertexPointer rt_glVertexPointer
#define glTexCoordPointer rt_glTexCoordPointer
#define glColorPointer rt_glColorPointer
#define glUseProgram rt_glUseProgram
#define glUniform4fv rt_glUniform4fv
#define glUniform1i rt_glUniform1i
#define glScissor rt_glScissor
#define glOrthof rt_glOrthof
#define glFinish rt_glFinish
#define glClearColor rt_glClearColor
#define glClear rt_glClear
#define glFrontFace rt_glFrontFace
#define glDepthFunc rt_glDepthFunc
#define glCullFace rt_glCullFace
#define glColorMask rt_glColorMask
#define glColor4f rt_glColor4f
#define glClearDepth rt_glClearDepth
#define glAlphaFunc rt_glAlphaFunc
#define glActiveTexture rt_glActiveTexture
#define glGenFramebuffers rt_glGenFramebuffers
#define glDeleteFramebuffers rt_glDeleteFramebuffers
#define glFramebufferTexture2D rt_glFramebufferTexture2D
#define glGenRenderbuffers rt_glGenRenderbuffers
#define glDeleteRenderbuffers rt_glDeleteRenderbuffers
#define glBindRenderbuffer rt_glBindRenderbuffer
#define glRenderbufferStorage rt_glRenderbufferStorage
#define glFramebufferRenderbuffer rt_glFramebufferRenderbuffer
#define glCheckFramebufferStatus rt_glCheckFramebufferStatus
#define glGetUniformLocation rt_glGetUniformLocation
#define glGetAttribLocation rt_glGetAttribLocation
#define glBindAttribLocation rt_glBindAttribLocation
#define glCreateShader rt_glCreateShader
#define glShaderSource rt_glShaderSource
#define glCompileShader rt_glCompileShader
#define glGetShaderiv rt_glGetShaderiv
#define glGetShaderInfoLog rt_glGetShaderInfoLog
#define glDeleteShader rt_glDeleteShader
#define glCreateProgram rt_glCreateProgram
#define glAttachShader rt_glAttachShader
#define glLinkProgram rt_glLinkProgram
#define glGetProgramiv rt_glGetProgramiv
#define vglMemFree rt_vglMemFree
#define vglMemTotal rt_vglMemTotal
#define vglGetTexDataPointer rt_vglGetTexDataPointer
#define vglSwapBuffers rt_vglSwapBuffers
#endif
