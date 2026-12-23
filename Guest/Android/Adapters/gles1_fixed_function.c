// The fixed-function commands of OpenGL ES 1.1, drawn by a desktop OpenGL compatibility context.
//
// Bifrost gives an app that asks for an ES 1 context a desktop one (Gles1Contexts.cpp), because host drivers no longer
// have to offer ES 1. The commands both have under one name are exported straight from the thunk table. The ones here differ:
// ES 1 passes 16.16 fixed point and float where desktop GL has double, takes vertex arrays in types desktop GL refuses, and
// has GL_OES_draw_texture. In an ES 2 context the host ignores all of them and says so once.
//
// thunk_<name> is the host's command (shim() in Tools/Android/build-android-adapters.py).
#include "bionic.h"
#include <pthread.h>

typedef unsigned int GLenum;
typedef unsigned int GLuint;
typedef unsigned int GLbitfield;
typedef unsigned char GLboolean;
typedef int GLint;
typedef int GLsizei;
typedef short GLshort;
typedef int GLfixed;
typedef float GLfloat;
typedef double GLdouble;

#define EXPORT __attribute__((visibility("default")))

enum {
    GL_BYTE = 0x1400, GL_UNSIGNED_BYTE = 0x1401, GL_SHORT = 0x1402, GL_UNSIGNED_SHORT = 0x1403,
    GL_UNSIGNED_INT = 0x1405, GL_FLOAT = 0x1406, GL_FIXED = 0x140C,
    GL_VERTEX_ARRAY = 0x8074, GL_NORMAL_ARRAY = 0x8075, GL_COLOR_ARRAY = 0x8076, GL_TEXTURE_COORD_ARRAY = 0x8078,
    GL_ARRAY_BUFFER = 0x8892, GL_ELEMENT_ARRAY_BUFFER = 0x8893,
    GL_ARRAY_BUFFER_BINDING = 0x8894, GL_ELEMENT_ARRAY_BUFFER_BINDING = 0x8895,
    GL_TEXTURE_2D = 0x0DE1, GL_TEXTURE_BINDING_2D = 0x8069, GL_TEXTURE0 = 0x84C0, GL_ACTIVE_TEXTURE = 0x84E0,
    GL_MAX_TEXTURE_UNITS = 0x84E2, GL_TEXTURE_CROP_RECT_OES = 0x8B9D, GL_TEXTURE_MAX_ANISOTROPY = 0x84FE,
    GL_FOG_MODE = 0x0B65, GL_FOG_COLOR = 0x0B66, GL_LIGHT_MODEL_TWO_SIDE = 0x0B52, GL_LIGHT_MODEL_AMBIENT = 0x0B53,
    GL_TEXTURE_ENV_COLOR = 0x2201, GL_RGB_SCALE = 0x8573, GL_ALPHA_SCALE = 0x0D1C,
    GL_POINT_DISTANCE_ATTENUATION = 0x8129, GL_SPOT_DIRECTION = 0x1204, GL_EMISSION = 0x1600,
    GL_AMBIENT_AND_DIFFUSE = 0x1602, GL_MODELVIEW = 0x1700, GL_PROJECTION = 0x1701, GL_TEXTURE = 0x1702,
    GL_VIEWPORT = 0x0BA2, GL_LIGHTING = 0x0B50, GL_CULL_FACE = 0x0B44, GL_QUADS = 0x0007,
};
enum { MAX_UNITS = 8 };

// Desktop commands, never exported.
extern void thunk_glVertexPointer(GLint, GLenum, GLsizei, const void *);
extern void thunk_glColorPointer(GLint, GLenum, GLsizei, const void *);
extern void thunk_glTexCoordPointer(GLint, GLenum, GLsizei, const void *);
extern void thunk_glNormalPointer(GLenum, GLsizei, const void *);
extern void thunk_glEnableClientState(GLenum);
extern void thunk_glDisableClientState(GLenum);
extern void thunk_glClientActiveTexture(GLenum);
extern void thunk_glOrtho(GLdouble, GLdouble, GLdouble, GLdouble, GLdouble, GLdouble);
extern void thunk_glFrustum(GLdouble, GLdouble, GLdouble, GLdouble, GLdouble, GLdouble);
extern void thunk_glClipPlane(GLenum, const GLdouble *);
extern void thunk_glGetClipPlane(GLenum, GLdouble *);
extern void thunk_glGetBufferSubData(GLenum, intptr_t, intptr_t, void *);
extern void thunk_glPushAttrib(GLbitfield);
extern void thunk_glPopAttrib(void);
extern void thunk_glBegin(GLenum);
extern void thunk_glEnd(void);
extern void thunk_glVertex3f(GLfloat, GLfloat, GLfloat);
// Commands shared with ES 2 that need a look first.
extern void thunk_glDrawArrays(GLenum, GLint, GLsizei);
extern void thunk_glDrawElements(GLenum, GLsizei, GLenum, const void *);
extern void thunk_glTexParameteriv(GLenum, GLenum, const GLint *);
extern void thunk_glTexParameterfv(GLenum, GLenum, const GLfloat *);
// Exported by this library's thunks.
extern void glAlphaFunc(GLenum, GLfloat);
extern void glBindBuffer(GLenum, GLuint);
extern void glActiveTexture(GLenum);
extern void glClearColor(GLfloat, GLfloat, GLfloat, GLfloat);
extern void glClearDepthf(GLfloat);
extern void glColor4f(GLfloat, GLfloat, GLfloat, GLfloat);
extern void glDepthRangef(GLfloat, GLfloat);
extern void glDisable(GLenum);
extern void glEnable(GLenum);
extern void glFogf(GLenum, GLfloat);
extern void glFogfv(GLenum, const GLfloat *);
extern void glGetFloatv(GLenum, GLfloat *);
extern void glGetIntegerv(GLenum, GLint *);
extern void glGetLightfv(GLenum, GLenum, GLfloat *);
extern void glGetMaterialfv(GLenum, GLenum, GLfloat *);
extern void glGetTexEnvfv(GLenum, GLenum, GLfloat *);
extern void glGetTexEnviv(GLenum, GLenum, GLint *);
extern void glGetTexLevelParameteriv(GLenum, GLint, GLenum, GLint *);
extern void glGetTexParameterfv(GLenum, GLenum, GLfloat *);
extern void glGetTexParameteriv(GLenum, GLenum, GLint *);
extern GLboolean glIsEnabled(GLenum);
extern void glLightModelf(GLenum, GLfloat);
extern void glLightModelfv(GLenum, const GLfloat *);
extern void glLightf(GLenum, GLenum, GLfloat);
extern void glLightfv(GLenum, GLenum, const GLfloat *);
extern void glLineWidth(GLfloat);
extern void glLoadIdentity(void);
extern void glLoadMatrixf(const GLfloat *);
extern void glMaterialf(GLenum, GLenum, GLfloat);
extern void glMaterialfv(GLenum, GLenum, const GLfloat *);
extern void glMatrixMode(GLenum);
extern void glMultMatrixf(const GLfloat *);
extern void glMultiTexCoord4f(GLenum, GLfloat, GLfloat, GLfloat, GLfloat);
extern void glNormal3f(GLfloat, GLfloat, GLfloat);
extern void glPointParameterf(GLenum, GLfloat);
extern void glPointParameterfv(GLenum, const GLfloat *);
extern void glPointSize(GLfloat);
extern void glPolygonOffset(GLfloat, GLfloat);
extern void glPopMatrix(void);
extern void glPushMatrix(void);
extern void glRotatef(GLfloat, GLfloat, GLfloat, GLfloat);
extern void glSampleCoverage(GLfloat, GLboolean);
extern void glScalef(GLfloat, GLfloat, GLfloat);
extern void glTexEnvf(GLenum, GLenum, GLfloat);
extern void glTexEnvfv(GLenum, GLenum, const GLfloat *);
extern void glTexEnvi(GLenum, GLenum, GLint);
extern void glTexParameterf(GLenum, GLenum, GLfloat);
extern void glTexParameteri(GLenum, GLenum, GLint);
extern void glTranslatef(GLfloat, GLfloat, GLfloat);

static GLfloat from_fixed(GLfixed v) { return (GLfloat)v / 65536.0f; }
static GLfixed to_fixed(GLfloat v) {
    if (v >= 32768.0f) return INT32_MAX;
    if (v <= -32768.0f) return INT32_MIN;
    return (GLfixed)(v * 65536.0f);
}
static void floats(GLfloat *out, const GLfixed *in, int count) { for (int i = 0; i < count; ++i) out[i] = from_fixed(in[i]); }
static void fixeds(GLfixed *out, const GLfloat *in, int count) { for (int i = 0; i < count; ++i) out[i] = to_fixed(in[i]); }

// ── Vertex arrays ─────────────────────────────────────────────────────
// Desktop GL has no GL_FIXED arrays and no GL_BYTE positions or texture coordinates. Such an array is kept here and
// converted to float for the vertices each draw uses. The state belongs to a context; an ES 1 app keeps its context on one
// thread, so it is kept per thread.
struct array {
    GLenum type;
    GLint size;
    GLsizei stride;
    const void *pointer;
    GLuint buffer;
    int converted, enabled;
};
enum { VERTEX, NORMAL, COLOR, TEXTURE, ARRAYS = TEXTURE + MAX_UNITS };
static _Thread_local struct { struct array arrays[ARRAYS]; int converted, unit; } client;

static struct array *client_array(GLenum name) {
    switch (name) {
    case GL_VERTEX_ARRAY: return &client.arrays[VERTEX];
    case GL_NORMAL_ARRAY: return &client.arrays[NORMAL];
    case GL_COLOR_ARRAY: return &client.arrays[COLOR];
    case GL_TEXTURE_COORD_ARRAY: return client.unit < MAX_UNITS ? &client.arrays[TEXTURE + client.unit] : NULL;
    default: return NULL;
    }
}
static void host_pointer(int which, GLint size, GLenum type, GLsizei stride, const void *pointer) {
    if (which == VERTEX) thunk_glVertexPointer(size, type, stride, pointer);
    else if (which == NORMAL) thunk_glNormalPointer(type, stride, pointer);
    else if (which == COLOR) thunk_glColorPointer(size, type, stride, pointer);
    else thunk_glTexCoordPointer(size, type, stride, pointer);
}
static void set_pointer(GLenum name, GLint size, GLenum type, GLsizei stride, const void *pointer) {
    struct array *array = client_array(name);
    const int which = array ? (int)(array - client.arrays) : TEXTURE;
    const int convert = array && (type == GL_FIXED || (type == GL_BYTE && which != NORMAL && which != COLOR)) &&
                        size >= 1 && size <= 4 && stride >= 0;
    if (array) {
        client.converted += convert - array->converted;
        array->converted = convert;
    }
    if (!convert) { host_pointer(which, size, type, stride, pointer); return; }
    array->type = type; array->size = size; array->stride = stride; array->pointer = pointer;
    GLint buffer = 0;
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &buffer);
    array->buffer = (GLuint)buffer;
}
EXPORT void glVertexPointer(GLint size, GLenum type, GLsizei stride, const void *pointer) {
    set_pointer(GL_VERTEX_ARRAY, size, type, stride, pointer);
}
EXPORT void glColorPointer(GLint size, GLenum type, GLsizei stride, const void *pointer) {
    set_pointer(GL_COLOR_ARRAY, size, type, stride, pointer);
}
EXPORT void glTexCoordPointer(GLint size, GLenum type, GLsizei stride, const void *pointer) {
    set_pointer(GL_TEXTURE_COORD_ARRAY, size, type, stride, pointer);
}
EXPORT void glNormalPointer(GLenum type, GLsizei stride, const void *pointer) {
    set_pointer(GL_NORMAL_ARRAY, 3, type, stride, pointer);
}
// What android.opengl and GL10 call, with the elements left in the Java buffer.
EXPORT void glVertexPointerBounds(GLint size, GLenum type, GLsizei stride, const void *pointer, GLsizei count) {
    (void)count; glVertexPointer(size, type, stride, pointer);
}
EXPORT void glColorPointerBounds(GLint size, GLenum type, GLsizei stride, const void *pointer, GLsizei count) {
    (void)count; glColorPointer(size, type, stride, pointer);
}
EXPORT void glTexCoordPointerBounds(GLint size, GLenum type, GLsizei stride, const void *pointer, GLsizei count) {
    (void)count; glTexCoordPointer(size, type, stride, pointer);
}
EXPORT void glNormalPointerBounds(GLenum type, GLsizei stride, const void *pointer, GLsizei count) {
    (void)count; glNormalPointer(type, stride, pointer);
}
EXPORT void glClientActiveTexture(GLenum texture) {
    client.unit = (int)(texture - GL_TEXTURE0);
    thunk_glClientActiveTexture(texture);
}
EXPORT void glEnableClientState(GLenum name) {
    struct array *array = client_array(name);
    if (array) array->enabled = 1;
    thunk_glEnableClientState(name);
}
EXPORT void glDisableClientState(GLenum name) {
    struct array *array = client_array(name);
    if (array) array->enabled = 0;
    thunk_glDisableClientState(name);
}

// `length` bytes at `offset` of a buffer object, which the caller frees.
static void *read_buffer(GLenum target, intptr_t offset, size_t length) {
    void *data = calloc(1, length);
    if (data) thunk_glGetBufferSubData(target, offset, (intptr_t)length, data);
    return data;
}
// Elements first..last of an array as floats, at their own index, so the draw needs no other vertex numbers.
static GLfloat *converted_elements(const struct array *array, GLint first, GLint last) {
    const size_t width = array->type == GL_FIXED ? sizeof(GLfixed) : 1, size = (size_t)array->size;
    const size_t stride = array->stride ? (size_t)array->stride : width * size;
    const size_t count = (size_t)(last - first) + 1;
    GLfloat *out = malloc(((size_t)last + 1) * size * sizeof(GLfloat));
    const unsigned char *in = (const unsigned char *)array->pointer + (size_t)first * stride;
    void *copy = NULL;
    if (out && array->buffer) {
        glBindBuffer(GL_ARRAY_BUFFER, array->buffer);
        in = copy = read_buffer(GL_ARRAY_BUFFER, (intptr_t)in, (count - 1) * stride + width * size);
    }
    if (!out || !in) { free(out); return NULL; }
    GLfloat *to = out + (size_t)first * size;
    for (size_t i = 0; i < count; ++i, in += stride)
        for (size_t c = 0; c < size; ++c) {
            GLfixed fixed;
            if (width == 1) { *to++ = (GLfloat)((const signed char *)in)[c]; continue; }
            memcpy(&fixed, in + c * width, sizeof(fixed));
            *to++ = from_fixed(fixed);
        }
    free(copy);
    return out;
}
// Point every enabled converted array at floats for elements first..last. `temporary` holds them until end_converted.
static void begin_converted(GLint first, GLint last, GLfloat *temporary[ARRAYS], GLint *bound) {
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, bound);
    for (int i = 0; i < ARRAYS; ++i) {
        const struct array *array = &client.arrays[i];
        temporary[i] = array->converted && array->enabled ? converted_elements(array, first, last) : NULL;
        if (!temporary[i]) continue;
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        if (i >= TEXTURE) thunk_glClientActiveTexture(GL_TEXTURE0 + (GLenum)(i - TEXTURE));
        host_pointer(i, array->size, GL_FLOAT, 0, temporary[i]);
    }
}
static void end_converted(GLfloat *temporary[ARRAYS], GLint bound) {
    for (int i = 0; i < ARRAYS; ++i) free(temporary[i]);
    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)bound);
    thunk_glClientActiveTexture(GL_TEXTURE0 + (GLenum)client.unit);
}
EXPORT void glDrawArrays(GLenum mode, GLint first, GLsizei count) {
    if (!client.converted || first < 0 || count <= 0) { thunk_glDrawArrays(mode, first, count); return; }
    GLfloat *temporary[ARRAYS];
    GLint bound = 0;
    begin_converted(first, first + count - 1, temporary, &bound);
    thunk_glDrawArrays(mode, first, count);
    end_converted(temporary, bound);
}
EXPORT void glDrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices) {
    const size_t width = type == GL_UNSIGNED_BYTE ? 1 : type == GL_UNSIGNED_SHORT ? 2 : type == GL_UNSIGNED_INT ? 4 : 0;
    if (!client.converted || count <= 0 || !width) { thunk_glDrawElements(mode, count, type, indices); return; }
    GLint buffer = 0;
    glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &buffer);
    void *copy = buffer ? read_buffer(GL_ELEMENT_ARRAY_BUFFER, (intptr_t)indices, (size_t)count * width) : NULL;
    const unsigned char *in = buffer ? copy : indices;
    if (!in) return;
    uint32_t low = UINT32_MAX, high = 0;
    for (GLsizei i = 0; i < count; ++i) {
        uint32_t index = 0;
        memcpy(&index, in + (size_t)i * width, width);
        if (index < low) low = index;
        if (index > high) high = index;
    }
    free(copy);
    if (high > 0xFFFFFF) return;  // no ES 1 app has so many vertices: a bad index
    GLfloat *temporary[ARRAYS];
    GLint bound = 0;
    begin_converted((GLint)low, (GLint)high, temporary, &bound);
    thunk_glDrawElements(mode, count, type, indices);
    end_converted(temporary, bound);
}

// ── Float where desktop GL has double, and fixed point ────────────────
EXPORT void glOrthof(GLfloat l, GLfloat r, GLfloat b, GLfloat t, GLfloat n, GLfloat f) { thunk_glOrtho(l, r, b, t, n, f); }
EXPORT void glFrustumf(GLfloat l, GLfloat r, GLfloat b, GLfloat t, GLfloat n, GLfloat f) { thunk_glFrustum(l, r, b, t, n, f); }
EXPORT void glClipPlanef(GLenum plane, const GLfloat *equation) {
    const GLdouble wide[4] = {equation[0], equation[1], equation[2], equation[3]};
    thunk_glClipPlane(plane, wide);
}
EXPORT void glGetClipPlanef(GLenum plane, GLfloat *equation) {
    GLdouble wide[4] = {0, 0, 0, 0};
    thunk_glGetClipPlane(plane, wide);
    for (int i = 0; i < 4; ++i) equation[i] = (GLfloat)wide[i];
}
EXPORT void glOrthox(GLfixed l, GLfixed r, GLfixed b, GLfixed t, GLfixed n, GLfixed f) {
    glOrthof(from_fixed(l), from_fixed(r), from_fixed(b), from_fixed(t), from_fixed(n), from_fixed(f));
}
EXPORT void glFrustumx(GLfixed l, GLfixed r, GLfixed b, GLfixed t, GLfixed n, GLfixed f) {
    glFrustumf(from_fixed(l), from_fixed(r), from_fixed(b), from_fixed(t), from_fixed(n), from_fixed(f));
}
EXPORT void glClipPlanex(GLenum plane, const GLfixed *equation) {
    GLfloat values[4];
    floats(values, equation, 4);
    glClipPlanef(plane, values);
}
EXPORT void glGetClipPlanex(GLenum plane, GLfixed *equation) {
    GLfloat values[4];
    glGetClipPlanef(plane, values);
    fixeds(equation, values, 4);
}
EXPORT void glAlphaFuncx(GLenum func, GLfixed ref) { glAlphaFunc(func, from_fixed(ref)); }
EXPORT void glClearColorx(GLfixed r, GLfixed g, GLfixed b, GLfixed a) {
    glClearColor(from_fixed(r), from_fixed(g), from_fixed(b), from_fixed(a));
}
EXPORT void glClearDepthx(GLfixed depth) { glClearDepthf(from_fixed(depth)); }
EXPORT void glColor4x(GLfixed r, GLfixed g, GLfixed b, GLfixed a) {
    glColor4f(from_fixed(r), from_fixed(g), from_fixed(b), from_fixed(a));
}
EXPORT void glDepthRangex(GLfixed n, GLfixed f) { glDepthRangef(from_fixed(n), from_fixed(f)); }
EXPORT void glLineWidthx(GLfixed width) { glLineWidth(from_fixed(width)); }
EXPORT void glLoadMatrixx(const GLfixed *m) { GLfloat values[16]; floats(values, m, 16); glLoadMatrixf(values); }
EXPORT void glMultMatrixx(const GLfixed *m) { GLfloat values[16]; floats(values, m, 16); glMultMatrixf(values); }
EXPORT void glMultiTexCoord4x(GLenum unit, GLfixed s, GLfixed t, GLfixed r, GLfixed q) {
    glMultiTexCoord4f(unit, from_fixed(s), from_fixed(t), from_fixed(r), from_fixed(q));
}
EXPORT void glNormal3x(GLfixed x, GLfixed y, GLfixed z) { glNormal3f(from_fixed(x), from_fixed(y), from_fixed(z)); }
EXPORT void glPointSizex(GLfixed size) { glPointSize(from_fixed(size)); }
EXPORT void glPolygonOffsetx(GLfixed factor, GLfixed units) { glPolygonOffset(from_fixed(factor), from_fixed(units)); }
EXPORT void glRotatex(GLfixed angle, GLfixed x, GLfixed y, GLfixed z) {
    glRotatef(from_fixed(angle), from_fixed(x), from_fixed(y), from_fixed(z));
}
EXPORT void glSampleCoveragex(GLfixed value, GLboolean invert) { glSampleCoverage(from_fixed(value), invert); }
EXPORT void glScalex(GLfixed x, GLfixed y, GLfixed z) { glScalef(from_fixed(x), from_fixed(y), from_fixed(z)); }
EXPORT void glTranslatex(GLfixed x, GLfixed y, GLfixed z) { glTranslatef(from_fixed(x), from_fixed(y), from_fixed(z)); }

// Parameters that are enums or booleans are passed as they are; every other one is fixed point.
static int light_count(GLenum pname) { return pname < GL_SPOT_DIRECTION ? 4 : pname == GL_SPOT_DIRECTION ? 3 : 1; }
static int material_count(GLenum pname) {
    return pname < GL_SPOT_DIRECTION || pname == GL_EMISSION || pname == GL_AMBIENT_AND_DIFFUSE ? 4 : 1;
}
static int env_scaled(GLenum pname) {
    return pname == GL_TEXTURE_ENV_COLOR || pname == GL_RGB_SCALE || pname == GL_ALPHA_SCALE;
}
EXPORT void glFogx(GLenum pname, GLfixed v) { glFogf(pname, pname == GL_FOG_MODE ? (GLfloat)v : from_fixed(v)); }
EXPORT void glFogxv(GLenum pname, const GLfixed *v) {
    if (pname != GL_FOG_COLOR) { glFogx(pname, *v); return; }
    GLfloat values[4];
    floats(values, v, 4);
    glFogfv(pname, values);
}
EXPORT void glLightModelx(GLenum pname, GLfixed v) {
    glLightModelf(pname, pname == GL_LIGHT_MODEL_TWO_SIDE ? (GLfloat)v : from_fixed(v));
}
EXPORT void glLightModelxv(GLenum pname, const GLfixed *v) {
    if (pname != GL_LIGHT_MODEL_AMBIENT) { glLightModelx(pname, *v); return; }
    GLfloat values[4];
    floats(values, v, 4);
    glLightModelfv(pname, values);
}
EXPORT void glLightx(GLenum light, GLenum pname, GLfixed v) { glLightf(light, pname, from_fixed(v)); }
EXPORT void glLightxv(GLenum light, GLenum pname, const GLfixed *v) {
    GLfloat values[4];
    floats(values, v, light_count(pname));
    glLightfv(light, pname, values);
}
EXPORT void glGetLightxv(GLenum light, GLenum pname, GLfixed *v) {
    GLfloat values[4] = {0};
    glGetLightfv(light, pname, values);
    fixeds(v, values, light_count(pname));
}
EXPORT void glMaterialx(GLenum face, GLenum pname, GLfixed v) { glMaterialf(face, pname, from_fixed(v)); }
EXPORT void glMaterialxv(GLenum face, GLenum pname, const GLfixed *v) {
    GLfloat values[4];
    floats(values, v, material_count(pname));
    glMaterialfv(face, pname, values);
}
EXPORT void glGetMaterialxv(GLenum face, GLenum pname, GLfixed *v) {
    GLfloat values[4] = {0};
    glGetMaterialfv(face, pname, values);
    fixeds(v, values, material_count(pname));
}
EXPORT void glPointParameterx(GLenum pname, GLfixed v) { glPointParameterf(pname, from_fixed(v)); }
EXPORT void glPointParameterxv(GLenum pname, const GLfixed *v) {
    GLfloat values[3];
    floats(values, v, pname == GL_POINT_DISTANCE_ATTENUATION ? 3 : 1);
    glPointParameterfv(pname, values);
}
EXPORT void glTexEnvx(GLenum target, GLenum pname, GLfixed v) {
    if (env_scaled(pname)) glTexEnvf(target, pname, from_fixed(v)); else glTexEnvi(target, pname, v);
}
EXPORT void glTexEnvxv(GLenum target, GLenum pname, const GLfixed *v) {
    if (pname != GL_TEXTURE_ENV_COLOR) { glTexEnvx(target, pname, *v); return; }
    GLfloat values[4];
    floats(values, v, 4);
    glTexEnvfv(target, pname, values);
}
EXPORT void glGetTexEnvxv(GLenum target, GLenum pname, GLfixed *v) {
    if (!env_scaled(pname)) { glGetTexEnviv(target, pname, v); return; }
    GLfloat values[4] = {0};
    glGetTexEnvfv(target, pname, values);
    fixeds(v, values, pname == GL_TEXTURE_ENV_COLOR ? 4 : 1);
}
EXPORT void glTexParameterx(GLenum target, GLenum pname, GLfixed v) {
    if (pname == GL_TEXTURE_MAX_ANISOTROPY) glTexParameterf(target, pname, from_fixed(v));
    else glTexParameteri(target, pname, v);
}
EXPORT void glGetTexParameterxv(GLenum target, GLenum pname, GLfixed *v) {
    if (pname != GL_TEXTURE_MAX_ANISOTROPY) { glGetTexParameteriv(target, pname, v); return; }
    GLfloat value = 0;
    glGetTexParameterfv(target, pname, &value);
    *v = to_fixed(value);
}
EXPORT void glGetFixedv(GLenum pname, GLfixed *v) {
    int count = 1;
    switch (pname) {
    case 0x0BA6: case 0x0BA7: case 0x0BA8: count = 16; break;             // the matrices
    case 0x0B00: case 0x0B03: case 0x0C22: case 0x0C23: case 0x0C10:      // current colour and texture coordinates, clear
    case GL_VIEWPORT: case GL_FOG_COLOR: case GL_LIGHT_MODEL_AMBIENT: count = 4; break;  // colour, colour mask, scissor
    case 0x0B02: case GL_POINT_DISTANCE_ATTENUATION: count = 3; break;    // current normal
    case 0x0B70: case 0x846D: case 0x846E: case 0x0B12: case 0x0B22: case 0x0D3A: count = 2; break;  // ranges
    }
    GLfloat values[16] = {0};
    glGetFloatv(pname, values);
    fixeds(v, values, count);
}

// ── GL_OES_draw_texture ───────────────────────────────────────────────
// Desktop GL has no crop rectangle, so it is kept here for each texture.
static pthread_mutex_t crop_lock = PTHREAD_MUTEX_INITIALIZER;
static struct crop { GLint texture; GLint rect[4]; } *crops;
static size_t crop_count, crop_capacity;
static void set_crop(const GLint rect[4]) {
    GLint texture = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
    pthread_mutex_lock(&crop_lock);
    size_t i = 0;
    while (i < crop_count && crops[i].texture != texture) ++i;
    if (i == crop_capacity) {
        const size_t capacity = crop_capacity ? crop_capacity * 2 : 64;
        struct crop *grown = realloc(crops, capacity * sizeof(*crops));
        if (!grown) { pthread_mutex_unlock(&crop_lock); return; }
        crops = grown; crop_capacity = capacity;
    }
    if (i == crop_count) ++crop_count;
    crops[i].texture = texture;
    memcpy(crops[i].rect, rect, sizeof(crops[i].rect));
    pthread_mutex_unlock(&crop_lock);
}
static void get_crop(GLint texture, GLint rect[4]) {
    memset(rect, 0, 4 * sizeof(GLint));
    pthread_mutex_lock(&crop_lock);
    for (size_t i = 0; i < crop_count; ++i)
        if (crops[i].texture == texture) { memcpy(rect, crops[i].rect, 4 * sizeof(GLint)); break; }
    pthread_mutex_unlock(&crop_lock);
}
EXPORT void glTexParameteriv(GLenum target, GLenum pname, const GLint *v) {
    if (pname == GL_TEXTURE_CROP_RECT_OES) set_crop(v); else thunk_glTexParameteriv(target, pname, v);
}
EXPORT void glTexParameterfv(GLenum target, GLenum pname, const GLfloat *v) {
    if (pname != GL_TEXTURE_CROP_RECT_OES) { thunk_glTexParameterfv(target, pname, v); return; }
    const GLint rect[4] = {(GLint)v[0], (GLint)v[1], (GLint)v[2], (GLint)v[3]};
    set_crop(rect);
}
EXPORT void glTexParameterxv(GLenum target, GLenum pname, const GLfixed *v) {
    if (pname == GL_TEXTURE_CROP_RECT_OES) set_crop(v); else glTexParameterx(target, pname, *v);
}
// A rectangle at window coordinates, with each enabled unit's cropped texture over it.
EXPORT void glDrawTexfOES(GLfloat x, GLfloat y, GLfloat z, GLfloat width, GLfloat height) {
    static const GLenum modes[3] = {GL_TEXTURE, GL_PROJECTION, GL_MODELVIEW};
    GLint view[4] = {0}, active = GL_TEXTURE0, units = 1;
    GLfloat crop[MAX_UNITS][4];
    int textured[MAX_UNITS] = {0};
    if (width <= 0 || height <= 0) return;
    glGetIntegerv(GL_VIEWPORT, view);
    if (view[2] <= 0 || view[3] <= 0) return;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    glGetIntegerv(GL_MAX_TEXTURE_UNITS, &units);
    if (units > MAX_UNITS) units = MAX_UNITS;
    thunk_glPushAttrib(0x1 | 0x1000);  // current values, matrix mode
    // Not saved with the attributes: the host answers glIsEnabled from the glEnable calls it saw.
    const GLboolean lit = glIsEnabled(GL_LIGHTING), culled = glIsEnabled(GL_CULL_FACE);
    glDisable(GL_LIGHTING);
    glDisable(GL_CULL_FACE);
    for (GLint unit = 0; unit < units; ++unit) {
        glActiveTexture(GL_TEXTURE0 + (GLenum)unit);
        if (!glIsEnabled(GL_TEXTURE_2D)) continue;
        GLint texture = 0, w = 0, h = 0, rect[4];
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, 0x1000, &w);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, 0x1001, &h);
        if (w <= 0 || h <= 0) continue;
        get_crop(texture, rect);
        crop[unit][0] = (GLfloat)rect[0] / (GLfloat)w; crop[unit][1] = (GLfloat)rect[1] / (GLfloat)h;
        crop[unit][2] = (GLfloat)(rect[0] + rect[2]) / (GLfloat)w; crop[unit][3] = (GLfloat)(rect[1] + rect[3]) / (GLfloat)h;
        textured[unit] = 1;
        glMatrixMode(GL_TEXTURE);
        glPushMatrix();
        glLoadIdentity();
    }
    for (int i = 1; i < 3; ++i) { glMatrixMode(modes[i]); glPushMatrix(); glLoadIdentity(); }
    glMatrixMode(GL_PROJECTION);
    // z 0 is the near end of the depth range and 1 the far one.
    thunk_glOrtho(view[0], view[0] + view[2], view[1], view[1] + view[3], 0, -1);
    z = z < 0 ? 0 : z > 1 ? 1 : z;
    thunk_glBegin(GL_QUADS);
    for (int corner = 0; corner < 4; ++corner) {
        const int right = corner == 1 || corner == 2, top = corner >= 2;
        for (GLint unit = 0; unit < units; ++unit)
            if (textured[unit])
                glMultiTexCoord4f(GL_TEXTURE0 + (GLenum)unit, crop[unit][right ? 2 : 0], crop[unit][top ? 3 : 1], 0, 1);
        thunk_glVertex3f(x + (right ? width : 0), y + (top ? height : 0), z);
    }
    thunk_glEnd();
    for (int i = 1; i < 3; ++i) { glMatrixMode(modes[i]); glPopMatrix(); }
    glMatrixMode(GL_TEXTURE);
    for (GLint unit = 0; unit < units; ++unit)
        if (textured[unit]) { glActiveTexture(GL_TEXTURE0 + (GLenum)unit); glPopMatrix(); }
    glActiveTexture((GLenum)active);
    if (lit) glEnable(GL_LIGHTING);
    if (culled) glEnable(GL_CULL_FACE);
    thunk_glPopAttrib();
}
EXPORT void glDrawTexsOES(GLshort x, GLshort y, GLshort z, GLshort w, GLshort h) { glDrawTexfOES(x, y, z, w, h); }
EXPORT void glDrawTexiOES(GLint x, GLint y, GLint z, GLint w, GLint h) {
    glDrawTexfOES((GLfloat)x, (GLfloat)y, (GLfloat)z, (GLfloat)w, (GLfloat)h);
}
EXPORT void glDrawTexxOES(GLfixed x, GLfixed y, GLfixed z, GLfixed w, GLfixed h) {
    glDrawTexfOES(from_fixed(x), from_fixed(y), from_fixed(z), from_fixed(w), from_fixed(h));
}
EXPORT void glDrawTexsvOES(const GLshort *v) { glDrawTexsOES(v[0], v[1], v[2], v[3], v[4]); }
EXPORT void glDrawTexivOES(const GLint *v) { glDrawTexiOES(v[0], v[1], v[2], v[3], v[4]); }
EXPORT void glDrawTexxvOES(const GLfixed *v) { glDrawTexxOES(v[0], v[1], v[2], v[3], v[4]); }
EXPORT void glDrawTexfvOES(const GLfloat *v) { glDrawTexfOES(v[0], v[1], v[2], v[3], v[4]); }

// ── GL_OES_fixed_point and GL_OES_single_precision names ──────────────
#define SAME_AS(name) EXPORT __typeof__(name) name##OES __attribute__((alias(#name)));
SAME_AS(glAlphaFuncx) SAME_AS(glClearColorx) SAME_AS(glClearDepthx) SAME_AS(glClipPlanef) SAME_AS(glClipPlanex)
SAME_AS(glColor4x) SAME_AS(glDepthRangex) SAME_AS(glFogx) SAME_AS(glFogxv) SAME_AS(glFrustumf) SAME_AS(glFrustumx)
SAME_AS(glGetClipPlanef) SAME_AS(glGetClipPlanex) SAME_AS(glGetFixedv) SAME_AS(glGetLightxv) SAME_AS(glGetMaterialxv)
SAME_AS(glGetTexEnvxv) SAME_AS(glGetTexParameterxv) SAME_AS(glLightModelx) SAME_AS(glLightModelxv) SAME_AS(glLightx)
SAME_AS(glLightxv) SAME_AS(glLineWidthx) SAME_AS(glLoadMatrixx) SAME_AS(glMaterialx) SAME_AS(glMaterialxv)
SAME_AS(glMultMatrixx) SAME_AS(glMultiTexCoord4x) SAME_AS(glNormal3x) SAME_AS(glOrthof) SAME_AS(glOrthox)
SAME_AS(glPointParameterx) SAME_AS(glPointParameterxv) SAME_AS(glPointSizex) SAME_AS(glPolygonOffsetx) SAME_AS(glRotatex)
SAME_AS(glSampleCoveragex) SAME_AS(glScalex) SAME_AS(glTexEnvx) SAME_AS(glTexEnvxv) SAME_AS(glTexParameterx)
SAME_AS(glTexParameterxv) SAME_AS(glTranslatex)
EXPORT void glClearDepthfOES(GLfloat depth) { glClearDepthf(depth); }
EXPORT void glDepthRangefOES(GLfloat n, GLfloat f) { glDepthRangef(n, f); }
