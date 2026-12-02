// 平台侧 GL 上下文接管（AGENTS 规则 5：平台宏只准出现在 src/platform/）。
// 只做三件事：取句柄、让出、收回 —— 不认识 GStreamer。
#include "platform/gst_gl_context.h"

#include "app/log.h"

#include <atomic>

#if defined(_WIN32)
// d637：windows.h 必须早于 glfw3.h —— glfw3.h 会先定义 APIENTRY，随后 minwindef.h
//   再定义就 C4005 宏重定义（0.7.0 发布构建里遗留的那条告警）。
#include <windows.h>
#endif
#include <GLFW/glfw3.h>  // 平台无关：GLFWwindow / glfwGetCurrentContext 全平台都要用
#if defined(_WIN32)
#include <GL/gl.h>
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>
#elif defined(__linux__)
// d632：glfw3native.h 里 X11 与 GLX 是两套独立开关 —— 只定义 X11 时
//   glfwGetX11Display() 有声明、glfwGetGLXContext() 没有（CI 实测编译失败）。
#ifndef GLFW_EXPOSE_NATIVE_X11
#define GLFW_EXPOSE_NATIVE_X11
#endif
#ifndef GLFW_EXPOSE_NATIVE_GLX
#define GLFW_EXPOSE_NATIVE_GLX
#endif
// d660：Wayland 后端只有 EGL 上下文，GLX 取不到；必须暴露 EGL 原生访问。
#ifndef GLFW_EXPOSE_NATIVE_EGL
#define GLFW_EXPOSE_NATIVE_EGL
#endif
#include <GLFW/glfw3native.h>
#include <GL/glx.h>
#endif

namespace fr::platform {
namespace {

// 收回时要 re-make-current 的那个 GLFW 窗口句柄：首次取句柄时记下（当时必为 current）。
GLFWwindow* g_window = nullptr;

// 跨线程让出闸门：true 期间渲染线程不取上下文（见 gst_gl_context.h 注释）。
std::atomic<bool> g_yield{false};

}  // namespace

NativeGlContext current_gl_context() {
  NativeGlContext out;
  GLFWwindow* win = glfwGetCurrentContext();
  if (!win) return out;
  g_window = win;
#if defined(_WIN32)
  HWND hwnd = glfwGetWin32Window(win);
  out.device = hwnd ? (void*)GetDC(hwnd) : nullptr;
  out.context = (void*)wglGetCurrentContext();
  out.kind = 0;
#elif defined(__linux__)
  // d660：Linux 的 GLFW 后端不一定是 X11 —— Ubuntu 桌面默认 Wayland，此时窗口用的是
  //   EGL 上下文，glfwGetGLXContext() 恒为 NULL，原实现会把「有上下文」误判成「没有」
  //   → GstGL 共享建不起来、投屏黑屏（110 实机复现：GLFW 后端=wayland + [GST] 当前线程
  //   没有 GL 上下文）。先按 EGL 取（Wayland 必然命中，X11 若走 EGL 也可），
  //   取不到再退回 GLX（X11 + GLX）。
  EGLContext egl_ctx = glfwGetEGLContext(win);
  EGLDisplay egl_dpy = glfwGetEGLDisplay();
  GLXContext glx_ctx = glfwGetGLXContext(win);
  FR_LOG_INFO("[GL] 上下文探测 win={} eglCtx={} eglDpy={} glxCtx={}",
              (void*)win, (void*)egl_ctx, (void*)egl_dpy, (void*)glx_ctx);
  if (egl_ctx != nullptr) {
    out.device = (void*)glfwGetEGLDisplay();
    out.context = (void*)egl_ctx;
    out.kind = 2;  // EGL
  } else {
    out.device = (void*)glfwGetX11Display();
    out.context = (void*)glfwGetGLXContext(win);
    out.kind = 1;  // GLX
  }
#endif
  return out;
}

void gl_release_current() {
  // 注意：不能只调 wglMakeCurrent(NULL,NULL) —— 那样 GLFW 的簿记会与真实状态错位，
  // 后续 glfwMakeContextCurrent 可能被判成「已经是当前上下文」而短路。
  glfwMakeContextCurrent(nullptr);
}

bool gl_acquire_current() {
  if (!g_window) {
    g_window = glfwGetCurrentContext();
    if (!g_window) return false;
  }
  glfwMakeContextCurrent(g_window);
  return true;
}

void gl_yield_for_gst(bool hold) { g_yield.store(hold, std::memory_order_release); }

bool gl_yield_active() { return g_yield.load(std::memory_order_acquire); }

}  // namespace fr::platform
