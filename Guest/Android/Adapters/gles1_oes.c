// OpenGL ES 1.x entry points that an ES 2 context does not have, for apps that link libGLESv1_CM.
//
// SDL2's GLES1 renderer is such an app: its library imports the ES 1 names even when it draws through an ES 2 context, and
// Android's linker binds every import when it loads the library, so one missing name keeps the whole game from starting.
// They are exported here, not thunked: the host driver may not offer ES 1 names to an ES 2 context.
//
// GL_OES_framebuffer_object, GL_OES_blend_subtract, GL_OES_blend_equation_separate and GL_OES_blend_func_separate are
// the ES 2 core commands under another name. The arguments are identical, and so are the token values (all 42 enums of
// these extensions were compared with the core ones in the vendored Khronos registry, ThirdParty/GLRegistry/gl.xml;
// GL_FRAMEBUFFER_INCOMPLETE_FORMATS_OES has no core name and is only ever returned). Each wrapper forwards unchanged.
//
// GL_OES_draw_texture and the fixed-function commands of ES 1.x are in gles1_fixed_function.c.
#include "bionic.h"

typedef unsigned int GLenum;
typedef unsigned int GLuint;
typedef unsigned char GLboolean;
typedef int GLint;
typedef int GLsizei;

extern GLboolean glIsRenderbuffer(GLuint);
extern void glBindRenderbuffer(GLenum, GLuint);
extern void glDeleteRenderbuffers(GLsizei, const GLuint *);
extern void glGenRenderbuffers(GLsizei, GLuint *);
extern void glRenderbufferStorage(GLenum, GLenum, GLsizei, GLsizei);
extern void glGetRenderbufferParameteriv(GLenum, GLenum, GLint *);
extern GLboolean glIsFramebuffer(GLuint);
extern void glBindFramebuffer(GLenum, GLuint);
extern void glDeleteFramebuffers(GLsizei, const GLuint *);
extern void glGenFramebuffers(GLsizei, GLuint *);
extern GLenum glCheckFramebufferStatus(GLenum);
extern void glFramebufferRenderbuffer(GLenum, GLenum, GLenum, GLuint);
extern void glFramebufferTexture2D(GLenum, GLenum, GLenum, GLuint, GLint);
extern void glGetFramebufferAttachmentParameteriv(GLenum, GLenum, GLenum, GLint *);
extern void glGenerateMipmap(GLenum);
extern void glBlendEquation(GLenum);
extern void glBlendEquationSeparate(GLenum, GLenum);
extern void glBlendFuncSeparate(GLenum, GLenum, GLenum, GLenum);

#define EXPORT __attribute__((visibility("default")))

// ── GL_OES_framebuffer_object ─────────────────────────────────────────
EXPORT GLboolean glIsRenderbufferOES(GLuint renderbuffer) { return glIsRenderbuffer(renderbuffer); }
EXPORT void glBindRenderbufferOES(GLenum target, GLuint renderbuffer) { glBindRenderbuffer(target, renderbuffer); }
EXPORT void glDeleteRenderbuffersOES(GLsizei n, const GLuint *renderbuffers) { glDeleteRenderbuffers(n, renderbuffers); }
EXPORT void glGenRenderbuffersOES(GLsizei n, GLuint *renderbuffers) { glGenRenderbuffers(n, renderbuffers); }
EXPORT void glRenderbufferStorageOES(GLenum target, GLenum internalformat, GLsizei width, GLsizei height) {
    glRenderbufferStorage(target, internalformat, width, height);
}
EXPORT void glGetRenderbufferParameterivOES(GLenum target, GLenum pname, GLint *params) {
    glGetRenderbufferParameteriv(target, pname, params);
}
EXPORT GLboolean glIsFramebufferOES(GLuint framebuffer) { return glIsFramebuffer(framebuffer); }
EXPORT void glBindFramebufferOES(GLenum target, GLuint framebuffer) { glBindFramebuffer(target, framebuffer); }
EXPORT void glDeleteFramebuffersOES(GLsizei n, const GLuint *framebuffers) { glDeleteFramebuffers(n, framebuffers); }
EXPORT void glGenFramebuffersOES(GLsizei n, GLuint *framebuffers) { glGenFramebuffers(n, framebuffers); }
EXPORT GLenum glCheckFramebufferStatusOES(GLenum target) { return glCheckFramebufferStatus(target); }
EXPORT void glFramebufferRenderbufferOES(GLenum target, GLenum attachment, GLenum renderbuffertarget, GLuint renderbuffer) {
    glFramebufferRenderbuffer(target, attachment, renderbuffertarget, renderbuffer);
}
EXPORT void glFramebufferTexture2DOES(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level) {
    glFramebufferTexture2D(target, attachment, textarget, texture, level);
}
EXPORT void glGetFramebufferAttachmentParameterivOES(GLenum target, GLenum attachment, GLenum pname, GLint *params) {
    glGetFramebufferAttachmentParameteriv(target, attachment, pname, params);
}
EXPORT void glGenerateMipmapOES(GLenum target) { glGenerateMipmap(target); }

// ── GL_OES_blend_subtract, GL_OES_blend_equation_separate, GL_OES_blend_func_separate ─
EXPORT void glBlendEquationOES(GLenum mode) { glBlendEquation(mode); }
EXPORT void glBlendEquationSeparateOES(GLenum modeRGB, GLenum modeAlpha) { glBlendEquationSeparate(modeRGB, modeAlpha); }
EXPORT void glBlendFuncSeparateOES(GLenum srcRGB, GLenum dstRGB, GLenum srcAlpha, GLenum dstAlpha) {
    glBlendFuncSeparate(srcRGB, dstRGB, srcAlpha, dstAlpha);
}
