// OpenGL 4.1 core on Windows for ki_model3d_gl.cpp (included there only).
//
// Windows' own headers and opengl32.dll stop at OpenGL 1.1: everything later
// is asked of the driver at run time. This file declares those functions as
// pointers under their usual names, and makes the offscreen context the
// renderer draws in: a hidden 1x1 window (WGL has no windowless contexts) with
// a 4.1 core profile context, like the CGL one on macOS. The renderer draws
// only into its own framebuffer objects, so the window never shows anything.
#pragma once
#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <GL/gl.h>
#include <GL/glext.h>  // constants, types and the PFNGL...PROC pointer types; no prototypes

#include <cstdio>

// X(function name without "gl", its pointer type's middle part)
#define KI_GL_FUNCTIONS(X) \
    X(ActiveTexture, ACTIVETEXTURE) \
    X(AttachShader, ATTACHSHADER) \
    X(BindBuffer, BINDBUFFER) \
    X(BindFramebuffer, BINDFRAMEBUFFER) \
    X(BindRenderbuffer, BINDRENDERBUFFER) \
    X(BindVertexArray, BINDVERTEXARRAY) \
    X(BlitFramebuffer, BLITFRAMEBUFFER) \
    X(BufferData, BUFFERDATA) \
    X(CheckFramebufferStatus, CHECKFRAMEBUFFERSTATUS) \
    X(CompileShader, COMPILESHADER) \
    X(CreateProgram, CREATEPROGRAM) \
    X(CreateShader, CREATESHADER) \
    X(DeleteBuffers, DELETEBUFFERS) \
    X(DeleteProgram, DELETEPROGRAM) \
    X(DeleteShader, DELETESHADER) \
    X(DeleteVertexArrays, DELETEVERTEXARRAYS) \
    X(EnableVertexAttribArray, ENABLEVERTEXATTRIBARRAY) \
    X(FramebufferRenderbuffer, FRAMEBUFFERRENDERBUFFER) \
    X(GenBuffers, GENBUFFERS) \
    X(GenFramebuffers, GENFRAMEBUFFERS) \
    X(GenRenderbuffers, GENRENDERBUFFERS) \
    X(GenVertexArrays, GENVERTEXARRAYS) \
    X(GenerateMipmap, GENERATEMIPMAP) \
    X(GetProgramInfoLog, GETPROGRAMINFOLOG) \
    X(GetProgramiv, GETPROGRAMIV) \
    X(GetShaderInfoLog, GETSHADERINFOLOG) \
    X(GetShaderiv, GETSHADERIV) \
    X(GetUniformLocation, GETUNIFORMLOCATION) \
    X(LinkProgram, LINKPROGRAM) \
    X(RenderbufferStorage, RENDERBUFFERSTORAGE) \
    X(RenderbufferStorageMultisample, RENDERBUFFERSTORAGEMULTISAMPLE) \
    X(ShaderSource, SHADERSOURCE) \
    X(Uniform1f, UNIFORM1F) \
    X(Uniform1fv, UNIFORM1FV) \
    X(Uniform1i, UNIFORM1I) \
    X(Uniform2f, UNIFORM2F) \
    X(Uniform3fv, UNIFORM3FV) \
    X(Uniform4f, UNIFORM4F) \
    X(Uniform4fv, UNIFORM4FV) \
    X(UseProgram, USEPROGRAM) \
    X(VertexAttribIPointer, VERTEXATTRIBIPOINTER) \
    X(VertexAttribPointer, VERTEXATTRIBPOINTER)

#define KI_GL_DECLARE(name, type) inline PFNGL##type##PROC gl##name = nullptr;
KI_GL_FUNCTIONS(KI_GL_DECLARE)
#undef KI_GL_DECLARE

namespace ki::wgl {

struct Context {
    HWND window = nullptr;
    HDC dc = nullptr;
    HGLRC rc = nullptr;
};

// Makes a context current for a scope, then puts back the caller's (SDL's
// renderer may be using OpenGL on this thread too).
struct Current {
    HDC dc_before;
    HGLRC rc_before;
    explicit Current(const Context* c) : dc_before(wglGetCurrentDC()), rc_before(wglGetCurrentContext()) { wglMakeCurrent(c->dc, c->rc); }
    ~Current() { wglMakeCurrent(dc_before, rc_before); }
    Current(const Current&) = delete;
    Current& operator=(const Current&) = delete;
};

inline void destroy(Context* c) {
    if (!c) return;
    if (c->rc) {
        if (wglGetCurrentContext() == c->rc) wglMakeCurrent(nullptr, nullptr);
        wglDeleteContext(c->rc);  // takes its objects with it
    }
    if (c->dc) ReleaseDC(c->window, c->dc);
    if (c->window) DestroyWindow(c->window);
    delete c;
}

// A 4.1 core context with every function above loaded, or nullptr (old
// driver, remote session without OpenGL...): the caller then draws in software.
inline Context* create() {
    static const char* const kClass = "ki_model3d_gl";
    static bool registered = false;
    HINSTANCE instance = GetModuleHandleA(nullptr);
    if (!registered) {
        WNDCLASSA wc = {};
        wc.style = CS_OWNDC;
        wc.lpfnWndProc = DefWindowProcA;
        wc.hInstance = instance;
        wc.lpszClassName = kClass;
        if (!RegisterClassA(&wc)) return nullptr;
        registered = true;
    }
    auto* c = new Context;
    const HDC dc_before = wglGetCurrentDC();
    const HGLRC rc_before = wglGetCurrentContext();
    auto fail = [&](const char* why) -> Context* {
        if (why) std::fprintf(stderr, "model3d: no OpenGL 4.1 context (%s), drawing in software\n", why);
        wglMakeCurrent(dc_before, rc_before);
        destroy(c);
        return nullptr;
    };
    c->window = CreateWindowExA(0, kClass, "", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance, nullptr);
    if (!c->window) return fail("window");
    c->dc = GetDC(c->window);
    PIXELFORMATDESCRIPTOR pfd = {};
    pfd.nSize = sizeof pfd;
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 24;
    const int format = c->dc ? ChoosePixelFormat(c->dc, &pfd) : 0;
    if (!format || !SetPixelFormat(c->dc, format, &pfd)) return fail("pixel format");
    // wglCreateContextAttribsARB is itself an extension: a plain context first to ask for it.
    HGLRC plain = wglCreateContext(c->dc);
    if (!plain || !wglMakeCurrent(c->dc, plain)) {
        if (plain) wglDeleteContext(plain);
        return fail("wglCreateContext");
    }
    using CreateContextAttribs = HGLRC(WINAPI*)(HDC, HGLRC, const int*);
    auto create_attribs = reinterpret_cast<CreateContextAttribs>(reinterpret_cast<void*>(wglGetProcAddress("wglCreateContextAttribsARB")));
    if (create_attribs) {
        const int attribs[] = {0x2091 /* WGL_CONTEXT_MAJOR_VERSION_ARB */, 4, 0x2092 /* WGL_CONTEXT_MINOR_VERSION_ARB */, 1,
                               0x9126 /* WGL_CONTEXT_PROFILE_MASK_ARB */, 0x0001 /* WGL_CONTEXT_CORE_PROFILE_BIT_ARB */, 0};
        c->rc = create_attribs(c->dc, nullptr, attribs);
    }
    wglMakeCurrent(nullptr, nullptr);
    wglDeleteContext(plain);
    if (!c->rc || !wglMakeCurrent(c->dc, c->rc)) return fail("the driver offers no 4.1 core profile");
    const char* missing = nullptr;
#define KI_GL_LOAD(name, type) \
    gl##name = reinterpret_cast<PFNGL##type##PROC>(reinterpret_cast<void*>(wglGetProcAddress("gl" #name))); \
    if (!gl##name && !missing) missing = "gl" #name;
    KI_GL_FUNCTIONS(KI_GL_LOAD)
#undef KI_GL_LOAD
    if (missing) return fail(missing);
    static bool said = false;
    if (!said) {
        said = true;
        const GLubyte* version = glGetString(GL_VERSION);
        const GLubyte* renderer = glGetString(GL_RENDERER);
        std::fprintf(stderr, "model3d: OpenGL %s, %s\n", version ? reinterpret_cast<const char*>(version) : "?", renderer ? reinterpret_cast<const char*>(renderer) : "?");
    }
    wglMakeCurrent(dc_before, rc_before);
    return c;
}

}  // namespace ki::wgl

#endif  // _WIN32
