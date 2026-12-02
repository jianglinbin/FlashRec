// GStreamer 播放后端实现（GSTREAMER_PLAYER_PLAN.md §三/§四/§五）。
// 结构：显式管线（源→解复用→parse→解码→GL 上传→appsink）+ 取帧线程 + bus 泵。
// 为什么不用 playbin3：M0 实测 preroll 0.64–0.68s（mpv 0.055s），显式管线 45.8ms。
#include "player/gst/gst_player.h"

#include <gio/gio.h>
#include <gst/app/gstappsrc.h>
#include <gst/app/gstappsink.h>
#include <gst/gl/gl.h>
#ifdef FLASHREC_GST_HAVE_EGL
// d660：EGL（Wayland）下必须把产品自己的 EGLDisplay 交给 GstGL，
//   否则 gst_gl_display_new() 走默认平台 → fill_info 报 EGL_NOT_INITIALIZED。
#include <gst/gl/egl/gstgldisplay_egl.h>
#endif
#include <gst/gst.h>
#include <gst/pbutils/pbutils.h>
#include <gst/video/video.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "app/log.h"
#include "platform/gst_gl_context.h"
#include "app/time_util.h"

namespace fr {
namespace {


GstClockTime sec_to_ns(double s) {
  if (s < 0) return GST_CLOCK_TIME_NONE;
  return (GstClockTime)(s * (double)GST_SECOND);
}

// d567：音频链路诊断。wasapisink 的 sink pad 上按缓冲区算峰值：
//   -1 = 格式未知（无法判定），0 = 数字静音，>0 = 有波形。
// 用来区分「解码输出静音 / 音量元素为 0 / 设备侧静音」三类无声。
double audio_peak(GstBuffer* buf, const char* fmt) {
  if (!buf || !fmt || !*fmt) return -1.0;
  GstMapInfo map;
  if (!gst_buffer_map(buf, &map, GST_MAP_READ)) return -1.0;
  double peak = 0.0;
  if (std::strcmp(fmt, "F32LE") == 0) {
    const float* p = reinterpret_cast<const float*>(map.data);
    for (size_t i = 0; i < map.size / sizeof(float); ++i) {
      const double a = std::fabs((double)p[i]);
      if (a > peak) peak = a;
    }
  } else if (std::strcmp(fmt, "S16LE") == 0) {
    const int16_t* p = reinterpret_cast<const int16_t*>(map.data);
    for (size_t i = 0; i < map.size / sizeof(int16_t); ++i) {
      const double a = std::fabs((double)p[i]) / 32768.0;
      if (a > peak) peak = a;
    }
  } else if (std::strcmp(fmt, "S32LE") == 0) {
    const int32_t* p = reinterpret_cast<const int32_t*>(map.data);
    for (size_t i = 0; i < map.size / sizeof(int32_t); ++i) {
      const double a = std::fabs((double)p[i]) / 2147483648.0;
      if (a > peak) peak = a;
    }
  } else {
    gst_buffer_unmap(buf, &map);
    return -1.0;
  }
  gst_buffer_unmap(buf, &map);
  return peak;
}

// d610：音频可视化特征。1024 点 radix-2 FFT（原地、无分配），Hann 窗，16 段对数频段。
//   PCM 只在这里存在（播放侧），UI 拿不到也不该拿到样本；每 33ms 发一帧特征。
namespace {
constexpr int kVizFftN = 1024;   // 2 的幂
constexpr int kVizBands = 16;
constexpr double kVizFreqLo = 40.0;
constexpr double kVizFreqHi = 16000.0;
constexpr double kVizDbFloor = -60.0;
constexpr double kPi = 3.14159265358979323846;

void fft_radix2(float* re, float* im, int n) {
  for (int i = 1, j = 0; i < n; ++i) {
    int bit = n >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) {
      std::swap(re[i], re[j]);
      std::swap(im[i], im[j]);
    }
  }
  for (int len = 2; len <= n; len <<= 1) {
    const double ang = -2.0 * kPi / (double)len;
    const double wr = std::cos(ang), wi = std::sin(ang);
    for (int i = 0; i < n; i += len) {
      double cr = 1.0, ci = 0.0;
      for (int k = 0; k < len / 2; ++k) {
        const int a = i + k, b = i + k + len / 2;
        const double xr = re[b] * cr - im[b] * ci;
        const double xi = re[b] * ci + im[b] * cr;
        re[b] = (float)(re[a] - xr);
        im[b] = (float)(im[a] - xi);
        re[a] = (float)(re[a] + xr);
        im[a] = (float)(im[a] + xi);
        const double ncr = cr * wr - ci * wi;
        ci = cr * wi + ci * wr;
        cr = ncr;
      }
    }
  }
}

// 从 PCM 取单声道混合样本（nan 安全）。返回 false = 格式不支持。
bool pcm_to_mono(const uint8_t* data, size_t bytes, const char* fmt, int channels, float* out,
                 size_t max_out, size_t* got) {
  size_t n = 0;
  if (std::strcmp(fmt, "F32LE") == 0) {
    const size_t frames = bytes / (sizeof(float) * (size_t)channels);
    const float* p = reinterpret_cast<const float*>(data);
    for (size_t i = 0; i < frames && n < max_out; ++i) {
      float s = 0.0f;
      for (int c = 0; c < channels; ++c) s += p[i * channels + c];
      out[n++] = s / (float)channels;
    }
  } else if (std::strcmp(fmt, "S16LE") == 0) {
    const size_t frames = bytes / (sizeof(int16_t) * (size_t)channels);
    const int16_t* p = reinterpret_cast<const int16_t*>(data);
    for (size_t i = 0; i < frames && n < max_out; ++i) {
      float s = 0.0f;
      for (int c = 0; c < channels; ++c) s += (float)p[i * channels + c] / 32768.0f;
      out[n++] = s / (float)channels;
    }
  } else if (std::strcmp(fmt, "S32LE") == 0) {
    const size_t frames = bytes / (sizeof(int32_t) * (size_t)channels);
    const int32_t* p = reinterpret_cast<const int32_t*>(data);
    for (size_t i = 0; i < frames && n < max_out; ++i) {
      float s = 0.0f;
      for (int c = 0; c < channels; ++c) s += (float)p[i * channels + c] / 2147483648.0f;
      out[n++] = s / (float)channels;
    }
  } else {
    return false;
  }
  *got = n;
  return true;
}
}  // namespace

// d559：软解兜底档的解码器（hw_mode<0）。插件不在就直接没有兜底，别退回 auto 链。
const char* soft_decoder(bool hevc) {
  const char* n = hevc ? "avdec_h265" : "avdec_h264";
  return gst_element_factory_find(n) ? n : nullptr;
}

const char* factory_or(const char* const* names, size_t n) {
  for (size_t i = 0; i < n; ++i) {
    if (gst_element_factory_find(names[i]) != nullptr) return names[i];
  }
  return nullptr;
}

// 解码器档位 → 工厂名（零平台宏：只按插件是否存在选，§5.4）。
const char* pick_video_decoder(int hw_mode, bool hevc) {
  static const char* h264_auto[] = {"d3d12h264dec", "d3d11h264dec", "nvh264dec", "vaapih264dec",
                                    "v4l2h264dec", "avdec_h264"};
  static const char* h265_auto[] = {"d3d12h265dec", "d3d11h265dec", "nvh265dec", "vaapih265dec",
                                    "v4l2h265dec", "avdec_h265"};
  static const char* h264_nv[] = {"nvh264dec", "avdec_h264"};
  static const char* h265_nv[] = {"nvh265dec", "avdec_h265"};
  static const char* h264_dxva[] = {"dxva2h264dec", "avdec_h264"};
  static const char* h265_dxva[] = {"dxva2h265dec", "avdec_h265"};
  static const char* soft_h264[] = {"avdec_h264"};
  static const char* soft_h265[] = {"avdec_h265"};
  switch (hw_mode) {
    case 0: return factory_or(hevc ? soft_h265 : soft_h264, 1);
    case 2: return hevc ? factory_or(h265_nv, 2) : factory_or(h264_nv, 2);
    case 3: return hevc ? factory_or(h265_dxva, 2) : factory_or(h264_dxva, 2);
    default: return hevc ? factory_or(h265_auto, 6) : factory_or(h264_auto, 6);
  }
}

// 解复用器：按扩展名/hint 选（typefind 兜底见 build_vod）。
const char* pick_demuxer(const std::string& uri, const std::string& hint) {
  // ★d555：先剥掉 ?query / #fragment 再判后缀。CDN 直链普遍带签名参数
  //   （.../mda-xxx.mp4?cd=1&h265_s=1&...），按原始串 ends(".mp4") 永远不成立
  //   → 掉进 uridecodebin 兜底（系统内存帧 + 无硬解），取帧侧把像素指针当纹理名，
  //   真机表现整屏纯黑/纯红。手机端 DLNA 源全是 SDK 直链，必踩。
  std::string u = uri;
  const size_t cut = u.find_first_of("?#");
  if (cut != std::string::npos) u.erase(cut);
  auto ends = [&](const char* ext) {
    if (u.size() < strlen(ext)) return false;
    std::string tail = u.substr(u.size() - strlen(ext));
    for (auto& c : tail) c = (char)tolower((unsigned char)c);
    return tail == ext;
  };
  if (hint == "m3u8" || ends(".m3u8")) return "hlsdemux";
  if (ends(".mp4") || ends(".mov") || ends(".m4a") || ends(".m4v")) return "qtdemux";
  if (ends(".mkv") || ends(".webm")) return "matroskademux";
  if (ends(".ts") || ends(".m2ts")) return "tsdemux";
  if (ends(".flv")) return "flvdemux";
  if (ends(".mp3")) return "mpegaudioparse";
  if (ends(".aac") || ends(".adts")) return "aacparse";
  if (ends(".flac")) return "flacparse";
  if (ends(".wav")) return "wavparse";
  if (ends(".ogg") || ends(".opus")) return "oggdemux";
  return nullptr;
}

// ★d581：AirPlay 直播音频编码 → appsrc caps（必须带 codec_data，裸帧没有带内参数集）。
// 四套 caps 与 UxPlay renderers/audio_renderer.c 的 alac_caps / aac_lc_caps /
// aac_eld_caps / lpcm_caps 逐字节一致：
//   ct=1 PCM     44100/16/2 S16LE（未压缩，无 codec_data）
//   ct=2 ALAC    44100/16/2 spf=352，codec_data = 36 字节 ALAC magic cookie
//   ct=4 AAC-LC  44100/2   spf=1024，codec_data = 0x1210
//   ct=8 AAC-ELD 44100/2   spf=480， codec_data = 0xf8e85000（镜像会话恒此路）
// 解码头一律走 decodebin（avdec_alac / avdec_aac 由 caps 自动选中），
// 所以"支持 ALAC"只需把 appsrc 的 caps 说对，管线拓扑不用动。
GstCaps* live_audio_caps(int ct) {
  switch (ct) {
    case 1:
      return gst_caps_from_string(
          "audio/x-raw,rate=44100,channels=2,format=S16LE,layout=interleaved");
    case 2:
      return gst_caps_from_string(
          "audio/x-alac,mpegversion=4,channels=2,rate=44100,stream-format=raw,"
          "codec_data=(buffer)"
          "00000024""616c6163""00000000""00000160""0010280a""0e0200ff""00000000""00000000"
          "0000ac44");
    case 4:
      return gst_caps_from_string(
          "audio/mpeg,mpegversion=4,channels=2,rate=44100,stream-format=raw,"
          "codec_data=(buffer)1210");
    default:
      return gst_caps_from_string(
          "audio/mpeg,mpegversion=4,channels=2,rate=44100,stream-format=raw,"
          "codec_data=(buffer)f8e85000");
  }
}

const char* live_audio_codec_name(int ct) {
  switch (ct) {
    case 1: return "pcm-s16le";
    case 2: return "alac";
    case 4: return "aac-lc";
    default: return "aac-eld";
  }
}

bool live_audio_ct_valid(int ct) { return ct == 1 || ct == 2 || ct == 4 || ct == 8; }

}  // namespace

struct GstPlayer::Impl {
  // —— 生命周期 ——
  bool gst_ready = false;
  bool gl_ready = false;
  bool shutdown_flag = false;

  GstGLDisplay* display = nullptr;
  GstGLContext* app_gl = nullptr;

  // —— 管线 ——
  GstElement* pipeline = nullptr;
  GstElement* vsink = nullptr;   // appsink（GLMemory）
  GstElement* asink = nullptr;   // 音频输出
  GstElement* volume = nullptr;  // 音量/静音
  GstElement* appsrc_v = nullptr;
  GstElement* appsrc_a = nullptr;
  // ★d589：音频编码自愈请求（push_audio 置位、pump 在主线程执行重建）
  std::atomic<bool> audio_rebuild_pending{false};
  bool live = false;             // appsrc 双路（AirPlay）
  bool live_hevc = false;        // 直播视频编码（cast 侧 video_set_codec 写入）
  // ★d581：直播音频编码（AirPlay ct）。以前 appsrc_a 的 caps 写死 AAC-ELD，导致
  //   「AirPlay 协议播放」（音乐投送，ct=2 ALAC）无路可走、被上游整路丢弃 —— 完全无声。
  //   live_audio_ct  = 本次会话要的编码（cast 侧在连接建立时写入，早于首帧）；
  //   pipeline_audio_ct = 当前 appsrc 实际挂的 caps 对应的 ct（0 = 管线还没建）。
  //   两者不等时的处置见 load_uri：还没吃过音频数据就原地换 caps（decodebin 当场
  //   重新选解码器），已经吃过则重建管线（不赌 decodebin 的换轨行为）。
  std::atomic<int> live_audio_ct{8};
  std::atomic<int> pipeline_audio_ct{0};
  std::atomic<uint64_t> audio_ever_pushed{0};  // 本管线建链后是否入过音频帧（重建清零）
  std::atomic<bool> audio_ct_warned{false};    // caps 不匹配丢帧的限频告警
  // ★d581：本次会话是不是"纯音频投送"（无视频轨）。true 时整条链路不做 GL 让出：
  //   闸门是给视频首帧的 wglShareLists 准备的，音频会话等不到视频帧，
  //   只会把渲染线程锁在闸门里直到 2s 超时（UI 冻住 = 用户眼里"投屏没了反应"）。
  std::atomic<bool> live_audio_only{false};
  // d553：新建/重建的直播管线必须等下一个关键帧。AirPlay 只在会话开头（和断流恢复时）
  // 发一次 SPS/PPS+IDR；若首个管线抢在建链前吃掉了那组参数，重建后的解码器永远等不到
  // 关键帧 —— 真机表现就是「帧在进、一帧不出、无报错」。
  // d572：推流线程（检测 PTS 回退）与主线程（建链/flush）都会写，必须原子。
  std::atomic<bool> need_keyframe{true};
  int dropped_wait_idr = 0;
  // d572：常驻「最近一个关键帧」（AirPlay 一个回调内即含 SPS/PPS+IDR）。
  // 直播管线重建时（断开→再投屏、编码切换）新建的 appsrc 没有任何参数集，
  // 而 iOS 整场只在会话头发一次 SPS/PPS → 解码器永久空转：画面区全透明、声音正常。
  // preroll 只在「管线还不存在」时缓存，管线存在时新会话首帧会被旧 appsrc 吞掉，
  // 重建后补投 0 帧 —— 就是浏览器实测到的这个形态。
  std::vector<uint8_t> recent_key;
  int64_t recent_key_pts = 0;
  int64_t last_video_pts = -1;

  // d553 预滚：管线建立前收到的「IDR + 后续帧」，建链后按序补投（避免丢 SPS/PPS/IDR）。
  struct PreFrame { std::string data; int64_t pts; bool key; };
  std::vector<PreFrame> preroll;
  size_t preroll_bytes = 0;
  // d570：preroll 由推流线程写、load_uri 主线程读/清 —— 此前无锁（数据竞争，
  // 最坏投出半帧）。draining 期间 push_video 一律继续入 preroll，避免实时帧
  // 与补投交叠造成 PTS 倒序 —— 那正是「刚投屏几秒块状、随后自愈」的形态。
  std::mutex preroll_m;
  std::atomic<bool> preroll_draining{false};
  // d601：live 管线是否已真正进 PLAYING。会话首帧常常比 load_uri 的 set_state 早几毫秒
  //   到达，那时 base_time 还是旧值；若照常折算 PTS，随后 base_time 更新会让视频 PTS
  //   回跳数万秒 → h264parse/解码器停摆（真机：有声音、无画面）。未 PLAYING 期间
  //   视频帧一律进 preroll，PLAYING 后由 drain_preroll() 用正确 base_time 折算补投。
  std::atomic<bool> live_playing{false};
  std::map<std::string, int> flow_seen;  // FR_DBG_LIVE_FLOW：每级前 3 个 buffer 打到日志
  bool pipeline_paused = true;
  std::string uri;
  std::string hint;
  int hw_mode = 1;
  int volume_pct = 100;
  bool muted = false;
  double speed = 1.0;
  double pending_start = -1.0;

  // —— 取帧线程 ——
  std::thread frame_thread;
  std::atomic<bool> pull_run{false};
  std::mutex frame_m;
  std::condition_variable frame_cv;
  VideoFrame frame;
  GstSample* frame_sample = nullptr;
  bool frame_new = false;
  bool frame_in_use = false;

  // —— d588：appsrc flush 专用工作线程 ——
  //   flush_start / flush_stop 是「序列化下游事件」，push 时会取下游 sink pad 的
  //   stream-lock；视频链一旦卡在 glupload（等 GL 上下文 / 让出闸门未释放），这个事件
  //   就永久阻塞。13:16 真机 video_reset：lib 回调线程先卡住，随后等 stop_mu_ 的主线程
  //   一起死 → UI 冻结、AirPlay 无法重连（日志停在 "video_reset type=1"，再没有
  //   "数据面关闭"，只剩 0.5fps 的渲染泵）。故 flush 一律丢给独立线程，任何调用方
  //   （lib 回调线程 / 主线程）都不会被它拖住；卡住时只留一条"未完成"的现场。
  std::thread flush_th;
  std::mutex flush_m;
  std::condition_variable flush_cv;
  bool flush_quit = false;
  bool flush_want_v = false;
  bool flush_want_a = false;
  std::atomic<bool> flush_busy{false};

  static void flush_src(GstElement* src) {
    if (src == nullptr) return;
    gst_element_send_event(src, gst_event_new_flush_start());
    gst_element_send_event(src, gst_event_new_flush_stop(TRUE));
  }

  void start_flush_worker() {
    flush_th = std::thread([this] {
      for (;;) {
        bool v = false, a = false;
        {
          std::unique_lock<std::mutex> lk(flush_m);
          flush_cv.wait(lk, [this] { return flush_quit || flush_want_v || flush_want_a; });
          if (flush_quit) return;
          v = flush_want_v;
          a = flush_want_a;
          flush_want_v = flush_want_a = false;
        }
        flush_busy.store(true, std::memory_order_release);
        const auto t0 = std::chrono::steady_clock::now();
        if (v) flush_src(appsrc_v);
        if (a) flush_src(appsrc_a);
        const double ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
        FR_LOG_INFO("[GST] live flush 完成 v={} a={} 耗时 {:.1f}ms", (int)v, (int)a, ms);
        flush_busy.store(false, std::memory_order_release);
      }
    });
  }

  void stop_flush_worker() {
    if (!flush_th.joinable()) return;
    {
      std::lock_guard<std::mutex> lk(flush_m);
      flush_quit = true;
    }
    flush_cv.notify_all();
    // flush 线程若正卡在 send_event 上，join 会一起卡死 → 直接放弃（进程即将退出）。
    if (flush_busy.load(std::memory_order_acquire)) {
      FR_LOG_WARN("[GST] flush 线程仍阻塞在 send_event，放弃 join（退出优先）");
      flush_th.detach();
    } else {
      flush_th.join();
    }
  }

  // —— 事件 ——
  std::function<void(const BackendEvent&)> cb;
  bool ready_sent = false;
  // d579：预建（prearm）管线的就绪消息抑制。预建让管线在投屏前就进 PLAYING，
  // 其 ASYNC_DONE/PLAYING 状态消息不能触发 MediaReady（否则 DMR 空会话进 PLAYING）；
  // load_uri 复用时清除抑制并按需补发（见 load_uri live 分支）。
  std::atomic<bool> suppress_ready_{false};
  // d579：预建进行中标记（load_uri 与预建线程的理论竞态防护：进程启动后 <1s 内
  // 即来会话时，等待预建完成再复用，避免两线程同时动管线）。
  std::atomic<bool> prearming_{false};
  bool eos_seen = false;
  bool buffering = false;
  bool need_rebuild = false;

  // —— 观测 ——
  std::atomic<double> audio_pts{-1.0};
  std::atomic<double> video_pts{-1.0};
  std::atomic<int> dropped{0};
  // d567：音频链路诊断（只读统计，不影响数据面）
  std::atomic<uint64_t> abuf_n{0};
  std::atomic<double> apeak{0.0};
  std::string afmt;        // wasapisink 入端协商到的样本格式
  // d610：可视化特征累积（只在音频 sink pad 的回调线程里读写，无需加锁）
  //   采样率/声道数复用既有 audio_rate/audio_ch（d567 诊断字段，建链时已填）。
  float viz_acc[kVizFftN] = {};
  int viz_n = 0;
  double viz_last_emit_ms = 0.0;
  std::string sink_name;   // 实际选中的音频 sink 工厂名
  int vw = 0, vh = 0;
  int par_num = 1, par_den = 1;
  bool has_video = false;
  bool has_audio = false;
  std::string vcodec, acodec, hw_name;
  double vfps = -1.0;
  int audio_rate = -1, audio_ch = -1;

  // —— 直播时基 ——
  // ★d600（对齐 UxPlay）：不再维护「首帧归零」的私有零点 base_pts_ns。
  //   参考实现 audio_renderer.c:316-325 / video_renderer.c:628-639 一律是
  //   `pts = ntp_time - 管线 base_time`，两支共用同一折算，永不中途复位。
  //   私有零点一旦与管线 base_time 脱节（start_time=NONE 时 base_time 只剩 latency
  //   60ms，而管线时钟在开机单调域 ~9h42m），sink 会把每一帧判成「迟到 9 小时」而
  //   整场丢弃：设备输出静音、会话与渲染位照走（17:30 真机现场）。
  GstClockTime live_base_time() const {
    return pipeline ? gst_element_get_base_time(pipeline) : GST_CLOCK_TIME_NONE;
  }
  int64_t live_rel(int64_t pts_ns) const {
    const GstClockTime bt = live_base_time();
    int64_t rel = (bt == GST_CLOCK_TIME_NONE) ? pts_ns : pts_ns - (int64_t)bt;
    return rel < 0 ? 0 : rel;
  }

  // d570：appsrc 入流公共体（分配/填充 + PTS 折到管线时基）。
  // push_video / push_audio 原先各抄一份；视频侧再补 DURATION/DELTA_UNIT 与入队。
  GstBuffer* make_push_buffer(const uint8_t* data, size_t len, int64_t pts_ns) {
    GstBuffer* buf = gst_buffer_new_allocate(nullptr, len, nullptr);
    gst_buffer_fill(buf, 0, data, len);
    GST_BUFFER_PTS(buf) = (GstClockTime)live_rel(pts_ns);
    return buf;
  }

  // d570：appsrc 满队列观测。block=FALSE 时 buffer 会被静默丢弃 —— 丢的是**压缩帧**，
  // 参考链一断就花屏/黑块到下个 IDR，而此前这个数字完全不可见（push 返回值也不可靠）。
  // 判定用「当前排队字节 + 本帧 > max-bytes」预判，丢弃才计数（2s 限频告警）。
  uint64_t dropped_full = 0;
  gint64 last_full_warn_us = 0;

  void note_push(GstElement* src, GstBuffer* buf, size_t len) {
    guint64 maxb = 0;
    g_object_get(src, "max-bytes", &maxb, nullptr);
    const guint64 level = gst_app_src_get_current_level_bytes(GST_APP_SRC(src));
    const bool will_drop = maxb > 0 && level + len > maxb;
    const GstFlowReturn ret = gst_app_src_push_buffer(GST_APP_SRC(src), buf);
    if (!will_drop && ret == GST_FLOW_OK) return;
    ++dropped_full;
    const gint64 now = g_get_monotonic_time();
    if (now - last_full_warn_us >= 2 * G_USEC_PER_SEC) {
      last_full_warn_us = now;
      FR_LOG_WARN("[GST] appsrc 满/拒收（累计 {} 帧，level={}KB max={}KB ret={}）"
                  "—— 丢压缩帧会花屏/黑块直到下个 IDR",
                  dropped_full, level / 1024, maxb / 1024, (int)ret);
    }
  }

  void emit(BackendEvent::Kind k, std::string text = {}) {
    if (!cb) return;
    BackendEvent e;
    e.kind = k;
    e.text = std::move(text);
    cb(e);
  }

  // 把产品 GL 上下文交给 GstGL；必须由渲染线程调用（HGLRC 已 current）。
  bool wrap_gl() {
    platform::NativeGlContext native = platform::current_gl_context();
    if (!native.valid()) {
      FR_LOG_ERROR("[GST] 当前线程没有 GL 上下文，无法建立 GstGL 共享");
      return false;
    }
    // 平台 kind → GstGL 平台枚举（平台差异只在 platform 层，见 gst_gl_context.h）
    GstGLPlatform plat = GST_GL_PLATFORM_WGL;
    if (native.kind == 1) plat = GST_GL_PLATFORM_GLX;
    else if (native.kind == 2) plat = GST_GL_PLATFORM_EGL;

    display = nullptr;
#ifdef FLASHREC_GST_HAVE_EGL
    if (native.kind == 2 && native.device) {
      // d660：EGL 平台用产品窗口的 EGLDisplay 建 GstGL display（110 实测：
      //   gst_gl_display_new() 的默认平台拿不到 egl config id → EGL_NOT_INITIALIZED）。
      display = GST_GL_DISPLAY(
          gst_gl_display_egl_new_with_egl_display(native.device));
    }
#endif
    if (!display) display = gst_gl_display_new();
    app_gl = gst_gl_context_new_wrapped(display, (guintptr)native.context, plat,
                                        GST_GL_API_OPENGL);
    if (!app_gl) {
      FR_LOG_ERROR("[GST] gst_gl_context_new_wrapped 失败（platform={}）", (int)plat);
      gst_object_unref(display);
      display = nullptr;
      return false;
    }
    // ★顺序铁律：fill_info 前必须 activate，否则断言 active_thread == g_thread_self()
    if (!gst_gl_context_activate(app_gl, TRUE)) {
      FR_LOG_ERROR("[GST] gst_gl_context_activate 失败");
      return false;
    }
    GError* err = nullptr;
    const bool ok = gst_gl_context_fill_info(app_gl, &err);
    if (!ok) {
      FR_LOG_ERROR("[GST] gst_gl_context_fill_info: {}", err ? err->message : "?");
      if (err) g_error_free(err);
      return false;
    }
    gst_gl_context_activate(app_gl, FALSE);
    // ★wglShareLists 要求上下文不在任何线程 current：让出，GstGL 才能建共享上下文
    platform::gl_release_current();
    FR_LOG_INFO("[GST] GL 共享就绪 api={} platform={}",
                gst_gl_api_to_string(gst_gl_context_get_gl_api(app_gl)),
                gst_gl_platform_to_string(gst_gl_context_get_gl_platform(app_gl)));
    return true;
  }

  // 把 GstGL 的 display / app_context 递给**单个**元素。
  // 必须逐元素下发：gst_element_set_context() 不会向下递归，只喂 pipeline 自己的话
  // glupload/glcolorconvert 拿不到上下文 → 自己 new 一个 → wglShareLists BUSY(0xaa)
  // → not-linked、0 帧（M1a §7 铁律 2 的运行时版本）。
  void apply_gl_ctx(GstElement* e) {
    if (!e || !display || !app_gl) return;
    GstContext* dc = gst_context_new(GST_GL_DISPLAY_CONTEXT_TYPE, TRUE);
    gst_context_set_gl_display(dc, display);
    gst_element_set_context(e, dc);
    gst_context_unref(dc);

    GstContext* ac = gst_context_new("gst.gl.app_context", TRUE);
    gst_structure_set(gst_context_writable_structure(ac), "context", GST_TYPE_GL_CONTEXT, app_gl,
                      nullptr);
    gst_element_set_context(e, ac);
    gst_context_unref(ac);
  }

  void inject_gl_context(GstElement* pipe) {
    if (!display || !app_gl || !pipe) return;
    if (!GST_IS_BIN(pipe)) {
      apply_gl_ctx(pipe);
      return;
    }
    // 递归覆盖整棵管线（含解码器、gl 元素、sink）
    GstIterator* it = gst_bin_iterate_recurse(GST_BIN(pipe));
    GValue item = G_VALUE_INIT;
    while (gst_iterator_next(it, &item) == GST_ITERATOR_OK) {
      apply_gl_ctx(GST_ELEMENT(g_value_get_object(&item)));
      g_value_reset(&item);
    }
    g_value_unset(&item);
    gst_iterator_free(it);
  }

  // FR_DBG_LIVE_FLOW=1：在直播链每级打前 3 个 buffer（定位"数据停在哪一级"）。
  void watch_flow(GstPad* pad, std::string tag) {
    if (!pad) return;
    auto* ctx = new std::pair<Impl*, std::string>(this, std::move(tag));
    gst_pad_add_probe(
        pad, GST_PAD_PROBE_TYPE_BUFFER,
        [](GstPad* p, GstPadProbeInfo* info, gpointer u) -> GstPadProbeReturn {
          auto* c = static_cast<std::pair<Impl*, std::string>*>(u);
          int& n = c->first->flow_seen[c->second];
          if (++n <= 3) {
            GstBuffer* b = GST_PAD_PROBE_INFO_BUFFER(info);
            GstCaps* caps = gst_pad_get_current_caps(p);
            char* cs = caps ? gst_caps_to_string(caps) : nullptr;
            FR_LOG_INFO("[FLOW] {} #{} pts={:.3f} size={} caps={}", c->second, n,
                        GST_BUFFER_PTS_IS_VALID(b) ? (double)GST_BUFFER_PTS(b) / 1e9 : -1.0,
                        (long long)gst_buffer_get_size(b), cs ? cs : "(null)");
            if (cs) g_free(cs);
            if (caps) gst_caps_unref(caps);
          }
          return GST_PAD_PROBE_OK;
        },
        ctx, nullptr);
  }

  GstElement* make(const char* factory, const char* name = nullptr) {
    GstElement* e = gst_element_factory_make(factory, name);
    if (!e) FR_LOG_ERROR("[GST] 缺少元素 {}（打包白名单必查）", factory);
    return e;
  }

  // 出帧 appsink：三条视频链共用（缓冲/丢帧/caps 契约必须一致；d569 收敛）。
  GstElement* make_video_sink(const char* name = "vsink") {
    GstElement* sink = gst_element_factory_make("appsink", name);
    if (!sink) return nullptr;
    g_object_set(sink, "sync", TRUE, "max-buffers", 2, "drop", TRUE, "enable-last-sample", FALSE,
                 "wait-on-eos", FALSE, nullptr);
    GstCaps* caps = gst_caps_from_string("video/x-raw(memory:GLMemory),format=RGBA");
    if (caps != nullptr) {
      g_object_set(sink, "caps", caps, nullptr);
      gst_caps_unref(caps);
    }
    return sink;
  }

  // bin 的 "sink" ghost pad（视频/音频/外接轨共用）。
  bool add_sink_ghost_pad(GstElement* bin, GstElement* el) {
    GstPad* pad = gst_element_get_static_pad(el, "sink");
    if (pad == nullptr) return false;
    gst_element_add_pad(bin, gst_ghost_pad_new("sink", pad));
    gst_object_unref(pad);
    return true;
  }

  // 直播 appsrc（视频/音频两路共用；max-bytes 与 caps 由调用方给）。
  GstElement* make_live_appsrc(const char* name, GstCaps* caps, guint64 max_bytes) {
    GstElement* s = gst_element_factory_make("appsrc", name);
    if (s == nullptr) return nullptr;
    g_object_set(s, "is-live", TRUE, "format", GST_FORMAT_TIME, "stream-type",
                 GST_APP_STREAM_TYPE_STREAM, "caps", caps, "max-bytes", max_bytes, "block", FALSE,
                 "do-timestamp", FALSE, nullptr);
    return s;
  }

  // 视频出帧链：解码 → GL 上传 → 转色 → GLMemory RGBA
  GstElement* build_video_bin(const char* dec_name) {
    GstElement* bin = gst_bin_new("vbin");
    GstElement* conv = make("glcolorconvert");
    GstElement* up = make("glupload", "vup");
    GstElement* dec = make(dec_name, "vdec");
    GstElement* sink = make_video_sink();
    if (!conv || !up || !dec || !sink || !bin) return nullptr;
    gst_bin_add_many(GST_BIN(bin), dec, up, conv, sink, nullptr);
    if (!gst_element_link_many(dec, up, conv, sink, nullptr)) {
      FR_LOG_ERROR("[GST] 视频链建链失败 dec={}（解码输出与 glupload 不兼容？）", dec_name);
      return nullptr;
    }
    if (!add_sink_ghost_pad(bin, dec)) return nullptr;
    vsink = sink;
    return bin;
  }

  // 软解兜底出帧（驱动不接受 GL 共享时）：videoconvert → glupload → GLMemory。
  // ★d554：兜底链也必须出 GLMemory。原实现出的是**系统内存 RGBA**，而取帧侧一律按
  //   「data[0] = GL 纹理名」解析 → 把像素首 4 字节当成纹理 id（日志里 tex=4.28e9 的怪值），
  //   贴图自然全黑（真机 DLNA 1080p 实测）。这里补 glupload，让两条链的帧契约一致。
  GstElement* build_video_sw_bin(const char* dec_name) {
    GstElement* bin = gst_bin_new("vbin");
    GstElement* dec = make(dec_name, "vdec");
    GstElement* conv = make("videoconvert");
    GstElement* up = make("glupload", "vup");
    GstElement* sink = make_video_sink();
    if (!dec || !conv || !up || !sink || !bin) return nullptr;
    gst_bin_add_many(GST_BIN(bin), dec, conv, up, sink, nullptr);
    if (!gst_element_link_many(dec, conv, up, sink, nullptr)) return nullptr;
    if (!add_sink_ghost_pad(bin, dec)) return nullptr;
    vsink = sink;
    return bin;
  }

  // explicit_ct>0：按会话音频编码直连解码器（目前只对 ALAC 生效，见下方 d587）。
  GstElement* build_audio_bin(int explicit_ct = 0) {
    GstElement* bin = gst_bin_new("abin");
    GstElement* dec = nullptr;
    GstElement* conv = make("audioconvert");
    GstElement* res = make("audioresample");
    volume = make("volume");
    GstElement* out = nullptr;
    // d568：音频 sink 顺序 = wasapi2sink 优先。
    // 旧的 wasapisink（wasapi 插件）在「appsrc 直播 + sync=true」下只吐前 ~0.3s 就卡住，
    // 实测 loopback 抓到的有效音频仅 0.30s/10s（与源 PCM 相关 0.8、时长对不上）；
    // 换 wasapi2sink 后同一链抓回 8.05s/8s、波形相关 1.000。wasapisink 仅在缺 wasapi2 时兜底，
    // 且必须 sync=false（它的时钟在直播链里不推进，sync=true 会吞掉后续缓冲区）。
    bool legacy_wasapi = false;
    auto have = [](const char* n) {
      GstElementFactory* f = gst_element_factory_find(n);
      if (!f) return false;
      gst_object_unref(f);
      return true;
    };
    if (have("wasapi2sink")) {
      out = make("wasapi2sink", "asink");
    } else if (have("wasapisink")) {
      out = make("wasapisink", "asink");
      legacy_wasapi = true;
    } else if (have("pulsesink")) {
      out = make("pulsesink", "asink");
    } else if (have("pipewiresink")) {
      out = make("pipewiresink", "asink");
    } else {
      out = make("autoaudiosink", "asink");
    }
    // ★d589：输出端点显式化。真机排查"数据面健康但没声"时，第一件要确认的是
    //   sink 到底开在哪个端点（本机同时有 EDIFIER USB 音箱 + 两台 HDMI 显示器音频，
    //   后者接了也没喇叭）。默认仍走系统默认端点；需要时用环境变量强制指定。
    {
      const bool has_dev = g_object_class_find_property(G_OBJECT_GET_CLASS(out), "device");
      if (const char* want = std::getenv("FLASHREC_AUDIO_DEVICE"); want && *want && has_dev) {
        g_object_set(out, "device", want, nullptr);
        FR_LOG_INFO("[GST] 音频输出端点：按 FLASHREC_AUDIO_DEVICE 指定 = {}", want);
      } else if (has_dev) {
        gchar* cur = nullptr;
        g_object_get(out, "device", &cur, nullptr);
        FR_LOG_INFO("[GST] 音频输出端点：{}", (cur && *cur) ? cur : "系统默认（未指定）");
        if (cur) g_free(cur);
      }
    }
    // ★d587：ALAC 必须直连 avdec_alac，不能过 decodebin。
    //   decodebin 的第一个元素永远是 typefind：GStreamer 没有 alac 的 typefinder，
    //   于是它要么把裸 ALAC 帧误判成别的格式（实测随机数据被判成 video/x-av1 并整链报错），
    //   要么判不出来直接报 "This appears to be a text file"。
    //   AAC（ELD / LC）有 ADTS/类型探测可依靠，实测镜像音频经 decodebin 正常出声，故保持原样。
    const bool direct_alac = (explicit_ct == 2) && have("avdec_alac");
    dec = make(direct_alac ? "avdec_alac" : "decodebin", "adec");
    FR_LOG_INFO("[GST] 音频解码：{}（ct={}）",
                direct_alac ? "avdec_alac 直连" : "decodebin", explicit_ct);
    if (!dec || !conv || !res || !volume || !out || !bin) return nullptr;
    // 44.1k -> 48k 用最高品质（与 UxPlay 一致），默认 quality=4 在直播音频上会有可闻的粗糙感。
    if (g_object_class_find_property(G_OBJECT_GET_CLASS(res), "quality"))
      g_object_set(res, "quality", 10, nullptr);
    if (legacy_wasapi) g_object_set(out, "sync", FALSE, nullptr);
    {
      GstElementFactory* fac = gst_element_get_factory(out);
      sink_name = fac ? gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(fac)) : "?";
      gboolean s = TRUE;
      g_object_get(out, "sync", &s, nullptr);
      FR_LOG_INFO("[GST] 音频输出 sink={} sync={} volume={}% mute={}", sink_name, (bool)s,
                  volume_pct, muted);
    }
    g_object_set(volume, "volume", volume_pct / 100.0, "mute", muted, nullptr);
    // ★d603：压低音频 sink 的缓冲，缩短起播等待。
    //   真机现象：起播时总是先打一条 `clock problem: Configured latency is lower than
    //   detected minimum latency: configured 60ms < min 300ms` —— GStreamer 会按实测
    //   最小值**重新分配延迟**，首帧因此多等 ~240ms（UxPlay 无此等待）。
    //   wasapi2sink 默认 buffer-time=200ms / latency-time=10ms 就是那个 300ms 的来源；
    //   收到 100ms/10ms 后实测最小值落到 ~110ms 级别，起播等待随之消失。
    if (g_object_class_find_property(G_OBJECT_GET_CLASS(out), "buffer-time"))
      g_object_set(out, "buffer-time", (gint64)100000, nullptr);
    if (g_object_class_find_property(G_OBJECT_GET_CLASS(out), "latency-time"))
      g_object_set(out, "latency-time", (gint64)10000, nullptr);
    gst_bin_add_many(GST_BIN(bin), dec, conv, res, volume, out, nullptr);
    if (!gst_element_link_many(conv, res, volume, out, nullptr)) return nullptr;
    if (direct_alac) {
      // avdec_alac 的 src 是静态 pad，直接接 audioconvert（不走动态 pad 回调）。
      if (!gst_element_link(dec, conv)) return nullptr;
    } else {
      // decodebin 的 src pad 是动态的：出现后立刻接到 audioconvert
      g_signal_connect(dec, "pad-added",
                       G_CALLBACK(+[](GstElement* /*src*/, GstPad* pad, gpointer user) {
                         GstElement* c = (GstElement*)user;
                         GstPad* sinkpad = gst_element_get_static_pad(c, "sink");
                         if (!gst_pad_is_linked(sinkpad)) gst_pad_link(pad, sinkpad);
                         gst_object_unref(sinkpad);
                       }),
                       conv);
    }
    if (!add_sink_ghost_pad(bin, dec)) return nullptr;
    asink = out;
    return bin;
  }

  void attach_audio_probe() {
    if (!asink) return;
    GstPad* pad = gst_element_get_static_pad(asink, "sink");
    if (!pad) return;
    gst_pad_add_probe(
        pad, GST_PAD_PROBE_TYPE_BUFFER,
        [](GstPad* p, GstPadProbeInfo* info, gpointer user) -> GstPadProbeReturn {
          auto* self = (Impl*)user;
          GstBuffer* buf = GST_PAD_PROBE_INFO_BUFFER(info);
          if (!buf) return GST_PAD_PROBE_OK;
          if (GST_BUFFER_PTS_IS_VALID(buf)) {
            self->audio_pts.store((double)GST_BUFFER_PTS(buf) / (double)GST_SECOND);
          }
          const uint64_t n = self->abuf_n.fetch_add(1, std::memory_order_relaxed) + 1;
          if (n == 1) {
            GstCaps* caps = gst_pad_get_current_caps(p);
            if (caps) {
              GstStructure* s = gst_caps_get_structure(caps, 0);
              if (const char* f = gst_structure_get_string(s, "format")) self->afmt = f;
              gint rate = 0, ch = 0;
              gst_structure_get_int(s, "rate", &rate);
              gst_structure_get_int(s, "channels", &ch);
              self->audio_rate = rate > 0 ? rate : 44100;
              self->audio_ch = ch > 0 ? ch : 2;
              FR_LOG_INFO("[GST] 音频首包 size={} format={} rate={} ch={} sink={}",
                          (int)gst_buffer_get_size(buf), self->afmt, rate, ch, self->sink_name);
              gst_caps_unref(caps);
            }
          }
          self->feed_spectrum(buf);
          const double pk = audio_peak(buf, self->afmt.c_str());
          if (pk > self->apeak.load(std::memory_order_relaxed)) {
            self->apeak.store(pk, std::memory_order_relaxed);
          }
          if (n <= 3 || n % 100 == 0) {
            double vol = -1.0;
            gboolean mute = FALSE;
            if (self->volume) g_object_get(self->volume, "volume", &vol, "mute", &mute, nullptr);
            FR_LOG_INFO("[GST] 音频电平 #{} peak={:.3f} max={:.3f} vol={:.2f} mute={}", n, pk,
                        self->apeak.load(std::memory_order_relaxed), vol, (int)mute);
          }
          // d575：区分「没数据」和「有数据但没出音」——sink 消费正常时 appsrc 排队≈0；
          // 排队涨到 max-bytes 就是 sink 停摆。同时查一次 sink 的渲染位置（wasapi2 支持
          // 时返回实际渲染到的时间，一直不动即证实下沉没消费）。
          if (n <= 3 || n % 500 == 0) {
            guint64 queued = 0;
            if (self->appsrc_a) {
              queued = gst_app_src_get_current_level_bytes(GST_APP_SRC(self->appsrc_a));
            }
            gint64 pos = -1;
            const bool ok = self->asink && gst_element_query_position(
                                               self->asink, GST_FORMAT_TIME, &pos);
            FR_LOG_INFO("[GST] 音频下沉: buffer={} 排队={}KB 渲染位={}（query={}）", n,
                        (unsigned)(queued / 1024), ok && pos >= 0 ? pos / 1e9 : -1.0, (int)ok);
          }
          return GST_PAD_PROBE_OK;
        },
        this, nullptr);
    gst_object_unref(pad);
  }

  // d610：PCM 累积 1024 样本 → Hann 窗 → radix-2 FFT → 16 段对数频段能量，30Hz 限频发事件。
  //   只在音频 sink pad 回调线程执行（该线程是 viz_* 的唯一写者，无需加锁）。
  void feed_spectrum(GstBuffer* buf) {
    if (!buf || !cb || afmt.empty()) return;
    GstMapInfo map;
    if (!gst_buffer_map(buf, &map, GST_MAP_READ)) return;
    const int ch = audio_ch > 0 ? audio_ch : 2;
    size_t got = 0;
    pcm_to_mono(map.data, map.size, afmt.c_str(), ch, viz_acc + viz_n,
                (size_t)(kVizFftN - viz_n), &got);
    gst_buffer_unmap(buf, &map);
    viz_n += (int)got;
    if (viz_n < kVizFftN) return;

    float re[kVizFftN];
    float im[kVizFftN];
    double sum2 = 0.0;
    float peak = 0.0f;
    for (int i = 0; i < kVizFftN; ++i) {
      const double w = 0.5 - 0.5 * std::cos(2.0 * kPi * i / (kVizFftN - 1));  // Hann
      const double s = (double)viz_acc[i] * w;
      re[i] = (float)s;
      im[i] = 0.0f;
      sum2 += s * s;
      const float a = std::fabs(viz_acc[i]);
      if (a > peak) peak = a;
    }
    fft_radix2(re, im, kVizFftN);

    AudioSpectrum sp;
    sp.valid = true;
    sp.peak = peak;
    sp.rms = (float)std::sqrt(sum2 / (double)kVizFftN);
    const double bin_hz = (double)(audio_rate > 0 ? audio_rate : 44100) / (double)kVizFftN;
    const double ratio = std::pow(kVizFreqHi / kVizFreqLo, 1.0 / (double)kVizBands);
    double lo = kVizFreqLo;
    for (int b = 0; b < kVizBands; ++b) {
      const double hi = lo * ratio;
      int k0 = (int)std::floor(lo / bin_hz);
      int k1 = (int)std::ceil(hi / bin_hz);
      if (k0 < 1) k0 = 1;
      if (k1 <= k0) k1 = k0 + 1;
      if (k1 > kVizFftN / 2) k1 = kVizFftN / 2;
      double mag = 0.0;
      for (int k = k0; k < k1; ++k) mag += (double)re[k] * re[k] + (double)im[k] * im[k];
      const double amp = std::sqrt(mag) / (kVizFftN * 0.5);
      const double db = 20.0 * std::log10(amp + 1e-9);
      double v = (db - kVizDbFloor) / (-kVizDbFloor);  // -60dB..0dB → 0..1
      sp.band[b] = (float)(v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v));
      lo = hi;
    }
    viz_n = 0;

    const double now_ms = g_get_monotonic_time() / 1000.0;
    if (viz_last_emit_ms > 0.0 && now_ms - viz_last_emit_ms < 33.0) return;  // 30Hz
    viz_last_emit_ms = now_ms;
    BackendEvent e;
    e.kind = BackendEvent::Kind::Spectrum;
    e.spec = sp;
    cb(e);
  }

  void teardown_pipeline() {
    pull_run.store(false);
    if (frame_thread.joinable()) frame_thread.join();
    {
      std::lock_guard<std::mutex> lk(frame_m);
      if (frame_sample) {
        gst_sample_unref(frame_sample);
        frame_sample = nullptr;
      }
      frame_new = false;
      frame_in_use = false;
      frame = VideoFrame{};
    }
    if (pipeline) {
      gst_element_set_state(pipeline, GST_STATE_NULL);
      gst_object_unref(pipeline);
      pipeline = nullptr;
    }
    vsink = asink = volume = appsrc_v = appsrc_a = nullptr;
    // d581：管线连同 appsrc 一起销毁 —— 音频 caps 的"实际编码"归零，下一次建链重新挂。
    pipeline_audio_ct.store(0, std::memory_order_release);
    audio_ever_pushed.store(0, std::memory_order_release);
    ready_sent = false;
    eos_seen = false;
    buffering = false;
    audio_pts.store(-1.0);
    video_pts.store(-1.0);
    has_video = has_audio = false;
    vw = vh = 0;
  }

  void start_pull_thread() {
    if (!vsink) return;
    pull_run.store(true);
    GstElement* sink = vsink;
    frame_thread = std::thread([this, sink] {
      auto yield_t0 = std::chrono::steady_clock::now();
      auto none_t0 = std::chrono::steady_clock::now();
      bool stalled_logged = false;
      int frame_log_left = 3;
      while (pull_run.load(std::memory_order_acquire)) {
        GstSample* s = gst_app_sink_try_pull_sample(GST_APP_SINK(sink), 100 * GST_MSECOND);
        if (!s) {
          // d553 诊断：超过 2s 一帧未出，打一次管线真实状态（区分卡 PAUSED 与无输出）。
          if (!stalled_logged &&
              std::chrono::steady_clock::now() - none_t0 > std::chrono::milliseconds(2000)) {
            stalled_logged = true;
            GstState cs = GST_STATE_VOID_PENDING, ps = GST_STATE_VOID_PENDING;
            GstStateChangeReturn qr = gst_element_get_state(pipeline, &cs, &ps, 0);
            FR_LOG_WARN("[GST] 直播 2s 无出帧: pipeline cur={} pending={} query={}",
                        (int)cs, (int)ps, (int)qr);
          }
          // 让出闸门兜底：无帧可出时不能把渲染线程永远冻住（d547）。
          if (platform::gl_yield_active() &&
              std::chrono::steady_clock::now() - yield_t0 > std::chrono::milliseconds(1500)) {
            platform::gl_yield_for_gst(false);
          }
          continue;
        }
        none_t0 = std::chrono::steady_clock::now();
        GstCaps* caps = gst_sample_get_caps(s);
        GstVideoInfo info;
        if (!caps || !gst_video_info_from_caps(&info, caps)) {
          gst_sample_unref(s);
          continue;
        }
        GstBuffer* buf = gst_sample_get_buffer(s);
        // ★d555 帧契约硬闸门：只接受 GLMemory。系统内存帧的 data[0] 是像素指针，
        //   当纹理名用会让 nvg 采到无效对象（真机整屏纯黑/纯红，且不报任何错）。
        //   宁可丢帧并留证据，也不把坏帧塞给渲染线程。
        GstMemory* mem0 = gst_buffer_peek_memory(buf, 0);
        if (mem0 == nullptr || !gst_is_gl_memory(mem0)) {
          if (frame_log_left > 0) {
            gchar* cs = caps ? gst_caps_to_string(caps) : g_strdup("(no caps)");
            FR_LOG_ERROR("[GST] 出帧不是 GLMemory，丢弃（取帧链缺 glupload）caps={}", cs);
            g_free(cs);
            frame_log_left--;
          }
          gst_sample_unref(s);
          continue;
        }
        GstVideoFrame f;
        if (!gst_video_frame_map(&f, &info, buf, (GstMapFlags)(GST_MAP_READ | GST_MAP_GL))) {
          gst_sample_unref(s);
          continue;
        }
        const guint tex = *(const guint*)f.data[0];
        gst_video_frame_unmap(&f);
        if (frame_log_left > 0) {
          // d554 诊断：出帧到底是 GLMemory 还是系统内存（系统内存的 data[0] 是像素指针，
          // 按纹理 id 用会出现 tex=4.28e9 这种怪值 → 贴图全黑）。
          GstMemory* mem = gst_buffer_peek_memory(buf, 0);
          gchar* cs = gst_caps_to_string(caps);
          FR_LOG_INFO("[GST] 出帧契约 caps={} glmem={} tex={}", cs,
                      gst_is_gl_memory(mem) ? 1 : 0, tex);
          g_free(cs);
          frame_log_left--;
        }

        {
          std::unique_lock<std::mutex> lk(frame_m);
          // 渲染线程正在采样上一帧时等它放手（纹理来自同一 GL 池，不能让池回收）
          frame_cv.wait_for(lk, std::chrono::milliseconds(40), [this] { return !frame_in_use; });
          if (frame_sample) gst_sample_unref(frame_sample);
          frame_sample = s;  // 接管所有权（transfer full）
          frame.texture = tex;
          frame.width = GST_VIDEO_INFO_WIDTH(&info);
          frame.height = GST_VIDEO_INFO_HEIGHT(&info);
          frame.pts = GST_BUFFER_PTS_IS_VALID(buf) ? (double)GST_BUFFER_PTS(buf) / GST_SECOND
                                                   : -1.0;
          frame.seq++;
          frame_new = true;
        }
        video_pts.store(frame.pts);
        // 首帧已出：解除让出，渲染线程恢复取上下文贴图（d547）。
        if (platform::gl_yield_active()) platform::gl_yield_for_gst(false);
      }
    });
  }

  // 建 VOD 管线：源 → 解复用 → 视频/音频两支。
  bool build_vod(const std::string& u, const std::string& h) {
    teardown_pipeline();
    live = false;
    pipeline = gst_pipeline_new("vod");
    if (!pipeline) return false;

    GstElement* src = nullptr;
    if (u.rfind("file://", 0) == 0 || u.find("://") == std::string::npos) {
      std::string path = u.rfind("file://", 0) == 0 ? u.substr(7) : u;
      // file:///D:/x 去掉 scheme 后是 "/D:/x" —— Windows 盘符前那个斜杠要去掉，
      // 否则 filesrc 打不开（Linux 绝对路径本来就以 / 开头，保持原样）。
      if (path.size() > 2 && path[0] == '/' && path[2] == ':') path.erase(0, 1);
      // URI 里可能有 %20 等转义
      gchar* unescaped = g_uri_unescape_string(path.c_str(), nullptr);
      if (unescaped != nullptr) {
        path = unescaped;
        g_free(unescaped);
      }
      src = make("filesrc");
      if (src) g_object_set(src, "location", path.c_str(), nullptr);
    } else if (gst_element_factory_find("curlhttpsrc")) {
      src = make("curlhttpsrc");
      if (src) g_object_set(src, "location", u.c_str(), nullptr);
    } else if (gst_element_factory_find("souphttpsrc")) {
      src = make("souphttpsrc");
      if (src) g_object_set(src, "location", u.c_str(), nullptr);
    } else {
      src = make("uridecodebin");
      if (src) g_object_set(src, "uri", u.c_str(), nullptr);
    }
    if (!src) return false;

    const char* demux_name = pick_demuxer(u, h);
    GstElement* demux = demux_name ? make(demux_name) : nullptr;
    if (!demux) {
      // 未知容器：交给 decodebin（唯一允许的兜底，不进主路径）
      gst_object_unref(src);
      src = nullptr;
      demux = make("uridecodebin");
      if (!demux) return false;
      g_object_set(demux, "uri", u.c_str(), nullptr);
      gst_bin_add(GST_BIN(pipeline), demux);
      g_signal_connect(demux, "pad-added",
                       G_CALLBACK(+[](GstElement*, GstPad* pad, gpointer user) {
                         auto* self = (Impl*)user;
                         GstCaps* caps = gst_pad_get_current_caps(pad);
                         const GstStructure* st = caps ? gst_caps_get_structure(caps, 0) : nullptr;
                         const char* name = st ? gst_structure_get_name(st) : "";
                         if (g_str_has_prefix(name, "video/")) {
                           self->attach_external_video(pad);
                         } else if (g_str_has_prefix(name, "audio/")) {
                           self->attach_external_audio(pad);
                         }
                         if (caps) gst_caps_unref(caps);
                       }),
                       this);
      start_after_build();
      return true;
    }

    gst_bin_add_many(GST_BIN(pipeline), src, demux, nullptr);
    if (!gst_element_link(src, demux)) return false;

    // 动态 pad：demux 的 sometimes pad（qtdemux/matroskademux/tsdemux 都是）出现时，
    // 给它接一个 queue（2s 缓冲）再把解码支路挂到 queue 的 src 上。
    // 注意：**不能**在 pad 出现前 link(demux, queue) —— sometimes pad 建链必失败。
    g_signal_connect(demux, "pad-added",
                     G_CALLBACK(+[](GstElement*, GstPad* pad, gpointer user) {
                       auto* self = (Impl*)user;
                       GstElement* q = self->make("queue");
                       if (q == nullptr) return;
                       g_object_set(q, "max-size-buffers", 0, "max-size-bytes", 0,
                                    "max-size-time", (guint64)(2 * GST_SECOND), nullptr);
                       gst_bin_add(GST_BIN(self->pipeline), q);
                       GstPad* qsink = gst_element_get_static_pad(q, "sink");
                       if (qsink != nullptr) {
                         gst_pad_link(pad, qsink);
                         gst_object_unref(qsink);
                       }
                       gst_element_sync_state_with_parent(q);
                       GstPad* qsrc = gst_element_get_static_pad(q, "src");
                       if (qsrc != nullptr) {
                         self->attach_stream_pad(qsrc);
                         gst_object_unref(qsrc);
                       }
                     }),
                     this);
    start_after_build();
    return true;
  }

  // 解复用后的单支路：视频走 parse→硬解→GL；音频走 decodebin→转换→sink。
  void attach_stream_pad(GstPad* pad) {
    GstCaps* caps = gst_pad_get_current_caps(pad);
    if (!caps) caps = gst_pad_query_caps(pad, nullptr);
    const GstStructure* st = gst_caps_get_structure(caps, 0);
    const char* name = st ? gst_structure_get_name(st) : "";
    FR_LOG_INFO("[GST] 解复用出 pad caps={}", name);
    const bool video = g_str_has_prefix(name, "video/");
    const bool audio = g_str_has_prefix(name, "audio/");
    if (video && has_video) { gst_caps_unref(caps); return; }
    if (audio && has_audio) { gst_caps_unref(caps); return; }

    if (video) {
      has_video = true;
      bool hevc = false;
      if (g_str_has_prefix(name, "video/x-h265")) hevc = true;
      // ★d559：hw_mode<0 = GL 合成异常后的软解兜底档（report_gl_error 置位）。
      //   原实现只让 pick_video_decoder 落回 auto 链，等于「用同一套硬件再试一次」，
      //   兜底形同虚设。这里真正切到 build_video_sw_bin（avdec → videoconvert → glupload）。
      const bool want_sw = hw_mode < 0;
      const char* dec = want_sw ? soft_decoder(hevc) : pick_video_decoder(hw_mode, hevc);
      if (!dec) { gst_caps_unref(caps); return; }
      hw_name = dec;
      GstElement* bin = want_sw ? build_video_sw_bin(dec) : build_video_bin(dec);
      if (!bin) { gst_caps_unref(caps); return; }
      FR_LOG_INFO("[GST] 视频链={} dec={} 源caps={}", want_sw ? "软解兜底" : "GL 硬解", dec, name);
      gst_bin_add(GST_BIN(pipeline), bin);
      inject_gl_context(bin);
      GstElement* parse = make(hevc ? "h265parse" : "h264parse");
      if (parse) {
        gst_bin_add(GST_BIN(pipeline), parse);
        inject_gl_context(parse);
        if (!gst_element_link(parse, bin))
          FR_LOG_ERROR("[GST] parse→bin 建链失败（dec={} caps={}）", hw_name.c_str(), name);
        GstPad* sinkpad = gst_element_get_static_pad(parse, "sink");
        const GstPadLinkReturn lr = gst_pad_link(pad, sinkpad);
        if (lr != GST_PAD_LINK_OK) {
          GstElement* pe = gst_pad_get_parent_element(pad);
          GstPadTemplate* tpl = gst_element_class_get_pad_template(
              GST_ELEMENT_GET_CLASS(parse), "sink");
          GstCaps* tpl_caps = tpl ? gst_pad_template_get_caps(tpl) : nullptr;
          const bool inter = tpl_caps ? gst_caps_can_intersect(caps, tpl_caps) : false;
          gchar* cs = gst_caps_to_string(caps);
          GstCaps* dc = gst_pad_query_caps(sinkpad, nullptr);
          gchar* ds = dc ? gst_caps_to_string(dc) : nullptr;
          FR_LOG_ERROR("[GST] 支路建链失败 rc={} src={}:{} intersect={} down_caps={}", (int)lr,
                       pe ? GST_ELEMENT_NAME(pe) : "?", GST_PAD_NAME(pad), inter ? 1 : 0,
                       ds ? ds : "?");
          FR_LOG_ERROR("[GST] 支路建链 caps={}", cs ? cs : "?");
          g_free(cs);
        }
        gst_object_unref(sinkpad);
        // 动态加进来的元素默认停在 NULL：必须跟父级同步状态，否则永远 not-linked。
        gst_element_sync_state_with_parent(parse);
        gst_element_sync_state_with_parent(bin);
      } else {
        GstPad* sinkpad = gst_element_get_static_pad(bin, "sink");
        gst_pad_link(pad, sinkpad);
        gst_object_unref(sinkpad);
      }
      GstCaps* vc = gst_pad_get_current_caps(pad);
      if (vc) {
        const GstStructure* s = gst_caps_get_structure(vc, 0);
        vcodec = hevc ? "h265" : "h264";
        int num = 1, den = 1;
        if (gst_structure_get_fraction(s, "framerate", &num, &den) && num > 0) {
          vfps = (double)num / (double)den;
        }
        gst_caps_unref(vc);
      }
      start_pull_thread();
      attach_audio_probe();
    } else if (audio) {
      has_audio = true;
      GstElement* bin = build_audio_bin();
      if (!bin) { gst_caps_unref(caps); return; }
      gst_bin_add(GST_BIN(pipeline), bin);
      inject_gl_context(bin);
      GstPad* sinkpad = gst_element_get_static_pad(bin, "sink");
      gst_pad_link(pad, sinkpad);
      gst_object_unref(sinkpad);
      const GstStructure* s = gst_caps_get_structure(caps, 0);
      acodec = gst_structure_get_name(s);
      gst_structure_get_int(s, "rate", &audio_rate);
      gst_structure_get_int(s, "channels", &audio_ch);
      gst_element_sync_state_with_parent(bin);
      attach_audio_probe();
    }
    gst_caps_unref(caps);
  }

  // uridecodebin 兜底路径：外部 pad 已经解码成 raw，直接接 appsink / 音频 sink。
  // ★d555：这里也必须出 GLMemory（videoconvert → glupload → glcolorconvert）。
  //   原实现出系统内存 RGBA，而取帧侧一律按「data[0]=GL 纹理名」解析，
  //   于是 tex=4.28e9 这种像素指针被当纹理 id，nvg 贴图无效 → 真机整屏纯黑。
  void attach_external_video(GstPad* pad) {
    if (has_video) return;
    has_video = true;
    GstElement* conv = make("videoconvert");
    GstElement* up = make("glupload");
    GstElement* color = make("glcolorconvert");
    GstElement* sink = make_video_sink();
    if (!conv || !up || !color || !sink) return;
    gst_bin_add_many(GST_BIN(pipeline), conv, up, color, sink, nullptr);
    GstPad* sp = gst_element_get_static_pad(conv, "sink");
    gst_pad_link(pad, sp);
    gst_object_unref(sp);
    if (!gst_element_link_many(conv, up, color, sink, nullptr)) {
      FR_LOG_ERROR("[GST] 兜底视频链建链失败（videoconvert→glupload→glcolorconvert）");
      return;
    }
    inject_gl_context(up);
    inject_gl_context(color);
    gst_element_sync_state_with_parent(conv);
    gst_element_sync_state_with_parent(up);
    gst_element_sync_state_with_parent(color);
    gst_element_sync_state_with_parent(sink);
    FR_LOG_INFO("[GST] 视频链=兜底 GL（uridecodebin 外部 pad）");
    vsink = sink;
    start_pull_thread();
  }

  void attach_external_audio(GstPad* pad) {
    if (has_audio) return;
    has_audio = true;
    GstElement* bin = build_audio_bin();
    if (!bin) return;
    gst_bin_add(GST_BIN(pipeline), bin);
    GstPad* sp = gst_element_get_static_pad(bin, "sink");
    gst_pad_link(pad, sp);
    gst_object_unref(sp);
    gst_element_sync_state_with_parent(bin);
    attach_audio_probe();
  }

  void start_after_build() {
    inject_gl_context(pipeline);
    GstStateChangeReturn r = gst_element_set_state(pipeline, GST_STATE_PAUSED);
    pipeline_paused = true;
    FR_LOG_INFO("[GST] 管线建好 uri={} → PAUSED 返回 {}", uri, (int)r);
    if (r == GST_STATE_CHANGE_FAILURE) {
      FR_LOG_ERROR("[GST] 管线进入 PAUSED 失败 uri={}", uri);
      emit(BackendEvent::Kind::Error, "state-change-failed");
      return;
    }
    if (pending_start >= 0.0) {
      gst_element_seek_simple(pipeline, GST_FORMAT_TIME,
                              (GstSeekFlags)(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE),
                              sec_to_ns(pending_start));
      pending_start = -1.0;
    }
  }

  // —— 直播（AirPlay）：appsrc 双路，裸流直送 ——
  // prearm=true（d579 起播提速）：GL 就绪即预建，管线空转待帧。首帧相关的动作
  // （请求渲染线程让出上下文）不在此处做——改由 push_video 在会话首帧请求。
  bool build_live(bool prearm = false) {
    teardown_pipeline();
    live = true;
    live_playing.store(false, std::memory_order_release);  // d601：PLAYING 前帧进 preroll
    pipeline = gst_pipeline_new("live");
    if (!pipeline) return false;
    // ★d579：强制系统单调时钟（对齐原版 UxPlay audio_renderer.c 的做法）。
    // 默认时钟选举会让 wasapi2sink 当选（GstAudioClock 跟随设备渲染位）：切换投送
    // 内容时客户端音频短暂停供 → 设备欠载 → 渲染位冻结 → 管线 running-time 冻结 →
    // sink 停摆（10:58:42 实测：sink pad 2.9s 无 buffer、位置查询失败、恢复后 200 帧
    // 14ms 爆发释放；d576 的「渲染位冻结≈1s→前跳」同签名）。系统钟永不冻结，
    // 欠载期间 sink 照常消费（静音照播），切换断音消失。
    GstClock* sysclk = gst_system_clock_obtain();
    if (sysclk) {
      gst_pipeline_use_clock(GST_PIPELINE(pipeline), sysclk);
      gst_object_unref(sysclk);
    }

    GstElement* vbin = nullptr;
    {
      // ★d559：与 VOD 同一约定——hw_mode<0 走真软解兜底链（见 report_gl_error）。
      const bool want_sw = hw_mode < 0;
      const char* dec = want_sw ? soft_decoder(live_hevc) : pick_video_decoder(hw_mode, live_hevc);
      if (dec) {
        hw_name = dec;
        vbin = want_sw ? build_video_sw_bin(dec) : build_video_bin(dec);
        FR_LOG_INFO("[GST] 直播视频链={} dec={}", want_sw ? "软解兜底" : "GL 硬解", dec);
      }
    }
    // ★AirPlay 直播必须过 parser：appsrc 给的是 byte-stream（AirPlay 每个回调是一个
    // NAL，IDR 前会预挂 SPS+PPS），硬解（d3d12h264dec 等）的 sink caps 需要 parser
    // 补出 width/height/SPS-PPS 才能协商，直连必 -4 not-negotiated。
    // ★不能声明 alignment=au / parsed=true（d553）：AirPlay 按 NAL 投递，谎称"已解析的
    // 完整 AU"会让 parser 直通、解码器收到半个 AU → 一帧都不出（真机实测 150 帧 0 出画）。
    GstElement* vparse = gst_element_factory_make(live_hevc ? "h265parse" : "h264parse", "vparse");
    if (!vbin || !vparse) return false;
    GstCaps* vcaps = gst_caps_from_string(
        live_hevc ? "video/x-h265,stream-format=byte-stream,alignment=nal"
                  : "video/x-h264,stream-format=byte-stream,alignment=nal");
    GstElement* appsrc = make_live_appsrc("vsrc", vcaps, (guint64)(16 * 1024 * 1024));
    gst_caps_unref(vcaps);
    if (!appsrc) return false;
    gst_bin_add_many(GST_BIN(pipeline), appsrc, vparse, vbin, nullptr);
    // 直播链必须有 queue：否则 appsink 的 latency 查询会打到 appsrc 上，
    // pipeline 报 "Impossible to configure latency … add queues"，同步时钟失效。
    GstElement* vq = gst_element_factory_make("queue", "vq");
    // d570：queue 默认 max-size-time=1s —— 直播积压一过 1s 就阻塞上游，appsrc(block=FALSE)
    // 随即丢压缩帧，参考链断裂 = 花屏/黑块到下个 IDR。这里改为只按字节限（32MB ≈ 数秒），
    // 时间与帧数不设上限：宁可多缓存，也不丢参考帧。
    if (vq)
      g_object_set(vq, "max-size-time", (guint64)0, "max-size-buffers", 0,
                   "max-size-bytes", 32 * 1024 * 1024, nullptr);
    if (vq) gst_bin_add(GST_BIN(pipeline), vq);
    if (!vq || !gst_element_link_many(appsrc, vparse, vq, vbin, nullptr)) return false;
    appsrc_v = appsrc;
    if (std::getenv("FR_DBG_LIVE_FLOW")) {
      GstPad* p1 = gst_element_get_static_pad(vparse, "src");
      GstPad* p2 = gst_element_get_static_pad(vbin, "sink");
      GstPad* p3 = gst_element_get_static_pad(vsink, "sink");
      watch_flow(p1, "vparse-src");
      watch_flow(p2, "vbin-sink(dec-in)");
      watch_flow(p3, "appsink-in");
      if (p1) gst_object_unref(p1);
      if (p2) gst_object_unref(p2);
      if (p3) gst_object_unref(p3);
    }

    // ★d581：caps 按本次会话的音频编码（ALAC / AAC-LC / AAC-ELD / PCM）生成。
    //   以前写死 AAC-ELD ⇒ iPhone 的"音频投送"（ct=2 ALAC）帧一路塞进 ELD caps，
    //   decodebin 只按 codec_data=f8e85000 解，整段是噪声/无声，故上游干脆丢弃。
    // ★d587：解码器同样随 ct 选（ALAC 直连 avdec_alac，绕开 decodebin 的 typefind）。
    const int act = live_audio_ct.load(std::memory_order_acquire);
    GstElement* abin = build_audio_bin(act);
    GstCaps* acaps = live_audio_caps(act);
    GstElement* asrc = make_live_appsrc("asrc", acaps, (guint64)(512 * 1024));
    gst_caps_unref(acaps);
    if (abin && asrc) {
      gst_bin_add_many(GST_BIN(pipeline), asrc, abin, nullptr);
      GstElement* aq = gst_element_factory_make("queue", "aq");
      // d570：与视频 queue 同理，音频不被 1s 时间墙卡住（4MB ≈ 数十秒 ELD）。
      if (aq)
        g_object_set(aq, "max-size-time", (guint64)0, "max-size-buffers", 0,
                     "max-size-bytes", 4 * 1024 * 1024, nullptr);
      if (aq) gst_bin_add(GST_BIN(pipeline), aq);
      if (aq && gst_element_link_many(asrc, aq, abin, nullptr)) {
        appsrc_a = asrc;
        has_audio = true;
        acodec = live_audio_codec_name(act);
        pipeline_audio_ct.store(act, std::memory_order_release);
        audio_ever_pushed.store(0, std::memory_order_release);
        audio_ct_warned.store(false, std::memory_order_release);
        audio_rate = 44100;
        audio_ch = 2;
        attach_audio_probe();
      } else {
        gst_bin_remove(GST_BIN(pipeline), abin);
        gst_bin_remove(GST_BIN(pipeline), asrc);
      }
    }
    has_video = true;
    vcodec = live_hevc ? "h265" : "h264";
    need_keyframe = true;  // d553：新管线的第一帧必须是 IDR（SPS/PPS 一并随其后）
    dropped_wait_idr = 0;
    // ★d600：新会话不再需要"时基归零"—— PTS 恒按管线 base_time 折算，换管线/换会话
    //   都自动落在当前 base_time 上，私有零点已删除。
    preroll_draining.store(false, std::memory_order_release);

    // ★直播不等 preroll：视频/音频两路 appsrc 谁先来不确定（AirPlay 常见音频先到），
    // 默认 async=TRUE 的 sink 会一直等自己那一路的第一帧，整条 pipeline 卡在 PAUSED、
    // 数据全堵在 queue 里（实测：视频 120 帧全丢、vfps=-1、pause=true）。
    // 直播语义本来就是"来一帧播一帧"，关掉 async，让 pipeline 立刻进 PLAYING。
    if (vsink) g_object_set(vsink, "async", FALSE, nullptr);
    if (asink) g_object_set(asink, "async", FALSE, nullptr);

    inject_gl_context(pipeline);
    g_object_set(pipeline, "latency", (guint64)(60 * GST_MSECOND), nullptr);
    // d547：直播首帧上传由推流线程触发，glupload 会在此刻做 wglShareLists。
    // 先请求渲染线程让出上下文，收到首帧（或 1.5s 超时）再由取帧线程解除。
    // d579/d581：prearm（启动预建）到此为止只进 PAUSED——①PAUSED 无 caps 流动，
    // GL 元素不激活、无需让出闸门；②base_time 不在此刻锚定（锚了的话 running-time
    // 从启动时刻一路走，会话帧 rel≈0 全部"迟到"，wasapi2sink 丢尽 = 完全无声，
    // 11:56 实测）。时基在 load_uri 复用时重锚定后再进 PLAYING。
    if (!prearm && !live_audio_only.load(std::memory_order_acquire))
      platform::gl_yield_for_gst(true);
    GstStateChangeReturn sr =
        gst_element_set_state(pipeline, prearm ? GST_STATE_PAUSED : GST_STATE_PLAYING);
    if (sr == GST_STATE_CHANGE_FAILURE) {
      emit(BackendEvent::Kind::Error, "live-state-failed");
      return false;
    }
    {
      // d553 诊断：PAUSED→PLAYING 是否真的完成（真机实测 time-pos 恒 0、vfps=-1，
      // 需要区分「卡在 PAUSED」和「PLAYING 但解码无输出」）。
      GstState cs = GST_STATE_VOID_PENDING, ps = GST_STATE_VOID_PENDING;
      GstStateChangeReturn qr = gst_element_get_state(pipeline, &cs, &ps, 300 * GST_MSECOND);
      FR_LOG_INFO("[GST] live 建链状态: set={} query={} cur={} pending={}", (int)sr, (int)qr,
                  (int)cs, (int)ps);
    }
    // d570 诊断：dec → glupload 的实际协商格式。
    //   memory:D3D12Memory = 零拷贝互操作（纹理写完的 fence 若没等，读到的就是块状错位）；
    //   video/x-raw        = 解码器已下载到系统内存（错误只可能来自解码输入侧）。
    if (GstElement* up = gst_bin_get_by_name(GST_BIN(vbin), "vup")) {
      if (GstPad* sp = gst_element_get_static_pad(up, "sink")) {
        GstCaps* c = gst_pad_get_current_caps(sp);
        gchar* cs = c ? gst_caps_to_string(c) : nullptr;
        FR_LOG_INFO("[GST] dec={} → glupload 协商: {}", hw_name,
                    cs ? cs : "(建链瞬间尚未协商，属正常)");
        g_free(cs);
        if (c) gst_caps_unref(c);
        gst_object_unref(sp);
      }
      gst_object_unref(up);
    }
    pipeline_paused = prearm;  // d579：预建停在 PAUSED，时基由复用时重锚定
    start_pull_thread();
    stop_seen = false;
    live_playing.store(!prearm, std::memory_order_release);
    // d553：把建链前缓存的预滚帧补投（IDR 起），否则解码器没有 SPS/PPS，永远不出帧。
    drain_preroll();
    return true;
  }

  // d601：把预滚补投抽成独立步骤，**复用路径**（预建 PAUSED→PLAYING）也必须在 PLAYING
  // 之后补投一次。否则：会话首帧到达早于 set_state(PLAYING) 的那几毫秒里，PTS 按旧的
  // base_time 折算，随后 base_time 更新 → 视频 PTS 出现数万秒级回跳，h264parse/解码器
  // 从此不再出帧（真机：有声音、无画面，数据侧积压线性涨）。
  void drain_preroll() {
    if (!appsrc_v) return;
    // d553：把建链前缓存的预滚帧补投（IDR 起），否则解码器没有 SPS/PPS，永远不出帧。
    // d570：①preroll 加锁并批量 swap（推流线程仍在写，不能裸遍历后 clear）；
    //       ②补投期间置 draining，让实时帧继续入 preroll 而不是插进补投序列
    //         （交叠会造成 PTS 倒序 → 开播数秒块状，随后自愈）；
    //       ③分批投到 preroll 抽空为止（上限 8 批，防推流速度压过投递造成死循环）。
    {
      preroll_draining.store(true, std::memory_order_release);
      size_t total = 0;
      for (int round = 0; round < 8; ++round) {
        std::vector<PreFrame> batch;
        {
          std::lock_guard<std::mutex> lk(preroll_m);
          if (preroll.empty()) break;
          batch.swap(preroll);
          preroll_bytes = 0;
        }
        for (auto& f : batch) {
          GstBuffer* b = gst_buffer_new_allocate(nullptr, f.data.size(), nullptr);
          gst_buffer_fill(b, 0, f.data.data(), f.data.size());
          GST_BUFFER_PTS(b) = (GstClockTime)live_rel(f.pts);
          GST_BUFFER_DURATION(b) = GST_CLOCK_TIME_NONE;
          // d570：GST_BUFFER_FLAG_HEADER 是「codec 头（SPS/PPS）」语义，不是关键帧；
          // 打在 IDR 上会让下游把它当配置数据。关键帧改为「不设 DELTA_UNIT」表达。
          if (!f.key) GST_BUFFER_FLAG_SET(b, GST_BUFFER_FLAG_DELTA_UNIT);
          note_push(appsrc_v, b, f.data.size());
        }
        total += batch.size();
      }
      {
        std::lock_guard<std::mutex> lk(preroll_m);
        if (!preroll.empty()) {
          FR_LOG_WARN("[GST] 预滚补投 8 批仍未抽空（剩 {} 帧 {} 字节），丢弃剩余",
                      preroll.size(), preroll_bytes);
          preroll.clear();
          preroll_bytes = 0;
        }
      }
      preroll_draining.store(false, std::memory_order_release);
      need_keyframe = false;
      // d572：preroll 为空是最坏路径 —— 管线存在期间到达的「新会话首帧」被旧 appsrc
      // 吞掉了（断开→再投屏就是这条）。此时新 appsrc 一个字节参数集都没有，
      // 解码器不会出帧：画面区全透明、声音照常。用常驻的最近关键帧兜底。
      // ★d595：纯音频会话不得投视频兜底帧（recent_key_pts 属于旧会话的时钟锚域，
      //   混进本会话会让音频时线整体超前 Δ，sink 一直排队不出声）。d600 起 PTS 一律
      //   按管线 base_time 折算，兜底帧也走同一折算，不再有"锚定时基"的副作用。
      if (total == 0 && !recent_key.empty() &&
          !live_audio_only.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lk(preroll_m);
        GstBuffer* b = gst_buffer_new_allocate(nullptr, recent_key.size(), nullptr);
        gst_buffer_fill(b, 0, recent_key.data(), recent_key.size());
        GST_BUFFER_PTS(b) = (GstClockTime)live_rel(recent_key_pts);
        GST_BUFFER_DURATION(b) = GST_CLOCK_TIME_NONE;
        note_push(appsrc_v, b, recent_key.size());
        total = 1;
        FR_LOG_INFO("[GST] 预滚为空 → 用常驻关键帧兜底（{}B，锚定时基）", recent_key.size());
      }
      FR_LOG_INFO("[GST] 预滚补投完成，共 {} 帧", total);
    }
  }

  bool stop_seen = false;
  gint64 last_elem_us = 0;  // d575：ELEMENT 消息限频

  // bus 排空（主线程，零等待）
  void drain_bus() {
    if (!pipeline) return;
    GstBus* bus = gst_element_get_bus(pipeline);
    if (!bus) return;
    while (GstMessage* m = gst_bus_pop(bus)) {
      switch (GST_MESSAGE_TYPE(m)) {
        case GST_MESSAGE_ASYNC_DONE: {
          if (!ready_sent && !suppress_ready_.load(std::memory_order_acquire)) {
            ready_sent = true;
            emit(BackendEvent::Kind::MediaReady);
          }
          break;
        }
        case GST_MESSAGE_STATE_CHANGED: {
          GstState old_s, new_s, pend;
          gst_message_parse_state_changed(m, &old_s, &new_s, &pend);
          if (new_s == GST_STATE_PLAYING && !ready_sent &&
              !suppress_ready_.load(std::memory_order_acquire)) {
            ready_sent = true;
            emit(BackendEvent::Kind::MediaReady);
          }
          break;
        }
        case GST_MESSAGE_EOS: {
          eos_seen = true;
          BackendEvent e;
          e.kind = BackendEvent::Kind::Ended;
          e.end_reason = 0;
          if (cb) cb(e);
          break;
        }
        case GST_MESSAGE_ERROR: {
          GError* err = nullptr;
          gchar* dbg = nullptr;
          gst_message_parse_error(m, &err, &dbg);
          const std::string text = std::string(err ? err->message : "?") + " | " +
                                   (dbg ? dbg : "");
          FR_LOG_ERROR("[GST] 播放错误: {}", text);
          if (err) g_error_free(err);
          g_free(dbg);
          BackendEvent e;
          e.kind = BackendEvent::Kind::Ended;
          e.end_reason = 1;
          e.text = text;
          if (cb) cb(e);
          break;
        }
        case GST_MESSAGE_BUFFERING: {
          gint percent = 100;
          gst_message_parse_buffering(m, &percent);
          buffering = percent < 100;
          BackendEvent e;
          e.kind = BackendEvent::Kind::Buffering;
          e.buffering = buffering;
          e.num = percent;
          if (cb) cb(e);
          break;
        }
        case GST_MESSAGE_WARNING: {
          GError* err = nullptr;
          gchar* dbg = nullptr;
          gst_message_parse_warning(m, &err, &dbg);
          FR_LOG_WARN("[GST] 警告: {} | {}", err ? err->message : "?", dbg ? dbg : "");
          if (err) g_error_free(err);
          g_free(dbg);
          break;
        }
        case GST_MESSAGE_ELEMENT: {
          // d575：wasapi2sink 的设备失效 / ringbuffer 重配 / 静音事件全部走 ELEMENT
          // 消息，此前被 default 丢弃 —— 「AirPlay 播一会突然没声音」在日志里完全不可见。
          // 限频 1s，打印结构体全量（字段很少），便于直接定位是设备还是数据侧。
          const gint64 now_us = g_get_monotonic_time();
          if (now_us - last_elem_us >= G_USEC_PER_SEC) {
            last_elem_us = now_us;
            const GstStructure* s = gst_message_get_structure(m);
            gchar* txt = s ? gst_structure_to_string(s) : nullptr;
            FR_LOG_WARN("[GST] 元素消息 {} ← {}: {}", s ? gst_structure_get_name(s) : "?",
                        GST_MESSAGE_SRC_NAME(m), txt ? txt : "");
            g_free(txt);
          }
          break;
        }
        case GST_MESSAGE_INFO: {
          GError* err = nullptr;
          gchar* dbg = nullptr;
          gst_message_parse_info(m, &err, &dbg);
          FR_LOG_INFO("[GST] 提示: {} | {}", err ? err->message : "?", dbg ? dbg : "");
          if (err) g_error_free(err);
          g_free(dbg);
          break;
        }
        default: break;
      }
      gst_message_unref(m);
    }
    gst_object_unref(bus);
  }
};

GstPlayer::GstPlayer() : d_(std::make_unique<Impl>()) { d_->start_flush_worker(); }

GstPlayer::~GstPlayer() { shutdown(); }

bool GstPlayer::init() {
  if (d_->gst_ready) return true;
  gst_init(nullptr, nullptr);
  d_->gst_ready = true;
  FR_LOG_INFO("[GST] 运行时 {}", gst_version_string());
  // TLS 自检：手机端 DLNA 源普遍是 https，TLS 后端（GIO 模块）缺失时
  // souphttpsrc 只会抛 "Internal data stream error"，根因很难从日志看出。
  if (GTlsBackend* tls = g_tls_backend_get_default(); tls != nullptr) {
    FR_LOG_INFO("[GST] TLS 后端={} 支持TLS={}", G_OBJECT_TYPE_NAME(tls),
                g_tls_backend_supports_tls(tls) ? "是" : "否");
  } else {
    FR_LOG_WARN("[GST] TLS 后端缺失：https 源不可播（检查 lib/gio/modules）");
  }
  return true;
}

void GstPlayer::shutdown() {
  if (!d_) return;
  d_->shutdown_flag = true;
  d_->stop_flush_worker();
  d_->teardown_pipeline();
  if (d_->app_gl) {
    gst_object_unref(d_->app_gl);
    d_->app_gl = nullptr;
  }
  if (d_->display) {
    gst_object_unref(d_->display);
    d_->display = nullptr;
  }
}

bool GstPlayer::attach_gl() {
  if (d_->gl_ready) return true;
  d_->gl_ready = d_->wrap_gl();
  // wrap_gl 为了 wglShareLists 必须让出当前上下文（见 gst_gl_context.cpp 注释）。
  // 渲染线程后续所有 GL 调用（nanovg / FBO / blit）都要求上下文 current —— 立刻收回。
  platform::gl_acquire_current();
  if (d_->gl_ready && !d_->uri.empty() && !d_->live) {
    d_->build_vod(d_->uri, d_->hint);
  } else if (d_->gl_ready && d_->uri.empty()) {
    // d579 起播提速：GL 就绪即预建 live 管线（对齐原版 UxPlay「启动即预建全部管线」）。
    // 必须后台线程 + 让出闸门：GstGL 在 PAUSED→PLAYING 迁移期做 wglShareLists
    // （11:46 实测：渲染线程持上下文时迁移 → 0xaa BUSY → 管线报错），需要渲染线程
    // 「上下文不 current」；本线程正在跑渲染循环不能阻塞，故放后台线程并包闸门。
    Impl* d = d_.get();
    std::thread([d] {
      platform::gl_yield_for_gst(true);
      // 抑制预建管线的就绪消息（DMR 保持 IDLE），load_uri 复用时补发（见 load_uri）。
      d->suppress_ready_.store(true, std::memory_order_release);
      d->prearming_.store(true, std::memory_order_release);
      d->build_live(true);
      d->prearming_.store(false, std::memory_order_release);
      platform::gl_yield_for_gst(false);
      FR_LOG_INFO("[GST] live 管线预建完成（启动后台预建，投屏零建链等待）");
    }).detach();
  }
  return d_->gl_ready;
}

void GstPlayer::detach_gl() {
  d_->teardown_pipeline();
  d_->gl_ready = false;
}

void GstPlayer::set_event_cb(std::function<void(const BackendEvent&)> cb) {
  d_->cb = std::move(cb);
}

void GstPlayer::pump() {
  // ★d589：音频编码自愈（只在主线程做）。push_audio 在第一帧发现"实际编码 ≠ 管线编码"
  //   时投这个请求，这里按真实编码重建 live 管线 —— 覆盖两种真机场景：
  //   ① load_uri 早于 SETUP 的 audio_get_format，复用了上一会话的错链；
  //   ② SETUP 报的 ct 与实际 RTP 帧不一致（13:26 实测：SETUP=ALAC、帧是 AAC-ELD）。
  //   重建后 pipeline_audio_ct 与新编码一致，后续帧正常入链。
  if (d_->audio_rebuild_pending.exchange(false, std::memory_order_acq_rel)) {
    if (d_->live && d_->pipeline) {
      FR_LOG_INFO("[GST] 音频编码自愈：按 {}（ct={}）重建 live 管线",
                  live_audio_codec_name(d_->live_audio_ct.load(std::memory_order_acquire)),
                  d_->live_audio_ct.load(std::memory_order_acquire));
      d_->audio_ct_warned.store(false, std::memory_order_release);
      d_->build_live();
      return;
    }
  }
  d_->drain_bus();
}

void GstPlayer::load_uri(const std::string& uri, double start_sec, const std::string& hint) {
  FR_LOG_INFO("[GST] load_uri uri={} start={:.2f} hint={}", uri, start_sec, hint);
  d_->uri = uri;
  d_->hint = hint;
  d_->pending_start = start_sec;
  d_->stop_seen = false;
  if (!d_->gl_ready) {
    FR_LOG_INFO("[GST] GL 未就绪，暂存 URI（渲染线程 attach_gl 后开链）");
    return;
  }
  // d579：解除预建期的就绪抑制——任何新加载（live 复用 / VOD 建链）都应正常发就绪。
  d_->suppress_ready_.store(false, std::memory_order_release);
  // ★d581：直播会话有两种 hint —— "live"（镜像，含视频）与 "live-audio"（纯音频投送）。
  //   任何 "live*" 前缀都走直播管线，不要因为 hint 不是字面 "live" 掉进 VOD 建链。
  const bool live_hint = hint.rfind("live", 0) == 0;
  const bool live_audio_only = (hint == "live-audio");
  d_->live_audio_only.store(live_audio_only, std::memory_order_release);
  if (live_hint || uri.rfind("live://", 0) == 0) {
    // d579 理论竞态防护：会话在预建完成前到来（进程启动 <1s 内投屏）→ 等预建结束。
    for (int i = 0; d_->prearming_.load(std::memory_order_acquire) && i < 200; ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    // 预建/持久的 live 管线直接复用（不拆不重建，省 ~850ms 建链+预热）。
    // 时基与队列复位已在会话结束的 set_pause(true) 里用 live_flush 完成。
    if (d_->live && d_->pipeline && d_->appsrc_v) {
      // ★d581：先对齐音频 caps —— 预建管线用的是默认 AAC-ELD，而本次会话可能是
      //   ALAC（音乐投送）/AAC-LC。不换 caps 的话 push_audio 会把整路帧丢掉（见下）。
      //   还没吃过音频数据（预建后第一次投屏、或上一会话结束已 flush）→ 原地换 caps，
      //   decodebin 会在首个缓冲区到达时按新 caps 重新选解码器，零重建成本；
      //   已经吃过（管线跑过别的编码）→ 重建，不赌 decodebin 的运行时换轨。
      //   ★d587：解码器本身也随 ct 选（ALAC 直连 avdec_alac，其余 decodebin），
      //   跨这两条路径换 caps 等于换了元素，原地换无效 ⇒ 必须重建。
      const int want_ct = d_->live_audio_ct.load(std::memory_order_acquire);
      const int cur_ct = d_->pipeline_audio_ct.load(std::memory_order_acquire);
      const bool same_decoder = ((cur_ct == 2) == (want_ct == 2));
      // ★d602：恢复「预建管线复用」（撤销 d593 的「喂过音频就重建」）。
      //   d593 当时观察到的「复用时数据面全绿、D/A 为零」，其真因是 d600 修掉的
      //   base_time 折算错误：复用时 PAUSED→PLAYING 会更新 base_time，而旧零点
      //   让音频 PTS 落在过去 → sink 全判过期。d600 起 PTS 每帧按当前 base_time 折算，
      //   复用与重建在时基上完全等价，且复用时 PLAYING 后会 drain_preroll 补投首帧
      //   （d601），因此复用重新安全，省掉 ~400ms 建链。
      if (cur_ct != want_ct) {
        if (same_decoder && d_->audio_ever_pushed.load(std::memory_order_acquire) == 0 &&
            d_->appsrc_a) {
          GstCaps* nc = live_audio_caps(want_ct);
          g_object_set(d_->appsrc_a, "caps", nc, nullptr);
          gst_caps_unref(nc);
          d_->pipeline_audio_ct.store(want_ct, std::memory_order_release);
          d_->acodec = live_audio_codec_name(want_ct);
          d_->audio_ct_warned.store(false, std::memory_order_release);
          FR_LOG_INFO("[GST] 直播音频 caps 切换 → {}（ct={}，管线内原地换，零重建）",
                      d_->acodec, want_ct);
        } else {
          FR_LOG_INFO("[GST] 直播音频编码变更（{} → {}，解码器 {}）→ 重建 live 管线",
                      live_audio_codec_name(cur_ct), live_audio_codec_name(want_ct),
                      same_decoder ? "不变" : "需更换");
          d_->build_live();
          return;
        }
      }
      d_->preroll_draining.store(false, std::memory_order_release);
      // 每次 SetUri 视作一次新"加载"，就绪标记复位（对齐 build 路径 teardown 的复位语义）。
      d_->ready_sent = false;
      // ★d600：不再用 start_time=NONE 去"重锚"时基。PTS 已一律按管线 base_time 折算
      //   （live_rel），base_time 取什么值都不影响正确性；反过来 NONE 只会让
      //   base_time 停在 latency(60ms) 这种反直觉的值，掩盖了真实关系。
      // 状态循环：无论管线在 PLAYING（异常路径没走 set_pause）还是 PAUSED（正常保活），
      // 统一落回 PAUSED 再进 PLAYING。
      gst_element_set_state(d_->pipeline, GST_STATE_PAUSED);
      gst_element_get_state(d_->pipeline, nullptr, nullptr, 200 * GST_MSECOND);
      // GL 共享发生在 PAUSED→PLAYING 迁移期（caps 首次激活 glupload 时 wglShareLists），
      // 先请求渲染线程让出上下文；首帧纹理就绪后由取帧线程解除（d547 原流程）。
      // ★d581：纯音频会话**不挂闸门** —— 它永远不会激活 glupload（没有视频 caps），
      //   挂上就只能等 2s 超时：渲染线程整段停绘，用户看到"投屏后窗口卡住/画面消失"。
      if (!live_audio_only) platform::gl_yield_for_gst(true);
      gst_element_set_state(d_->pipeline, GST_STATE_PLAYING);
      d_->pipeline_paused = false;
      d_->live_playing.store(true, std::memory_order_release);
      // d601：PLAYING 之后补投一次预滚帧 —— 会话首帧在 set_state 之前到达时被挡在
      //   preroll 里（live_playing 门），此时 base_time 已就位，折算才正确。
      d_->drain_preroll();
      // 就绪消息由 drain_bus 在 PLAYING/ASYNC_DONE 到达时自然发出（ready_sent 已复位）。
      FR_LOG_INFO("[GST] live 管线复用（预建 PAUSED→PLAYING，时基重锚定），零建链 audio_only={}",
                  live_audio_only);
    } else {
      d_->build_live();
    }
    return;
  }
  d_->build_vod(uri, hint);
}

void GstPlayer::stop() {
  d_->stop_seen = true;
  if (d_->pipeline) {
    gst_element_set_state(d_->pipeline, GST_STATE_PAUSED);
    d_->pipeline_paused = true;
  }
}

void GstPlayer::set_pause(bool p) {
  if (!d_->pipeline) {
    d_->pipeline_paused = p;
    return;
  }
  d_->pipeline_paused = p;
  // d579：直播会话结束（handle_stop/保持期 → set_pause(true) 挂起保画）趁无数据流
  // 把队列与时基清干净（flush_start/stop + 等 IDR + base_pts 归零），管线 PAUSED
  // 保活不拆，下次投屏 load_uri 直接复用。flush 不能放到复用时刻做——那时首帧可能
  // 已推入并消费掉会话唯一的 IDR，再 flush 会永久等不到关键帧（d553）。
  // 画面不受影响：flush 只清管内排队数据，appsink 已出的最后一帧纹理仍在渲染侧。
  // ★d618（对齐 UxPlay video_renderer_pause/resume）：暂停**只切状态**，不 flush、
  //   不置「等 IDR」。参考实现：
  //     pause  → gst_element_set_state(PAUSED)
  //     resume → set_state(PLAYING) + 重读 base_time
  //   旧实现在暂停时 live_flush(video) 会把 need_keyframe 置真；而 iOS 恢复播放后
  //   只发 P 帧、不发 IDR ⇒ 恢复后所有视频帧被丢弃，画面永久冻在暂停前那一帧
  //   （真机 18:5x 实测：声音恢复、画面卡死）。这里改为与 UxPlay 完全一致。
  if (!p && d_->live) {
    d_->need_keyframe.store(false, std::memory_order_release);
  }
  d_->live_playing.store(!p, std::memory_order_release);
  gst_element_set_state(d_->pipeline, p ? GST_STATE_PAUSED : GST_STATE_PLAYING);
}

void GstPlayer::seek_abs(double sec) {
  if (!d_->pipeline) return;
  gst_element_seek_simple(d_->pipeline, GST_FORMAT_TIME,
                          (GstSeekFlags)(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE),
                          sec_to_ns(sec));
}

void GstPlayer::set_volume(int vol) {
  d_->volume_pct = std::clamp(vol, 0, 100);
  if (d_->volume) g_object_set(d_->volume, "volume", d_->volume_pct / 100.0, nullptr);
}

void GstPlayer::set_mute(bool m) {
  d_->muted = m;
  if (d_->volume) g_object_set(d_->volume, "mute", m, nullptr);
}

void GstPlayer::set_speed(double s) {
  d_->speed = s;
  if (!d_->pipeline || d_->live) return;  // 直播不做倍速（见规格 §5.5）
  // ★d559：INSTANT_RATE_CHANGE 的契约是「非 FLUSH + 起止都为 NONE」。
  //   原实现带 GST_SEEK_FLAG_FLUSH，GStreamer 每次都抛
  //   `gst_event_new_seek: assertion ... INSTANT_RATE_CHANGE ... failed`（DLNA 切倍速刷屏），
  //   而且刷新 seek 会把已解码队列丢掉，倍速下反而更容易花屏。这里只发速率，不刷新。
  const gboolean ok =
      gst_element_seek(d_->pipeline, s, GST_FORMAT_TIME, GST_SEEK_FLAG_INSTANT_RATE_CHANGE,
                       GST_SEEK_TYPE_NONE, 0, GST_SEEK_TYPE_NONE, 0);
  if (!ok) FR_LOG_WARN("[GST] 倍速 seek 被拒 rate={:.2f}（管线可能未 PLAYING）", s);
}

void GstPlayer::set_hwdec_mode(int mode) {
  d_->hw_mode = mode;
  // 解码器只在下一次建链生效（与 mpv 时代「按位重载」等价，但不重载直播）
  if (!d_->live && !d_->uri.empty() && d_->gl_ready) d_->build_vod(d_->uri, d_->hint);
}

double GstPlayer::position() {
  if (!d_->pipeline) return -1.0;
  gint64 pos = 0;
  if (!gst_element_query_position(d_->pipeline, GST_FORMAT_TIME, &pos)) return -1.0;
  return (double)pos / GST_SECOND;
}

double GstPlayer::duration() {
  if (!d_->pipeline) return -1.0;
  gint64 dur = 0;
  if (!gst_element_query_duration(d_->pipeline, GST_FORMAT_TIME, &dur)) return -1.0;
  if (dur <= 0) return -1.0;
  return (double)dur / GST_SECOND;
}

bool GstPlayer::seekable() {
  if (!d_->pipeline) return false;
  GstQuery* q = gst_query_new_seeking(GST_FORMAT_TIME);
  bool ok = false;
  if (gst_element_query(d_->pipeline, q)) {
    gboolean seekable_v = FALSE;
    gst_query_parse_seeking(q, nullptr, &seekable_v, nullptr, nullptr);
    ok = seekable_v != FALSE;
  }
  gst_query_unref(q);
  return ok;
}

MediaCaps GstPlayer::caps() {
  MediaCaps c;
  c.valid = d_->pipeline != nullptr;
  c.has_video = d_->has_video;
  c.has_audio = d_->has_audio;
  c.width = d_->vw;
  c.height = d_->vh;
  c.fps = d_->vfps;
  c.duration = duration();
  c.seekable = seekable();
  c.video_codec = d_->vcodec;
  c.audio_codec = d_->acodec;
  c.hwdec = d_->hw_name;
  if (d_->vw > 0 && d_->vh > 0) {
    c.aspect = (double)d_->vw * d_->par_num / (double)(d_->vh * d_->par_den);
  }
  return c;
}

Telemetry GstPlayer::telemetry() {
  Telemetry t;
  t.position = position();
  t.duration = duration();
  t.audio_pts = d_->audio_pts.load();
  t.video_pts = d_->video_pts.load();
  if (t.audio_pts > 0 && t.video_pts > 0) t.avsync = t.audio_pts - t.video_pts;
  t.pause = d_->pipeline_paused;
  t.buffering = d_->buffering;
  t.eof = d_->eos_seen;
  t.dropped_frames = d_->dropped.load();
  t.hwdec = d_->hw_name;
  // 数据侧延迟：queue 的 current-level-time（VOD）；直播由 appsrc 水位近似
  t.has_demux = false;
  if (d_->pipeline) {
    GstIterator* it = gst_bin_iterate_elements(GST_BIN(d_->pipeline));
    GValue item = G_VALUE_INIT;
    double total = 0.0;
    while (gst_iterator_next(it, &item) == GST_ITERATOR_OK) {
      GstElement* e = GST_ELEMENT(g_value_get_object(&item));
      GstElementFactory* fac = gst_element_get_factory(e);
      const gchar* fname =
          fac != nullptr ? gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(fac)) : nullptr;
      if (g_strcmp0(fname, "queue") == 0) {
        guint64 lvl = 0;
        g_object_get(e, "current-level-time", &lvl, nullptr);
        if (lvl > 0) total += (double)lvl / GST_SECOND;
      }
      g_value_reset(&item);
    }
    g_value_unset(&item);
    gst_iterator_free(it);
    if (total > 0) {
      t.demux_cache_time = t.position >= 0 ? t.position + total : total;
      t.demux_cache_duration = total;
      t.has_demux = t.position >= 0;
    }
  }
  return t;
}

std::string GstPlayer::diag_snapshot() {
  std::string s;
  if (!d_->pipeline) return "pipeline=null";
  GstState st = GST_STATE_VOID_PENDING, pend = GST_STATE_VOID_PENDING;
  gst_element_get_state(d_->pipeline, &st, &pend, 0);
  s += "state=" + std::to_string((int)st) + " pending=" + std::to_string((int)pend);
  s += " video=" + std::to_string(d_->has_video) + " audio=" + std::to_string(d_->has_audio);
  s += " size=" + std::to_string(d_->vw) + "x" + std::to_string(d_->vh);
  s += " vcodec=" + d_->vcodec + " acodec=" + d_->acodec + " hwdec=" + d_->hw_name;
  s += " pos=" + std::to_string(position()) + " dur=" + std::to_string(duration());
  // d570：appsrc 满队列丢帧计数（丢压缩帧 = 花屏/黑块的直接证据）
  s += " push_drop=" + std::to_string(d_->dropped_full);
  s += " uri=" + d_->uri;
  return s;
}

VideoStats GstPlayer::video_stats() {
  VideoStats v;
  MediaCaps c = caps();
  v.fps = c.fps;
  v.w = c.width > 0 ? c.width : -1;
  v.h = c.height > 0 ? c.height : -1;
  v.hwdec = d_->hw_name.rfind("avdec", 0) != 0 && !d_->hw_name.empty();
  v.hwdec_name = d_->hw_name;
  v.video_codec = d_->vcodec;
  v.audio_codec = d_->acodec;
  v.audio_sr = d_->audio_rate;
  v.audio_ch = d_->audio_ch;
  v.bitrate = -1;
  v.video_br = -1;
  v.audio_br = -1;
  return v;
}

bool GstPlayer::video_display_size(int* w, int* h) {
  if (!w || !h || d_->vw <= 0 || d_->vh <= 0) return false;
  *w = d_->vw * d_->par_num / (d_->par_den > 0 ? d_->par_den : 1);
  *h = d_->vh;
  return true;
}

bool GstPlayer::frame_pending() const {
  std::lock_guard<std::mutex> lk(d_->frame_m);
  return d_->frame_new;
}

bool GstPlayer::take_frame(VideoFrame* out) {
  if (!out) return false;
  std::lock_guard<std::mutex> lk(d_->frame_m);
  if (!d_->frame_new) return false;
  *out = d_->frame;
  d_->frame_new = false;
  d_->frame_in_use = true;
  d_->vw = out->width;
  d_->vh = out->height;
  return true;
}

void GstPlayer::release_frame() {
  {
    std::lock_guard<std::mutex> lk(d_->frame_m);
    d_->frame_in_use = false;
  }
  d_->frame_cv.notify_all();
}

void GstPlayer::report_gl_error() {
  FR_LOG_ERROR("[GST] GL 合成异常 → 标记软解兜底（下次建链生效）");
  d_->need_rebuild = true;
  d_->hw_mode = -1;  // 触发 build_video_sw_bin 的选择（见 pick_video_decoder 默认分支）
}

void GstPlayer::push_video(const uint8_t* data, size_t len, int64_t pts_ns, bool keyframe) {
  // 直播数据只能进 live 管线。这里用「live 管线是否就绪」而不是「有没有管线」判断：
  // 真机场景：DLNA 播完进入 60s 保持期，VOD 管线还活着；此时手机切 AirPlay 镜像，
  // 首帧（SPS+PPS+IDR）会落到 VOD 管线的 appsrc_v（为空）→ 被静默丢弃；随后
  // load_uri 才拆 VOD 建 live，而 iOS 整场只发这一次 IDR → live 永远等不到关键帧，
  // 表现就是「帧在进、0 出画、窗口透明」。所以：live 未就绪时一律按预滚缓存。
  // d572：无条件维护「最近关键帧」+ 会话边界检测（必须在 live_ready 判定之前，
  // 因为管线存在时首帧会被旧 appsrc 吞掉，只有这里才拿得到）。
  {
    std::lock_guard<std::mutex> lk(d_->preroll_m);
    // 手机重开镜像会话时 ts 会回到 0 附近：大幅回退 = 新会话，等新 IDR。
    // （d600：时基不再需要归零，PTS 恒由 live_rel 按管线 base_time 折算。）
    if (d_->last_video_pts >= 0 && pts_ns + 2000000000LL < d_->last_video_pts) {
      d_->preroll.clear();
      d_->preroll_bytes = 0;
      d_->need_keyframe = true;
      FR_LOG_INFO("[GST] 视频 PTS 回退（{}→{}ns）→ 判定新会话，等 IDR",
                  d_->last_video_pts, pts_ns);
    }
    if (d_->last_video_pts < 0 || pts_ns > d_->last_video_pts) d_->last_video_pts = pts_ns;
    if (keyframe && len > 0 && len <= 4 * 1024 * 1024) {
      d_->recent_key.assign(data, data + len);
      d_->recent_key_pts = pts_ns;
    }
  }
  const bool live_ready = d_->pipeline != nullptr && d_->live && d_->appsrc_v != nullptr &&
                          !d_->preroll_draining.load(std::memory_order_acquire) &&
                          d_->live_playing.load(std::memory_order_acquire);
  if (!live_ready) {
    // d553：管线还没建（SetUri 走总线，晚于首个视频帧）。此时**不能在推流线程里抢建**
    // —— 抢建出来的管线随后会被 load_uri 的 teardown 拆掉，而 AirPlay 只在会话开头
    // 发一次 SPS/PPS+IDR，拆掉后新管线永远等不到关键帧（真机：帧在进、0 出画、无报错）。
    // 正确做法：把关键帧起的预滚数据缓存住，等 load_uri 建好管线再一次性灌进去。
    // d570：preroll 由推流线程写、主线程补投时读 —— 必须加锁（原实现无锁 = 数据竞争）。
    std::lock_guard<std::mutex> lk(d_->preroll_m);
    if (keyframe) {
      d_->preroll.clear();
      d_->preroll_bytes = 0;
    }
    if (!d_->preroll.empty() || keyframe) {
      if (d_->preroll_bytes + len <= 4 * 1024 * 1024) {
        d_->preroll.emplace_back(std::string((const char*)data, len), pts_ns, keyframe);
        d_->preroll_bytes += len;
      }
    }
    return;
  }
  // 等关键帧：新管线（或 flush 后）必须从 IDR 起解，否则只有 P 帧 → 解码器永久空转。
  if (d_->live && d_->need_keyframe) {
    if (!keyframe) {
      d_->dropped_wait_idr++;
      return;
    }
    d_->need_keyframe = false;
    if (d_->dropped_wait_idr > 0) {
      FR_LOG_INFO("[GST] 等关键帧期间丢弃 {} 帧（首个 IDR 到达，恢复入流）", d_->dropped_wait_idr);
      d_->dropped_wait_idr = 0;
    }
  }
  GstBuffer* buf = d_->make_push_buffer(data, len, pts_ns);
  GST_BUFFER_DURATION(buf) = GST_CLOCK_TIME_NONE;
  // d570：关键帧不设 HEADER（那是 codec 头语义，见预滚补投处注释）。
  if (!keyframe) GST_BUFFER_FLAG_SET(buf, GST_BUFFER_FLAG_DELTA_UNIT);
  d_->note_push(d_->appsrc_v, buf, len);
}

void GstPlayer::push_audio(const uint8_t* data, size_t len, int codec, int64_t pts_ns) {
  if (!d_->pipeline) return;  // d553：同 push_video，管线由 load_uri 建，推流线程不抢建
  if (!d_->appsrc_a) return;
  // ★d581：caps 与帧的编码必须对上。塞错格式进 appsrc = decodebin 按错 codec_data 解，
  //   轻则噪声重则 not-negotiated 崩链；这里直接丢，等 load_uri 换好 caps 再接。
  const int have = d_->pipeline_audio_ct.load(std::memory_order_acquire);
  if (live_audio_ct_valid(codec) && codec != have) {
    // ★d589：不再"丢掉等 load_uri 换 caps"——实测这条路径会一路丢到会话结束：
    //   13:52:32 镜像会话，load_uri 比 SETUP 的 audio_get_format 早 32ms，
    //   于是复用了上一会话的 ALAC 管线，之后所有 AAC-ELD 帧全被丢（数据面帧数照涨，
    //   但 sink 一帧没收到 ⇒ 全程无声）。改为一帧内自愈：记下真实编码 + 请求主线程重建。
    if (d_->audio_rebuild_pending.load(std::memory_order_acquire) == false) {
      d_->live_audio_ct.store(codec, std::memory_order_release);
      d_->audio_rebuild_pending.store(true, std::memory_order_release);
      FR_LOG_WARN("[GST] 音频帧编码 {} 与管线 {} 不一致（SETUP 与实际不符/复用错链）"
                  "→ 请求主线程重建，本帧丢弃",
                  live_audio_codec_name(codec), live_audio_codec_name(have));
    }
    d_->audio_ct_warned.store(true, std::memory_order_release);
    return;
  }
  d_->audio_ct_warned.store(false, std::memory_order_release);
  d_->audio_ever_pushed.fetch_add(1, std::memory_order_relaxed);
  GstBuffer* buf = d_->make_push_buffer(data, len, pts_ns);
  d_->note_push(d_->appsrc_a, buf, len);
}

void GstPlayer::live_flush(bool flush_video, bool flush_audio) {
  // ★d588：真正的 flush 事件交给 flush 工作线程（原因见 Impl 里 flush_th 的注释）：
  //   序列化下游事件会取 stream-lock，视频链卡在 glupload 时会永久阻塞，
  //   调用方是 lib 回调线程（视频线程/RTSP 线程）时会把整机拖死。
  //   这里只做无阻塞的状态复位，语义与原来一致：清队列 + 等下一帧 IDR。
  if (flush_video) d_->need_keyframe = true;  // flush 后同样要等下一个 IDR
  {
    std::lock_guard<std::mutex> lk(d_->flush_m);
    if (flush_video) d_->flush_want_v = true;
    if (flush_audio) d_->flush_want_a = true;
  }
  d_->flush_cv.notify_one();
}

void GstPlayer::set_live_video_codec(bool hevc) {
  if (d_->live_hevc == hevc) return;
  d_->live_hevc = hevc;
  // 直播管线按编码选解码器与 appsrc caps：已建链时按新编码重建（首帧前调用是常态）。
  if (d_->live && d_->pipeline) d_->build_live();
}

// d581：会话的音频编码（AirPlay ct）。由 cast 侧在连接建立时（audio_get_format 回调，
// 早于任何 RTP 数据）写入，也在首个音频帧到达时兜底写入（见 AirplayStream::feed_audio）。
// 这里只记录目标值：真正动 caps 在 load_uri（主线程、管线处于 PAUSED），
// 避免 lib 回调线程直接改正在跑的管线。
void GstPlayer::set_live_audio_codec(int ct) {
  if (!live_audio_ct_valid(ct)) {
    FR_LOG_WARN("[GST] 未知音频编码 ct={}，保持当前（{}）", ct,
                live_audio_codec_name(d_->live_audio_ct.load(std::memory_order_acquire)));
    return;
  }
  const int prev = d_->live_audio_ct.exchange(ct, std::memory_order_acq_rel);
  if (prev == ct) return;
  FR_LOG_INFO("[GST] 直播音频编码 = {}（ct={}，上一值 ct={}）", live_audio_codec_name(ct), ct,
              prev);
}

}  // namespace fr
