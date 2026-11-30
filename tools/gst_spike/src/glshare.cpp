// tools/gst_spike/src/glshare.cpp
//
// M1a 硬门禁实测（GSTREAMER_PLAYER_PLAN.md §5.1 / §八 M1a）：
//   产品自绘 UI 独占一个 GLFW(HGLRC) 上下文；GStreamer 的解码帧必须能作为
//   **同一命名空间的纹理** 被该上下文直接采样。本探针只回答三个问题：
//     ① gst_gl_context_new_wrapped(HGLRC) 能否被 GstGL 接受并出帧；
//     ② 流线程（GstGL 自建共享上下文）产出的纹理，在应用线程的上下文里
//        glIsTexture / glGetTexImage 是否成立（= 真共享，不是两条独立上下文）；
//     ③ 应用侧每帧成本（只取 handle + 绑定，不做任何 CPU 回读）是否满足 ≤2ms。
//
// 判定：tex_valid_rate=1.0 且 variance>0（真像素）且 app_cost_avg_ms≤2 → M1a PASS。
// 与产品构建无关（产物在 build/gst_spike，已 gitignore）。
#include <windows.h>

#include <GL/gl.h>

#include <gst/app/gstappsink.h>
#include <gst/gl/gl.h>
#include <gst/gst.h>
#include <gst/video/video.h>

#include <GLFW/glfw3.h>
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

double now_s() {
  static LARGE_INTEGER f = [] {
    LARGE_INTEGER x;
    QueryPerformanceFrequency(&x);
    return x;
  }();
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  return (double)c.QuadPart / (double)f.QuadPart;
}

typedef void(APIENTRY* PFN_glGetTexImage)(GLenum, GLint, GLenum, GLenum, void*);

// 在给定纹理上做一次回读，返回方差（0 = 全黑/无内容）与均值。
struct TexProbe {
  bool read = false;
  double mean = 0.0;
  double variance = 0.0;
  double cost_ms = 0.0;
};

TexProbe probe_texture(PFN_glGetTexImage get_tex_image, GLuint tex, int w, int h,
                       std::vector<unsigned char>* scratch) {
  TexProbe out;
  const size_t bytes = (size_t)w * (size_t)h * 4u;
  if (scratch->size() < bytes) scratch->resize(bytes);
  const double t0 = now_s();
  glBindTexture(GL_TEXTURE_2D, tex);
  if (!glIsTexture(tex)) return out;
  get_tex_image(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, scratch->data());
  out.cost_ms = (now_s() - t0) * 1000.0;
  // 采样式统计（每 97 个像素取 1 个，避免 4K 逐像素拖慢探针）
  double sum = 0.0, sum2 = 0.0;
  size_t n = 0;
  for (size_t i = 0; i + 3 < bytes; i += 4 * 97) {
    const double v = (scratch->data()[i] + scratch->data()[i + 1] + scratch->data()[i + 2]) / 3.0;
    sum += v;
    sum2 += v * v;
    ++n;
  }
  if (n) {
    out.mean = sum / (double)n;
    out.variance = sum2 / (double)n - out.mean * out.mean;
    out.read = true;
  }
  return out;
}

void usage() {
  printf(
      "usage: glshare <file> [--dec avdec_h264|d3d11h264dec|d3d12h264dec] [--frames N]\n"
      "               [--readback-every N] [--visible]\n");
}

}  // namespace

int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);  // 探针：任何崩溃都要留住已打印的行
  std::string file;
  std::string dec = "d3d11h264dec";
  int max_frames = 120;
  int readback_every = 30;
  bool visible = false;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--dec" && i + 1 < argc) dec = argv[++i];
    else if (a == "--frames" && i + 1 < argc) max_frames = atoi(argv[++i]);
    else if (a == "--readback-every" && i + 1 < argc) readback_every = atoi(argv[++i]);
    else if (a == "--visible") visible = true;
    else if (a.rfind("--", 0) == 0) { usage(); return 1; }
    else file = a;
  }
  if (file.empty()) { usage(); return 1; }

  gst_init(&argc, &argv);

  // ---- ① 应用侧：GLFW 窗口 + GL 3.3 core 上下文（产品 window_glfw 的等价物）----
  if (!glfwInit()) { printf("[GLSHARE] fail=glfw-init\n"); return 2; }
  glfwWindowHint(GLFW_VISIBLE, visible ? GLFW_TRUE : GLFW_FALSE);
  glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
  glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
  glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
  GLFWwindow* win = glfwCreateWindow(640, 360, "glshare-probe", nullptr, nullptr);
  if (!win) { printf("[GLSHARE] fail=glfw-window\n"); glfwTerminate(); return 2; }
  glfwMakeContextCurrent(win);
  glfwSwapInterval(0);

  HWND hwnd = glfwGetWin32Window(win);
  HGLRC hglrc = wglGetCurrentContext();
  const char* glver = (const char*)glGetString(GL_VERSION);
  const char* glren = (const char*)glGetString(GL_RENDERER);
  printf("[GLSHARE] app_gl_version=\"%s\" renderer=\"%s\"\n", glver ? glver : "?",
         glren ? glren : "?");

  PFN_glGetTexImage get_tex_image =
      (PFN_glGetTexImage)wglGetProcAddress("glGetTexImage");
  if (!get_tex_image) {
    // GL1.1 函数由 opengl32.dll 导出，wglGetProcAddress 拿不到（core profile 下常见）
    HMODULE gl_dll = GetModuleHandleA("opengl32.dll");
    if (gl_dll) get_tex_image = (PFN_glGetTexImage)GetProcAddress(gl_dll, "glGetTexImage");
  }
  if (!get_tex_image) { printf("[GLSHARE] fail=no-glgetteximage\n"); return 2; }

  // ---- ② GstGL：包装应用已有的 HGLRC（关键一步）----
  GstGLDisplay* display = gst_gl_display_new();
  GstGLContext* app_gl = gst_gl_context_new_wrapped(
      display, (guintptr)hglrc, GST_GL_PLATFORM_WGL, GST_GL_API_OPENGL);
  if (!app_gl) {
    printf("[GLSHARE] fail=wrapped-context-null platform=wgl api=opengl\n");
    return 3;
  }
  GError* err = nullptr;
  // fill_info 要求上下文在本线程已激活（assertion: active_thread == g_thread_self()）
  if (!gst_gl_context_activate(app_gl, TRUE)) {
    printf("[GLSHARE] fail=wrapped-activate\n");
    return 3;
  }
  if (!gst_gl_context_fill_info(app_gl, &err)) {
    printf("[GLSHARE] fail=fill-info err=%s\n", err ? err->message : "?");
    if (err) g_error_free(err);
    return 3;
  }
  printf("[GLSHARE] wrapped_ok=1 gl_api=%s gl_platform=%s\n",
         gst_gl_api_to_string(gst_gl_context_get_gl_api(app_gl)),
         gst_gl_platform_to_string(gst_gl_context_get_gl_platform(app_gl)));
  // ★WGL 硬约束：wglShareLists 要求「两个上下文都不在任何线程上 current」，
  //   否则返回 ERROR_BUSY(0xaa)。GstGL 的 activate(FALSE) 只维护自己的簿记，
  //   不会替 GLFW 释放 WGL current —— 必须显式放手。
  gst_gl_context_activate(app_gl, FALSE);
  glfwMakeContextCurrent(nullptr);

  // ---- ③ 管线：硬解 → glupload → glcolorconvert → appsink(GLMemory) ----
  gchar* desc = g_strdup_printf(
      "filesrc location=\"%s\" ! qtdemux ! h264parse ! %s ! "
      "glupload ! glcolorconvert ! "
      "appsink name=sink sync=true max-buffers=2 drop=true enable-last-sample=false "
      "wait-on-eos=false caps=video/x-raw(memory:GLMemory),format=RGBA",
      file.c_str(), dec.c_str());
  GstElement* pipe = gst_parse_launch(desc, &err);
  g_free(desc);
  if (!pipe || err) {
    printf("[GLSHARE] fail=parse err=%s\n", err ? err->message : "?");
    if (err) g_error_free(err);
    return 4;
  }
  GstElement* app_sink = gst_bin_get_by_name(GST_BIN(pipe), "sink");
  if (!app_sink) { printf("[GLSHARE] fail=no-sink\n"); return 4; }

  // app_context 注入：告诉 glupload/glcolorconvert「用这个上下文」，而不是自建。
  GstContext* disp_ctx = gst_context_new(GST_GL_DISPLAY_CONTEXT_TYPE, TRUE);
  gst_context_set_gl_display(disp_ctx, display);
  gst_element_set_context(pipe, disp_ctx);
  gst_context_unref(disp_ctx);
  GstContext* app_ctx = gst_context_new("gst.gl.app_context", TRUE);
  gst_structure_set(gst_context_writable_structure(app_ctx), "context", GST_TYPE_GL_CONTEXT,
                    app_gl, nullptr);
  gst_element_set_context(pipe, app_ctx);
  gst_context_unref(app_ctx);

  const double t_play = now_s();
  gst_element_set_state(pipe, GST_STATE_PLAYING);

  int frames = 0, tex_ok = 0, tex_bad = 0, probed = 0;
  double cost_sum = 0.0, cost_max = 0.0, first_frame_at = -1.0;
  double var_min = 1e9, var_max = -1.0, mean_last = 0.0;
  double readback_ms_last = 0.0;
  int width = 0, height = 0;
  std::vector<unsigned char> scratch;
  GstBus* bus = gst_element_get_bus(pipe);
  const double deadline = t_play + 40.0;

  while (frames < max_frames && now_s() < deadline) {
    // bus 排空（错误/EOS 即止）
    while (GstMessage* m = gst_bus_pop_filtered(
               bus, (GstMessageType)(GST_MESSAGE_ERROR | GST_MESSAGE_EOS))) {
      if (GST_MESSAGE_TYPE(m) == GST_MESSAGE_ERROR) {
        GError* e = nullptr;
        gchar* dbg = nullptr;
        gst_message_parse_error(m, &e, &dbg);
        printf("[GLSHARE] bus_error=%s debug=%s\n", e ? e->message : "?", dbg ? dbg : "");
        if (e) g_error_free(e);
        g_free(dbg);
      } else {
        printf("[GLSHARE] bus_eos=1\n");
      }
      gst_message_unref(m);
    }

    GstSample* s = gst_app_sink_try_pull_sample(GST_APP_SINK(app_sink), 200 * GST_MSECOND);
    if (!s) continue;

    GstCaps* caps = gst_sample_get_caps(s);
    GstVideoInfo info;
    if (caps && gst_video_info_from_caps(&info, caps)) {
      width = GST_VIDEO_INFO_WIDTH(&info);
      height = GST_VIDEO_INFO_HEIGHT(&info);
    }
    GstBuffer* buf = gst_sample_get_buffer(s);
    GstVideoFrame frame;
    // 应用线程重新占住 GL（流线程用的是 GstGL 自建共享上下文，见上方 WGL 约束注释）
    glfwMakeContextCurrent(win);
    // GST_MAP_GL：拿到的是 **纹理 id**，不做任何上传/回读（零拷贝）
    const double c0 = now_s();
    if (gst_video_frame_map(&frame, &info, buf, (GstMapFlags)(GST_MAP_READ | GST_MAP_GL))) {
      const GLuint tex = *(const GLuint*)frame.data[0];
      glBindTexture(GL_TEXTURE_2D, tex);
      const bool ok = glIsTexture(tex) == GL_TRUE;
      const double cost_ms = (now_s() - c0) * 1000.0;
      cost_sum += cost_ms;
      if (cost_ms > cost_max) cost_max = cost_ms;
      if (ok) ++tex_ok; else ++tex_bad;

      if (readback_every > 0 && frames % readback_every == 0 && width > 0 && height > 0) {
        TexProbe p = probe_texture(get_tex_image, tex, width, height, &scratch);
        if (p.read) {
          ++probed;
          readback_ms_last = p.cost_ms;
          mean_last = p.mean;
          if (p.variance < var_min) var_min = p.variance;
          if (p.variance > var_max) var_max = p.variance;
          printf("[GLSHARE] probe frame=%d tex=%u mean=%.1f var=%.1f readback_ms=%.2f glerr=0x%x\n",
                 frames, tex, p.mean, p.variance, p.cost_ms, glGetError());
        }
        glBindTexture(GL_TEXTURE_2D, 0);
      }
      gst_video_frame_unmap(&frame);
      if (frames == 0) first_frame_at = now_s() - t_play;
      ++frames;
      glfwMakeContextCurrent(nullptr);  // 让出 HGLRC，流线程才能用共享上下文
    }
    gst_sample_unref(s);
  }

  gst_element_set_state(pipe, GST_STATE_NULL);
  gst_object_unref(bus);
  gst_object_unref(app_sink);
  gst_object_unref(pipe);

  const double app_cost_avg = frames ? cost_sum / (double)frames : -1.0;
  const double elapsed = now_s() - t_play;
  const double fps = elapsed > 0 ? (double)frames / elapsed : -1.0;
  const bool pass = (frames > 0) && (tex_bad == 0) && (probed > 0) && (var_max > 1.0) &&
                    (app_cost_avg >= 0.0) && (app_cost_avg <= 2.0);
  printf(
      "[GLSHARE] result=%s frames=%d fps=%.2f tex_ok=%d tex_bad=%d w=%d h=%d first_frame_s=%.3f "
      "app_cost_avg_ms=%.3f app_cost_max_ms=%.3f readback_ms=%.2f var_min=%.1f var_max=%.1f "
      "mean_last=%.1f dec=%s\n",
      pass ? "PASS" : "FAIL", frames, fps, tex_ok, tex_bad, width, height, first_frame_at,
      app_cost_avg, cost_max, readback_ms_last, probed ? var_min : -1.0, var_max, mean_last,
      dec.c_str());

  gst_gl_context_activate(app_gl, FALSE);
  gst_object_unref(app_gl);
  gst_object_unref(display);
  glfwDestroyWindow(win);
  glfwTerminate();
  gst_deinit();
  return pass ? 0 : 5;
}
