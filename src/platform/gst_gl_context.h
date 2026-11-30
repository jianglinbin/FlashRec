#pragma once
// 平台侧唯一职责：把「产品自己的 GL 上下文」以裸句柄交出去，并负责让出/收回。
// ★GStreamer 类型不出现在本文件（媒体 API 只允许在 src/player/，AGENTS 规则 1）。
// ★平台宏只出现在本文件的 .cpp（AGENTS 规则 5）。
namespace fr::platform {

// 当前线程持有的 GL 上下文（GLFW 创建）。kind: 0=WGL 1=GLX 2=EGL
struct NativeGlContext {
  void* device = nullptr;   // Win32: HDC；X11: Display*
  void* context = nullptr;  // Win32: HGLRC；X11: GLXContext
  void* extra = nullptr;    // Wayland: wl_display
  int kind = 0;
  bool valid() const { return context != nullptr; }
};

// 必须在 GL 上下文已 current 的线程调用。
NativeGlContext current_gl_context();

// 让出 / 收回产品 GL 上下文。
// ★为什么必须让出：WGL 的 wglShareLists 要求两个上下文都不在任何线程 current，
//   否则返回 ERROR_BUSY(0xaa)，GstGL 会放弃与我们的上下文共享，整条 GL 管线
//   not-linked（0 帧）。见 GSTREAMER_PLAYER_PLAN.md §5.1 第 5 条。
void gl_release_current();
bool gl_acquire_current();

// 让出窗口（跨线程闸门，d547）：把 hold 置 true 后，渲染线程会在下一帧入口主动停绘并
// 保持「上下文不 current」，直到 hold 清零；GstGL 在这段时间里做 wglShareLists 必然成功。
// 用途：直播建链/首帧上传（glupload 初始化发生在推流线程，无法预知具体时刻）。
void gl_yield_for_gst(bool hold);
bool gl_yield_active();

}  // namespace fr::platform
