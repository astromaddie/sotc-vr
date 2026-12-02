#pragma once

// The VR title's Vulkan renderer (SOTC_VK, Linux VR builds with glslang only): the native renderer's GL calls kept
// as a shadow of the GL state and replayed on Vulkan. The GL backend's recording, planning and hand-off stay as they
// are; only the layer under its GL calls changes. Every GL entry point native_renderer_gl.cpp uses that touches
// state, resources or draws goes through the wrappers below (the macros at the end), which note the call and pass it
// on to GL. Between passBegin and passEnd the draws are also recorded with the state they see, and replayed on
// Vulkan at passEnd: pipelines from the state combinations (cached), the textures through one bindless array, the
// per-draw values from the draw data buffer the GL path already writes, multiview rendering for both eyes.
//
// SOTC_VK=shadow: every stereo world pass replayed on Vulkan as well (its cost measured, the GL picture shown).
// SOTC_VK=check: the same, and every SOTC_VK_CHECK_EVERY-th stereo frame each world pass starts on Vulkan from GL's
// pictures (seeded) and the two results are compared pixel for pixel ([vk-check], dumps in SOTC_VR_DUMP_DIR).
// SOTC_VK=timing (forced runs only): the world passes' draws go to Vulkan and not to GL, the effects stay on GL: what
// the eye frame costs with the draws off Zink (the picture shown has no world in it).

#if defined(PS2X_VK)

#include <GL/glcorearb.h>
#include <cstddef>
#include <cstdint>

namespace vkgl
{
    enum class Mode
    {
        Off,
        Shadow,
        Check,
        Timing, // a cost model: the world passes' draws on Vulkan only (GL draws the effects; the picture is wrong)
        Present, // SOTC_VK=1: the session on Vulkan (XR_KHR_vulkan_enable2), every GL call of the renderer on Vulkan only
    };
    Mode mode();
    inline bool on() { return mode() != Mode::Off; }

    // The renderer's frame bounds and its multiview world passes.
    void frameBegin(uint64_t index, const char *what = "stereo");
    void frameEnd();
    void passBegin(const char *what);
    void passEnd();
    // A GL buffer written through a mapping (the draw data ring): the same bytes into its Vulkan copy.
    void bufferWrite(GLuint buffer, size_t offset, const void *data, size_t bytes);
    // A texture's level count before its levels are given (glTexImage2D level by level).
    void textureLevels(GLuint texture, uint32_t levels);
    // [vk] lines every so often.
    void report();

    // Foveation (SOTC_VR_FOVEATION, presenting only): a fragment density map on the draw-heavy multiview world passes
    // at the eye size, one layer per eye, rewritten on the CPU when the centre or shape changes. Set before each
    // stereo render; passes of other renders (the HUD, the cinema) never get it.
    struct Foveation
    {
        int level = 0;          // 0 off, 1 never below the middle's angular density, 2 down to half, 3 down to a quarter
        float tan[2][4] = {};   // per eye: the picture's tangents left, right, up, down (as it's drawn)
        float c[2][2] = {};     // per eye: the full region's centre (tangents right, up)
        float inner = 0, ramp = 1; // degrees: full within inner of the centre, then down to 1 / gmax over ramp
        float gmax = 1;
        int state = 0;          // 0 the fixed map, 1 following the gaze, 2 holding through a lost gaze, 3 easing back
        int eyes = 3;           // a test: the eyes foveated (1 left only, 2 right only): the other is the reference
        uint32_t width = 0, height = 0; // the eye pictures' size (only passes of that size take the map)
    };
    void setFoveation(const Foveation &f);
    // The device has the density map extension and its features (presenting).
    bool foveationAvailable();

    // The wrapped entry points.
    void GenTextures(GLsizei n, GLuint *t);
    void DeleteTextures(GLsizei n, const GLuint *t);
    void BindTexture(GLenum target, GLuint t);
    void ActiveTexture(GLenum unit);
    void TexImage2D(GLenum target, GLint level, GLint internal, GLsizei w, GLsizei h, GLint border, GLenum format, GLenum type, const void *data);
    void TexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, const void *data);
    void TexParameteri(GLenum target, GLenum pname, GLint value);
    void TexBuffer(GLenum target, GLenum internal, GLuint buffer);
    void TexStorage3D(GLenum target, GLsizei levels, GLenum internal, GLsizei w, GLsizei h, GLsizei d);
    void TextureView(GLuint view, GLenum target, GLuint orig, GLenum internal, GLuint minLevel, GLuint levels, GLuint minLayer, GLuint layers);
    void GenBuffers(GLsizei n, GLuint *b);
    void DeleteBuffers(GLsizei n, const GLuint *b);
    void BindBuffer(GLenum target, GLuint b);
    void BufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage);
    void BufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void *data);
    void BufferStorage(GLenum target, GLsizeiptr size, const void *data, GLbitfield flags);
    void CopyBufferSubData(GLenum readTarget, GLenum writeTarget, GLintptr readOffset, GLintptr writeOffset, GLsizeiptr size);
    void GenFramebuffers(GLsizei n, GLuint *f);
    void DeleteFramebuffers(GLsizei n, const GLuint *f);
    void BindFramebuffer(GLenum target, GLuint f);
    void FramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint t, GLint level);
    void FramebufferTextureMultiview(GLenum target, GLenum attachment, GLuint t, GLint level, GLint baseView, GLsizei views);
    GLuint CreateShader(GLenum type);
    void ShaderSource(GLuint s, GLsizei count, const GLchar *const *strings, const GLint *lengths);
    GLuint CreateProgram();
    void AttachShader(GLuint p, GLuint s);
    void BindAttribLocation(GLuint p, GLuint index, const GLchar *name);
    void LinkProgram(GLuint p);
    void UseProgram(GLuint p);
    GLint GetUniformLocation(GLuint p, const GLchar *name);
    void Uniform1i(GLint loc, GLint v);
    void Uniform1f(GLint loc, GLfloat v);
    void Uniform2f(GLint loc, GLfloat a, GLfloat b);
    void Uniform4f(GLint loc, GLfloat a, GLfloat b, GLfloat c, GLfloat d);
    void Uniform1fv(GLint loc, GLsizei n, const GLfloat *v);
    void Uniform2fv(GLint loc, GLsizei n, const GLfloat *v);
    void Uniform4fv(GLint loc, GLsizei n, const GLfloat *v);
    void BindVertexArray(GLuint a);
    void VertexAttribPointer(GLuint i, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void *offset);
    void EnableVertexAttribArray(GLuint i);
    void DisableVertexAttribArray(GLuint i);
    void VertexAttribDivisor(GLuint i, GLuint d);
    void Enable(GLenum cap);
    void Disable(GLenum cap);
    void BlendFunc(GLenum s, GLenum d);
    void BlendFuncSeparate(GLenum s, GLenum d, GLenum sa, GLenum da);
    void BlendEquation(GLenum e);
    void BlendEquationSeparate(GLenum e, GLenum ea);
    void ColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a);
    void DepthFunc(GLenum f);
    void DepthMask(GLboolean m);
    void StencilFunc(GLenum f, GLint ref, GLuint mask);
    void StencilFuncSeparate(GLenum face, GLenum f, GLint ref, GLuint mask);
    void StencilOp(GLenum sf, GLenum df, GLenum dp);
    void StencilOpSeparate(GLenum face, GLenum sf, GLenum df, GLenum dp);
    void StencilMask(GLuint m);
    void Viewport(GLint x, GLint y, GLsizei w, GLsizei h);
    void ClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a);
    void ClearDepth(GLdouble d);
    void ClearStencil(GLint s);
    void Clear(GLbitfield mask);
    void DrawArrays(GLenum mode, GLint first, GLsizei count);
    void DrawElements(GLenum mode, GLsizei count, GLenum type, const void *offset);
    void DrawArraysInstancedBaseInstance(GLenum mode, GLint first, GLsizei count, GLsizei instances, GLuint base);
    void DrawElementsInstancedBaseInstance(GLenum mode, GLsizei count, GLenum type, const void *offset, GLsizei instances, GLuint base);
    // The GL entry points the GL path takes from glXGetProcAddress: the wrapped ones for those names.
    void *proc(const char *name, void *gl);

    // Presenting (SOTC_VK=1): native_vr makes the Vulkan instance and device through the runtime with these.
    struct XrVk
    {
        bool (*createInstance)(const void *instanceCreateInfo, void *getInstanceProcAddr, void **instance) = nullptr;
        bool (*physicalDevice)(void *instance, void **physicalDevice) = nullptr;
        bool (*createDevice)(void *physicalDevice, const void *deviceCreateInfo, void *getInstanceProcAddr, void **device) = nullptr;
    };
    bool present();
    // SOTC_VK=1 asked for, but the session runs on GL (no XR_KHR_vulkan_enable2): everything back on GL.
    void disable();
    // The device for the session (false: the game runs flat on GL, SOTC_VK off).
    bool initForXr(const XrVk &x, void **instance, void **physicalDevice, void **device, uint32_t *queueFamily);
    // A swapchain image as a GL texture name the renderer draws into (RGBA8 views of an sRGB image, rows top down).
    GLuint swapchainImage(uint64_t vkImage, uint32_t w, uint32_t h);
    void swapchainUse(GLuint name, bool acquired); // after xrWaitSwapchainImage (true), before xrReleaseSwapchainImage (false)
    uint64_t lastSubmitted();            // the ring log (round 9): the newest submission's serial
    // The VR cinema's depth (cine): single texels of a depth texture's layer 0 (xy pairs, GL's rows from the bottom)
    // copied into host memory after the work recorded so far, tagged. Never waits: false when it can't (four already
    // in flight, not presenting, not a depth texture). depthGridDone gives the newest finished grid once (raw depths
    // 0..1), false while none has finished since the last call.
    bool depthGrid(GLuint depthTexture, const uint32_t *xy, uint32_t count, uint64_t tag);
    bool depthGridDone(float *out, uint32_t maxCount, uint32_t &count, uint64_t &tag);
    int submissionDone(uint64_t serial); // 1 done on the GPU, 0 not yet, -1 unknown

    GLsync FenceSync(GLenum condition, GLbitfield flags);
    GLenum ClientWaitSync(GLsync sync, GLbitfield flags, GLuint64 timeout);
    void DeleteSync(GLsync sync);
    void Flush();
    void Finish();
    GLenum GetError();
    void GenQueries(GLsizei n, GLuint *q);
    void QueryCounter(GLuint q, GLenum target);
    void GetQueryObjectuiv(GLuint q, GLenum pname, GLuint *v);
    void GetQueryObjectui64v(GLuint q, GLenum pname, GLuint64 *v);
    void *MapBufferRange(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access);
    void ReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, void *data);
    void GetTexImage(GLenum target, GLint level, GLenum format, GLenum type, void *data);
    void PixelStorei(GLenum pname, GLint v);
    GLenum CheckFramebufferStatus(GLenum target);
    void GetShaderiv(GLuint s, GLenum pname, GLint *v);
    void GetProgramiv(GLuint p, GLenum pname, GLint *v);
    void CompileShader(GLuint s);
    void GenVertexArrays(GLsizei n, GLuint *a);
    void GetIntegerv(GLenum pname, GLint *v);
}

#if !defined(VKGL_NO_MACROS)
#define glGenTextures vkgl::GenTextures
#define glDeleteTextures vkgl::DeleteTextures
#define glBindTexture vkgl::BindTexture
#define glActiveTexture vkgl::ActiveTexture
#define glTexImage2D vkgl::TexImage2D
#define glTexSubImage2D vkgl::TexSubImage2D
#define glTexParameteri vkgl::TexParameteri
#define glTexBuffer vkgl::TexBuffer
#define glGenBuffers vkgl::GenBuffers
#define glDeleteBuffers vkgl::DeleteBuffers
#define glBindBuffer vkgl::BindBuffer
#define glBufferData vkgl::BufferData
#define glBufferSubData vkgl::BufferSubData
#define glCopyBufferSubData vkgl::CopyBufferSubData
#define glGenFramebuffers vkgl::GenFramebuffers
#define glDeleteFramebuffers vkgl::DeleteFramebuffers
#define glBindFramebuffer vkgl::BindFramebuffer
#define glFramebufferTexture2D vkgl::FramebufferTexture2D
#define glCreateShader vkgl::CreateShader
#define glShaderSource vkgl::ShaderSource
#define glCreateProgram vkgl::CreateProgram
#define glAttachShader vkgl::AttachShader
#define glBindAttribLocation vkgl::BindAttribLocation
#define glLinkProgram vkgl::LinkProgram
#define glUseProgram vkgl::UseProgram
#define glGetUniformLocation vkgl::GetUniformLocation
#define glUniform1i vkgl::Uniform1i
#define glUniform1f vkgl::Uniform1f
#define glUniform2f vkgl::Uniform2f
#define glUniform4f vkgl::Uniform4f
#define glUniform1fv vkgl::Uniform1fv
#define glUniform2fv vkgl::Uniform2fv
#define glUniform4fv vkgl::Uniform4fv
#define glBindVertexArray vkgl::BindVertexArray
#define glVertexAttribPointer vkgl::VertexAttribPointer
#define glEnableVertexAttribArray vkgl::EnableVertexAttribArray
#define glDisableVertexAttribArray vkgl::DisableVertexAttribArray
#define glVertexAttribDivisor vkgl::VertexAttribDivisor
#define glEnable vkgl::Enable
#define glDisable vkgl::Disable
#define glBlendFunc vkgl::BlendFunc
#define glBlendFuncSeparate vkgl::BlendFuncSeparate
#define glBlendEquation vkgl::BlendEquation
#define glBlendEquationSeparate vkgl::BlendEquationSeparate
#define glColorMask vkgl::ColorMask
#define glDepthFunc vkgl::DepthFunc
#define glDepthMask vkgl::DepthMask
#define glStencilFunc vkgl::StencilFunc
#define glStencilFuncSeparate vkgl::StencilFuncSeparate
#define glStencilOp vkgl::StencilOp
#define glStencilOpSeparate vkgl::StencilOpSeparate
#define glStencilMask vkgl::StencilMask
#define glViewport vkgl::Viewport
#define glClearColor vkgl::ClearColor
#define glClearDepth vkgl::ClearDepth
#define glClearStencil vkgl::ClearStencil
#define glClear vkgl::Clear
#define glDrawArrays vkgl::DrawArrays
#define glDrawElements vkgl::DrawElements
#define glFenceSync vkgl::FenceSync
#define glClientWaitSync vkgl::ClientWaitSync
#define glDeleteSync vkgl::DeleteSync
#define glFlush vkgl::Flush
#define glFinish vkgl::Finish
#define glGetError vkgl::GetError
#define glGenQueries vkgl::GenQueries
#define glQueryCounter vkgl::QueryCounter
#define glGetQueryObjectuiv vkgl::GetQueryObjectuiv
#define glGetQueryObjectui64v vkgl::GetQueryObjectui64v
#define glMapBufferRange vkgl::MapBufferRange
#define glReadPixels vkgl::ReadPixels
#define glGetTexImage vkgl::GetTexImage
#define glPixelStorei vkgl::PixelStorei
#define glCheckFramebufferStatus vkgl::CheckFramebufferStatus
#define glGetShaderiv vkgl::GetShaderiv
#define glGetProgramiv vkgl::GetProgramiv
#define glCompileShader vkgl::CompileShader
#define glGenVertexArrays vkgl::GenVertexArrays
#define glGetIntegerv vkgl::GetIntegerv
#endif

#endif
