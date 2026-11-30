// gst_spike —— GStreamer 播放栈 M0 红线测量（GSTREAMER_PLAYER_PLAN.md §5.1）
//
// 目的：在**不碰产品代码**的前提下，用真实管线量出四条一票否决红线：
//   G-1 4K 转换+取帧成本（synth 4K）
//   G-2 live 管线是否积压（live：TS 按实时速率喂 appsrc）
//   G-3 起播耗时（file：PLAYING → 首帧）
//   G-4 播放稳态漂移 + 音画 skew（file/live）
//
// 用法：
//   gst_spike file  <uri|path>   [--seconds N] [--no-audio] [--verbose]
//   gst_spike live  <ts-file>    [--seconds N] [--bps 500000] [--verbose]
//   gst_spike synth <w> <h> <fps> [--seconds N]
//
// 输出：每条一行 `[SPIKE] k=v`，便于脚本断言。
#include <gst/gst.h>
#include <gst/app/gstappsrc.h>
#include <gst/app/gstappsink.h>
#include <gst/video/video.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using Clock = std::chrono::steady_clock;

static double now_s() {
  return std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
}
static void sleep_s(double s) {
  if (s <= 0) return;
  std::this_thread::sleep_for(std::chrono::duration<double>(s));
}

// ---------------- 统计 ----------------
struct Stats {
  std::mutex mu;
  std::atomic<bool> eos{false};
  long long frames = 0;
  double first_wall = -1, first_running = -1, last_wall = -1, last_running = -1;
  double play_wall = -1;         // 设 PLAYING 的时刻
  double feed_start_wall = -1;   // live：开始按时序喂数的时刻（用于"到达→显示"）
  std::vector<double> cost_ms;   // map + 行拷贝（≈ CPU 侧上传成本）
  std::vector<double> drift_ms;  // 媒体 running-time 与墙钟的差（首样本为基准）
  std::vector<double> walls_ms;  // 每个样本相对 play_wall 的墙钟偏移
  std::vector<double> lat_ms;    // live：到达→显示 估计
  int w = 0, h = 0;
  std::string fmt, kind;
  long long bytes = 0;

  void add_frame(int width, int height, const char* format, size_t nbytes,
                 double cost, double running_ms) {
    std::lock_guard<std::mutex> lk(mu);
    ++frames;
    if (width > 0) w = width;
    if (height > 0) h = height;
    if (format) fmt = format;
    bytes += (long long)nbytes;
    cost_ms.push_back(cost);
    double wall = now_s();
    if (first_wall < 0) { first_wall = wall; first_running = running_ms; }
    last_wall = wall; last_running = running_ms;
    double d = (wall - first_wall) * 1000.0 - (running_ms - first_running);
    drift_ms.push_back(d);
    walls_ms.push_back(play_wall > 0 ? (wall - play_wall) * 1000.0 : 0.0);
    if (feed_start_wall > 0) {
      // 播放节流后的实际显示时刻 vs 该帧 pending 数据本应到达的墙钟时刻
      double arrival_ms = (feed_start_wall - play_wall) * 1000.0 + running_ms;
      lat_ms.push_back((wall - play_wall) * 1000.0 - arrival_ms);
    }
  }
};

static double pct(const std::vector<double>& v, double p) {
  if (v.empty()) return -1;
  std::vector<double> c(v);
  std::sort(c.begin(), c.end());
  int i = (int)std::lround(p * (double)(c.size() - 1));
  return c[std::max(0, std::min((int)c.size() - 1, i))];
}
static double avg(const std::vector<double>& v) {
  if (v.empty()) return -1;
  double s = 0;
  for (double x : v) s += x;
  return s / (double)v.size();
}

static void print_summary(const char* mode, const char* status, Stats& st,
                          double extra_startup_ms = -1, guint64 latency_ns = 0) {
  std::lock_guard<std::mutex> lk(st.mu);
  double fps = -1;
  if (st.last_wall > st.play_wall && st.play_wall > 0 && st.frames > 0)
    fps = (double)st.frames / (st.last_wall - st.play_wall);
  printf("[SPIKE] mode=%s status=%s frames=%lld fps=%.2f res=%dx%d fmt=%s\n",
         mode, status, st.frames, fps, st.w, st.h, st.fmt.c_str());
  printf("[SPIKE] cost_avg_ms=%.3f cost_p50_ms=%.3f cost_p99_ms=%.3f cost_max_ms=%.3f "
         "bytes_per_frame=%.2fMB data_MB=%.1f\n",
         avg(st.cost_ms), pct(st.cost_ms, 0.5), pct(st.cost_ms, 0.99),
         pct(st.cost_ms, 1.0), st.frames ? (double)st.bytes / (double)st.frames / 1e6 : 0.0,
         (double)st.bytes / 1e6);
  printf("[SPIKE] drift_p50_ms=%.2f drift_p99_ms=%.2f drift_end_ms=%.2f drift_max_abs_ms=%.2f\n",
         pct(st.drift_ms, 0.5), pct(st.drift_ms, 0.99),
         st.drift_ms.empty() ? -1.0 : st.drift_ms.back(),
         st.drift_ms.empty() ? -1.0
                             : std::max(std::fabs(*std::max_element(st.drift_ms.begin(), st.drift_ms.end())),
                                        std::fabs(*std::min_element(st.drift_ms.begin(), st.drift_ms.end()))));
  if (!st.lat_ms.empty())
    printf("[SPIKE] display_lat_p50_ms=%.2f display_lat_p99_ms=%.2f display_lat_max_ms=%.2f\n",
           pct(st.lat_ms, 0.5), pct(st.lat_ms, 0.99), pct(st.lat_ms, 1.0));
  if (st.first_wall > 0 && st.play_wall > 0)
    printf("[SPIKE] startup_ms=%.2f\n", (st.first_wall - st.play_wall) * 1000.0);
  if (extra_startup_ms >= 0)
    printf("[SPIKE] startup_ms=%.2f\n", extra_startup_ms);
  if (latency_ns)
    printf("[SPIKE] pipeline_latency_ms=%.2f\n", (double)latency_ns / 1e6);
  fflush(stdout);
}

// 音画 skew：把音频、视频各自的 drift(t) 序列在相同墙钟时刻对齐后相减
static void print_av_skew(Stats& v, Stats& a) {
  std::lock_guard<std::mutex> lkv(v.mu);
  std::lock_guard<std::mutex> lka(a.mu);
  if (v.walls_ms.empty() || a.walls_ms.empty()) {
    printf("[SPIKE] av_skew_p50_ms=-1 av_skew_p99_ms=-1 av_skew_max_abs_ms=-1 audio_frames=%lld\n",
           a.frames);
    fflush(stdout);
    return;
  }
  std::vector<double> skew;
  size_t j = 0;
  for (size_t i = 0; i < v.walls_ms.size(); ++i) {
    double t = v.walls_ms[i];
    if (t < a.walls_ms.front() || t > a.walls_ms.back()) continue;
    while (j + 1 < a.walls_ms.size() && a.walls_ms[j] < t) ++j;
    // 线性插值音频 drift
    double t0 = a.walls_ms[j], t1 = (j + 1 < a.walls_ms.size()) ? a.walls_ms[j + 1] : t0;
    double d0 = a.drift_ms[j], d1 = (j + 1 < a.drift_ms.size()) ? a.drift_ms[j + 1] : d0;
    double ad = (t1 > t0) ? d0 + (d1 - d0) * (t - t0) / (t1 - t0) : d0;
    skew.push_back(v.drift_ms[i] - ad);
  }
  double mx = 0;
  for (double s : skew) mx = std::max(mx, std::fabs(s));
  printf("[SPIKE] av_skew_p50_ms=%.2f av_skew_p99_ms=%.2f av_skew_max_abs_ms=%.2f "
         "audio_frames=%lld samples=%zu\n",
         pct(skew, 0.5), pct(skew, 0.99), mx, a.frames, skew.size());
  fflush(stdout);
}

// ---------------- appsink ----------------
static GstElement* make_appsink(const char* caps_str) {
  GstElement* s = gst_element_factory_make("appsink", "sink");
  GstCaps* caps = gst_caps_from_string(caps_str);
  g_object_set(s,
               "caps", caps,
               "sync", TRUE,          // 按管线时钟出帧（GStreamer 负责节流）
               "max-buffers", 2,
               "drop", TRUE,          // 慢帧丢旧帧，不堆延迟
               "enable-last-sample", FALSE,
               "wait-on-eos", FALSE,
               NULL);
  gst_caps_unref(caps);
  return s;
}

static void pull_loop(GstAppSink* sink, Stats* st, std::atomic<bool>* quit, bool copy_pixels) {
  std::vector<unsigned char> staging;
  while (!quit->load()) {
    GstSample* samp = gst_app_sink_try_pull_sample(sink, 100 * GST_MSECOND);
    if (!samp) {
      // is_eos() 在元素未进 PAUSED/PLAYING 时同样返回 TRUE，必须加状态门槛
      if (GST_STATE(sink) >= GST_STATE_PAUSED && gst_app_sink_is_eos(sink)) {
        st->eos.store(true);
        break;
      }
      continue;
    }
    GstBuffer* buf = gst_sample_get_buffer(samp);
    GstCaps* caps = gst_sample_get_caps(samp);
    gint64 pts = GST_BUFFER_PTS_IS_VALID(buf) ? GST_BUFFER_PTS(buf) : GST_CLOCK_TIME_NONE;
    GstSegment* seg = gst_sample_get_segment(samp);
    double running_ms = -1;
    if (seg && pts != GST_CLOCK_TIME_NONE) {
      gint64 rt = gst_segment_to_running_time(seg, GST_FORMAT_TIME, pts);
      if (rt != GST_CLOCK_TIME_NONE) running_ms = (double)rt / 1e6;
    }

    double t0 = now_s();
    size_t copied = 0;
    const char* fmt = nullptr;
    int w = 0, h = 0;
    if (copy_pixels) {
      GstVideoInfo vi;
      if (caps && gst_video_info_from_caps(&vi, caps)) {
        fmt = gst_video_format_to_string(GST_VIDEO_INFO_FORMAT(&vi));
        w = GST_VIDEO_INFO_WIDTH(&vi);
        h = GST_VIDEO_INFO_HEIGHT(&vi);
        size_t row = (size_t)w * 4u;
        size_t stride = (size_t)GST_VIDEO_INFO_PLANE_STRIDE(&vi, 0);
        size_t need = row * (size_t)h;
        if (staging.size() < need) staging.resize(need);
        GstMapInfo map;
        if (gst_buffer_map(buf, &map, GST_MAP_READ)) {
          for (size_t y = 0; y < (size_t)h; ++y) {
            size_t off = y * stride;
            if (off + row > map.size) break;
            memcpy(staging.data() + y * row, map.data + off, row);
            copied += row;
          }
          gst_buffer_unmap(buf, &map);
        }
      }
    } else if (caps) {
      const char* n = gst_structure_get_name(gst_caps_get_structure(caps, 0));
      fmt = n;
    }
    double cost = (now_s() - t0) * 1000.0;
    st->add_frame(w, h, fmt, copied, cost, running_ms >= 0 ? running_ms : 0.0);
    gst_sample_unref(samp);
  }
}

static void drain_bus(GstBus* bus, bool verbose) {
  GstMessage* msg = nullptr;
  while ((msg = gst_bus_timed_pop(bus, 0)) != nullptr) {
    switch (GST_MESSAGE_TYPE(msg)) {
      case GST_MESSAGE_ERROR: {
        GError* err = nullptr;
        gchar* dbg = nullptr;
        gst_message_parse_error(msg, &err, &dbg);
        printf("[SPIKE] bus=ERROR src=%s msg=%s debug=%s\n",
               GST_OBJECT_NAME(GST_MESSAGE_SRC(msg)), err ? err->message : "?",
               dbg ? dbg : "-");
        if (err) g_error_free(err);
        g_free(dbg);
        break;
      }
      case GST_MESSAGE_WARNING: {
        GError* err = nullptr;
        gchar* dbg = nullptr;
        gst_message_parse_warning(msg, &err, &dbg);
        if (verbose)
          printf("[SPIKE] bus=WARNING msg=%s debug=%s\n", err ? err->message : "?", dbg ? dbg : "-");
        if (err) g_error_free(err);
        g_free(dbg);
        break;
      }
      case GST_MESSAGE_EOS:
        printf("[SPIKE] bus=EOS\n");
        break;
      case GST_MESSAGE_STATE_CHANGED:
        if (verbose) {
          GstState old_s, new_s, pending;
          gst_message_parse_state_changed(msg, &old_s, &new_s, &pending);
          printf("[SPIKE] bus=STATE %s -> %s\n",
                 gst_element_state_get_name(old_s), gst_element_state_get_name(new_s));
        }
        break;
      default:
        break;
    }
    gst_message_unref(msg);
    fflush(stdout);
  }
}

// ---------------- mode: file（VOD/HLS，playbin3） ----------------
static GstElement* make_video_sink_bin(Stats* vst, std::atomic<bool>* quit, GstElement** out_appsink) {
  // playbin3 的 video-sink 需要能吃缩放/转换，用 bin 包 videoconvert + capsfilter + appsink
  GstElement* bin = gst_bin_new("vsinkbin");
  GstElement* conv = gst_element_factory_make("videoconvert", nullptr);
  GstElement* capsf = gst_element_factory_make("capsfilter", nullptr);
  GstElement* sink = make_appsink("video/x-raw,format=RGBA");
  GstCaps* caps = gst_caps_from_string("video/x-raw,format=RGBA");
  g_object_set(capsf, "caps", caps, nullptr);
  gst_caps_unref(caps);
  gst_bin_add_many(GST_BIN(bin), conv, capsf, sink, nullptr);
  if (!gst_element_link_many(conv, capsf, sink, nullptr)) return nullptr;
  GstPad* pad = gst_element_get_static_pad(conv, "sink");
  gst_element_add_pad(bin, gst_ghost_pad_new("sink", pad));
  gst_object_unref(pad);
  std::thread(pull_loop, GST_APP_SINK(sink), vst, quit, true).detach();
  *out_appsink = sink;
  return bin;
}

static int mode_file(const std::string& uri_in, int seconds, bool audio, bool verbose) {
  std::string uri = uri_in;
  if (uri.find("://") == std::string::npos) {
    gchar* u = gst_filename_to_uri(uri.c_str(), nullptr);
    if (!u) {
      printf("[SPIKE] status=bad-uri\n");
      return 2;
    }
    uri = u;
    g_free(u);
  }
  GstElementFactory* f3 = gst_element_factory_find("playbin3");
  const char* factory = f3 ? "playbin3" : "playbin";
  if (f3) gst_object_unref(f3);
  printf("[SPIKE] factory=%s uri=%s\n", factory, uri.c_str());
  GstElement* play = gst_element_factory_make(factory, "play");
  if (!play) {
    printf("[SPIKE] status=no-element\n");
    return 2;
  }

  Stats vst, ast;
  std::atomic<bool> quit{false};
  GstElement* vappsink = nullptr;
  GstElement* vbin = make_video_sink_bin(&vst, &quit, &vappsink);
  GstElement* aappsink = nullptr;
  GstElement* abin = nullptr;
  if (audio) {
    abin = gst_bin_new("asinkbin");
    aappsink = make_appsink("audio/x-raw,format=S16LE");
    gst_bin_add(GST_BIN(abin), aappsink);
    GstPad* ap = gst_element_get_static_pad(aappsink, "sink");
    gst_element_add_pad(abin, gst_ghost_pad_new("sink", ap));
    gst_object_unref(ap);
    std::thread(pull_loop, GST_APP_SINK(aappsink), &ast, &quit, false).detach();
  }
  if (!vbin) {
    printf("[SPIKE] status=no-video-sink\n");
    return 2;
  }
  // GstPlayFlags：VIDEO=1, AUDIO=2
  int flags = 1 | (audio ? 2 : 0);
  g_object_set(play, "uri", uri.c_str(), "video-sink", vbin, "flags", flags, nullptr);
  if (audio && abin) g_object_set(play, "audio-sink", abin, nullptr);
  GstBus* bus = gst_element_get_bus(play);

  vst.play_wall = now_s();
  ast.play_wall = vst.play_wall;
  gst_element_set_state(play, GST_STATE_PLAYING);
  // 拆开「异步状态切换（含 preroll）」与「首帧交付」两段耗时，便于定位起播瓶颈
  GstState cur = GST_STATE_VOID_PENDING;
  gst_element_get_state(play, &cur, nullptr, 3 * GST_SECOND);
  double state_ready_wall = now_s();
  guint64 latency = 0;
  double deadline = vst.play_wall + (double)seconds;
  while (!quit.load() && now_s() < deadline && !vst.eos.load()) {
    drain_bus(bus, verbose);
    if (!latency) {
      guint64 l = 0;
      g_object_get(play, "latency", &l, nullptr);
      if (l != G_MAXUINT64 && l != GST_CLOCK_TIME_NONE) latency = l;
    }
    sleep_s(0.02);
  }
  quit.store(true);
  sleep_s(0.15);
  printf("[SPIKE] state_ready_ms=%.1f\n", (state_ready_wall - vst.play_wall) * 1000.0);
  {
    std::lock_guard<std::mutex> lk(vst.mu);
    if (vst.first_wall > 0)
      printf("[SPIKE] first_frame_after_state_ms=%.1f\n",
             (vst.first_wall - state_ready_wall) * 1000.0);
  }
  gst_element_set_state(play, GST_STATE_NULL);
  gst_object_unref(bus);
  gst_object_unref(play);
  print_summary("file", vst.eos.load() ? "eos" : "timeout", vst, -1, latency);
  if (audio) print_av_skew(vst, ast);
  return vst.frames > 0 ? 0 : 3;
}

// ---------------- mode: live（TS 实时喂 appsrc） ----------------
static void on_ts_pad(GstElement* demux, GstPad* pad, gpointer user) {
  GstElement* q = (GstElement*)user;
  GstCaps* want = gst_caps_from_string("video/x-h264");
  GstCaps* cur = gst_pad_get_current_caps(pad);
  if (!cur) cur = gst_pad_query_caps(pad, nullptr);
  gboolean is_video = cur && gst_caps_can_intersect(cur, want);
  if (cur) gst_caps_unref(cur);
  if (!is_video) {
    gst_caps_unref(want);
    return;
  }
  gboolean ok = gst_element_link_pads_filtered(demux, GST_PAD_NAME(pad), q, "sink", want);
  printf("[SPIKE] live link pad=%s ok=%d\n", GST_PAD_NAME(pad), ok ? 1 : 0);
  gst_caps_unref(want);
}

static std::vector<unsigned char> read_file(const char* path, bool* ok) {
  std::vector<unsigned char> out;
  FILE* f = fopen(path, "rb");
  if (!f) { *ok = false; return out; }
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (n > 0) {
    out.resize((size_t)n);
    *ok = fread(out.data(), 1, (size_t)n, f) == (size_t)n;
  }
  fclose(f);
  return out;
}

static int mode_live(const std::string& path, int seconds, double bps, bool verbose) {
  bool ok = false;
  auto data = read_file(path.c_str(), &ok);
  if (!ok || data.size() < 188) {
    printf("[SPIKE] status=bad-file\n");
    return 2;
  }
  printf("[SPIKE] feed_bytes=%zu bps=%.0f\n", data.size(), bps);

  GstElement* pipe = gst_pipeline_new("live");
  GstElement* src = gst_element_factory_make("appsrc", "src");
  GstElement* demux = gst_element_factory_make("tsdemux", "demux");
  GstElement* q = gst_element_factory_make("queue", "vqueue");
  GstElement* parse = gst_element_factory_make("h264parse", "parse");
  GstElement* dec = gst_element_factory_make("avdec_h264", "dec");
  GstElement* conv = gst_element_factory_make("videoconvert", "conv");
  GstElement* capsf = gst_element_factory_make("capsfilter", "capsf");
  GstElement* sink = make_appsink("video/x-raw,format=RGBA");
  if (!pipe || !src || !demux || !q || !parse || !dec || !conv || !capsf || !sink) {
    printf("[SPIKE] status=no-element missing=%s%s%s%s%s%s%s%s\n",
           pipe ? "" : "pipe", src ? "" : "appsrc", demux ? "" : "tsdemux",
           q ? "" : "queue", parse ? "" : "h264parse", dec ? "" : "avdec_h264",
           conv ? "" : "videoconvert", capsf ? "" : "capsfilter");
    return 2;
  }
  GstCaps* vcaps = gst_caps_from_string("video/x-raw,format=RGBA");
  g_object_set(capsf, "caps", vcaps, nullptr);
  gst_caps_unref(vcaps);
  // live 源：block=false，满即丢（模拟 d282「对端不读」的真实处置，绝不让喂数线程挂死）
  g_object_set(src, "format", GST_FORMAT_TIME, "is-live", TRUE,
               "block", FALSE, "max-bytes", (guint64)4 * 1024 * 1024,
               "stream-type", GST_APP_STREAM_TYPE_STREAM, nullptr);

  gst_bin_add_many(GST_BIN(pipe), src, demux, q, parse, dec, conv, capsf, sink, nullptr);
  gboolean linked = gst_element_link(src, demux) &&
                    gst_element_link_many(q, parse, dec, conv, capsf, sink, nullptr);
  g_signal_connect(demux, "pad-added", G_CALLBACK(on_ts_pad), q);
  if (!linked) {
    printf("[SPIKE] status=link-fail\n");
    return 2;
  }

  Stats st;
  std::atomic<bool> quit{false};
  std::thread th(pull_loop, GST_APP_SINK(sink), &st, &quit, true);
  GstBus* bus = gst_element_get_bus(pipe);

  st.play_wall = now_s();
  st.feed_start_wall = st.play_wall;
  gst_element_set_state(pipe, GST_STATE_PLAYING);

  std::thread feeder([&] {
    size_t off = 0;
    const size_t kChunk = 188 * 20;
    double t_start = now_s();
    st.feed_start_wall = t_start;
    while (!quit.load() && off < data.size()) {
      double due = t_start + (double)off / bps;
      double n = now_s();
      sleep_s(due - n);
      size_t len = std::min(kChunk, data.size() - off);
      if (len % 188) len -= len % 188;
      if (!len) break;
      GstBuffer* buf = gst_buffer_new_allocate(nullptr, len, nullptr);
      gst_buffer_fill(buf, 0, data.data() + off, len);
      GST_BUFFER_PTS(buf) = GST_CLOCK_TIME_NONE;
      GST_BUFFER_DTS(buf) = GST_CLOCK_TIME_NONE;
      gst_app_src_push_buffer(GST_APP_SRC(src), buf);  // takes ownership
      off += len;
    }
    gst_app_src_end_of_stream(GST_APP_SRC(src));
  });

  double deadline = st.play_wall + (double)seconds;
  guint64 q_max = 0, a_max = 0;
  while (now_s() < deadline && !st.eos.load()) {
    drain_bus(bus, verbose);
    guint64 lvl = 0, ab = 0;
    g_object_get(q, "current-level-time", &lvl, nullptr);
    g_object_get(src, "current-level-bytes", &ab, nullptr);
    q_max = std::max(q_max, lvl);
    a_max = std::max(a_max, ab);
    sleep_s(0.05);
  }
  guint64 latency = 0;
  g_object_get(pipe, "latency", &latency, nullptr);
  if (latency == G_MAXUINT64 || latency == GST_CLOCK_TIME_NONE) latency = 0;
  quit.store(true);
  feeder.join();
  th.join();
  gst_element_set_state(pipe, GST_STATE_NULL);
  gst_object_unref(bus);
  gst_object_unref(pipe);

  printf("[SPIKE] queue_max_ms=%.1f appsrc_max_KB=%.1f\n",
         (double)q_max / 1e6, (double)a_max / 1024.0);
  print_summary("live", st.eos.load() ? "eos" : "timeout", st, -1, latency);
  return st.frames > 0 ? 0 : 3;
}

// ---------------- mode: synth（转换/取帧吞吐：cpu / gl / d3d11） ----------------
// cpu   : NV12 --videoconvert--> RGBA(system) --行拷贝--> 应用（= 现状软件路径）
// gl    : NV12 --glupload--> glcolorconvert --> GLMemory RGBA → 应用直接拿纹理（零拷贝）
// d3d11 : NV12 --d3d11upload--> d3d11convert --> D3D11Memory RGBA → 应用共享纹理（零拷贝）
static int mode_synth(int w, int h, int fps, int seconds, const char* path) {
  bool gl = strcmp(path, "gl") == 0;
  bool d3d = strcmp(path, "d3d11") == 0;
  const char* chain = gl ? "glupload ! glcolorconvert"
                         : d3d ? "d3d11upload ! d3d11convert"
                               : "videoconvert";
  const char* out_caps = gl ? "video/x-raw(memory:GLMemory),format=RGBA"
                            : d3d ? "video/x-raw(memory:D3D11Memory),format=RGBA"
                                  : "video/x-raw,format=RGBA";
  gchar* desc = g_strdup_printf(
      "videotestsrc is-live=true ! video/x-raw,format=NV12,width=%d,height=%d,framerate=%d/1 ! "
      "%s ! %s ! appsink name=sink sync=true max-buffers=2 drop=true "
      "enable-last-sample=false wait-on-eos=false caps=%s",
      w, h, fps, chain, out_caps, out_caps);
  GError* err = nullptr;
  GstElement* pipe = gst_parse_launch(desc, &err);
  g_free(desc);
  if (!pipe || err) {
    printf("[SPIKE] status=parse-fail path=%s err=%s\n", path, err ? err->message : "?");
    if (err) g_error_free(err);
    return 2;
  }
  GstElement* sink = gst_bin_get_by_name(GST_BIN(pipe), "sink");
  if (!sink) {
    printf("[SPIKE] status=no-sink\n");
    return 2;
  }

  Stats st;
  std::atomic<bool> quit{false};
  bool copy = !gl && !d3d;  // 零拷贝路径不做行拷贝，只测管线吞吐
  std::thread th(pull_loop, GST_APP_SINK(sink), &st, &quit, copy);
  GstBus* bus = gst_element_get_bus(pipe);
  st.play_wall = now_s();
  gst_element_set_state(pipe, GST_STATE_PLAYING);
  double deadline = st.play_wall + (double)seconds;
  while (now_s() < deadline) {
    drain_bus(bus, false);
    sleep_s(0.05);
  }
  quit.store(true);
  th.join();
  guint64 latency = 0;
  g_object_get(pipe, "latency", &latency, nullptr);
  if (latency == G_MAXUINT64 || latency == GST_CLOCK_TIME_NONE) latency = 0;
  gst_element_set_state(pipe, GST_STATE_NULL);
  gst_object_unref(bus);
  gst_object_unref(sink);
  gst_object_unref(pipe);
  print_summary("synth", "timeout", st, -1, latency);
  printf("[SPIKE] path=%s target_fps=%d achieved_fps=%.2f\n", path, fps,
         (st.last_wall > st.play_wall && st.play_wall > 0)
             ? (double)st.frames / (st.last_wall - st.play_wall) : -1.0);
  return st.frames > 0 ? 0 : 3;
}
// ---------------- mode: decode（真实码流：解码器 × 上传路线） ----------------
// 对比三条真实链路（现网 Windows 上 playbin3 会自己挑 d3d12h264dec）：
//   soft + cpu : avdec_h264 → videoconvert → RGBA(system)  （最保守，全 CPU）
//   soft + gl  : avdec_h264 → glupload → glcolorconvert → GLMemory（NV12 上传 + 着色器转色）
//   d3d12 + cpu: d3d12h264dec → videoconvert(RGBA, 需回读)
//   d3d12 + gl : d3d12h264dec → glupload（DXGI/GL 互操作，可能不支持，用于验证可行性）
static int mode_decode(const std::string& file, int seconds, const char* dec, const char* path,
                       bool sync) {
  bool gl = strcmp(path, "gl") == 0;
  const char* upchain = gl ? "glupload ! glcolorconvert" : "videoconvert";
  const char* caps_out = gl ? "video/x-raw(memory:GLMemory),format=RGBA"
                            : "video/x-raw,format=RGBA";
  gchar* desc = g_strdup_printf(
      "filesrc location=\"%s\" ! qtdemux ! h264parse ! %s ! %s ! "
      "appsink name=sink sync=%s max-buffers=2 drop=true enable-last-sample=false "
      "wait-on-eos=false caps=%s",
      file.c_str(), dec, upchain, sync ? "true" : "false", caps_out);
  GError* err = nullptr;
  GstElement* pipe = gst_parse_launch(desc, &err);
  g_free(desc);
  if (!pipe || err) {
    printf("[SPIKE] status=parse-fail dec=%s path=%s err=%s\n", dec, path,
           err ? err->message : "?");
    if (err) g_error_free(err);
    return 2;
  }
  GstElement* sink = gst_bin_get_by_name(GST_BIN(pipe), "sink");
  Stats st;
  std::atomic<bool> quit{false};
  std::thread th(pull_loop, GST_APP_SINK(sink), &st, &quit, !gl);
  GstBus* bus = gst_element_get_bus(pipe);
  st.play_wall = now_s();
  gst_element_set_state(pipe, GST_STATE_PLAYING);
  GstState cur = GST_STATE_VOID_PENDING;
  gst_element_get_state(pipe, &cur, nullptr, 3 * GST_SECOND);
  double state_ready_wall = now_s();
  double deadline = st.play_wall + (double)seconds;
  while (now_s() < deadline && !st.eos.load()) {
    drain_bus(bus, false);
    sleep_s(0.02);
  }
  quit.store(true);
  th.join();
  guint64 latency = 0;
  g_object_get(pipe, "latency", &latency, nullptr);
  if (latency == G_MAXUINT64 || latency == GST_CLOCK_TIME_NONE) latency = 0;
  gst_element_set_state(pipe, GST_STATE_NULL);
  gst_object_unref(bus);
  gst_object_unref(sink);
  gst_object_unref(pipe);
  printf("[SPIKE] decode dec=%s path=%s sync=%d state_ready_ms=%.1f\n", dec, path, sync ? 1 : 0,
         (state_ready_wall - st.play_wall) * 1000.0);
  print_summary("decode", st.eos.load() ? "eos" : "timeout", st, -1, latency);
  printf("[SPIKE] achieved_fps=%.2f\n",
         (st.last_wall > st.play_wall && st.play_wall > 0)
             ? (double)st.frames / (st.last_wall - st.play_wall) : -1.0);
  return st.frames > 0 ? 0 : 3;
}

// ---------------- main ----------------
static void usage() {
  printf("usage:\n"
         "  gst_spike file  <uri|path>    [--seconds N] [--no-audio] [--verbose]\n"
         "  gst_spike live  <ts-file>     [--seconds N] [--bps 500000] [--verbose]\n"
         "  gst_spike synth <w> <h> <fps> [--seconds N] [--path cpu|gl|d3d11]\n"
         "  gst_spike decode <file>       [--dec avdec_h264|d3d11h264dec|d3d12h264dec] [--path cpu|gl] [--no-sync]\n");
}

int main(int argc, char** argv) {
  gst_init(&argc, &argv);
  if (argc < 2) { usage(); return 1; }
  std::string mode = argv[1];
  int seconds = 20;
  bool audio = true, verbose = false, sync = true; std::string path = "cpu", dec = "avdec_h264";
  double bps = 500000.0;
  std::vector<std::string> pos;
  for (int i = 2; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--seconds" && i + 1 < argc) { seconds = atoi(argv[++i]); }
    else if (a == "--no-audio") { audio = false; }
    else if (a == "--verbose") { verbose = true; }
    else if (a == "--path" && i + 1 < argc) { path = argv[++i]; }
    else if (a == "--dec" && i + 1 < argc) { dec = argv[++i]; }
    else if (a == "--no-sync") { sync = false; }
    else if (a == "--bps" && i + 1 < argc) { bps = atof(argv[++i]); }
    else pos.push_back(a);
  }

  if (mode == "file" && pos.size() >= 1) return mode_file(pos[0], seconds, audio, verbose);
  if (mode == "live" && pos.size() >= 1) return mode_live(pos[0], seconds, bps, verbose);
  if (mode == "decode" && pos.size() >= 1)
    return mode_decode(pos[0], seconds, dec.c_str(), path.c_str(), sync);
  if (mode == "synth" && pos.size() >= 3)
    return mode_synth(atoi(pos[0].c_str()), atoi(pos[1].c_str()), atoi(pos[2].c_str()), seconds, path.c_str());
  usage();
  return 1;
}
