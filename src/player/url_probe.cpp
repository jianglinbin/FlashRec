#include "player/url_probe.h"

#include <gst/gst.h>

#include "app/log.h"

// GStreamer 时代的探测引擎：一条 uridecodebin → fakesink 的静默管线，
// 只要它能从 PLAYING 走到 ASYNC_DONE（preroll 成功）且建出至少一条轨道，
// 就判"本机可播"。不发音频、不出画面、不碰 GL —— 与主播放完全隔离。
namespace fr {

namespace {
// 探测上限：HLS 主/媒体 playlist 慢源留足余量；超时判不可播（静默，不打扰）。
constexpr GstClockTime kProbeTimeoutNs = 12ull * GST_SECOND;
}  // namespace

UrlProbe::~UrlProbe() { shutdown(); }

void UrlProbe::submit(std::string url) {
  {
    std::lock_guard<std::mutex> lk(mu_);
    pending_.clear();  // latest-wins：旧探测作废（worker 比对 gen 自行放弃）
    pending_.push_back(std::move(url));
    ++gen_;
    if (!started_) {
      started_ = true;
      thread_ = std::thread([this] { run(); });
    }
  }
  cv_.notify_one();
}

void UrlProbe::drain_results(std::vector<Result>& out) {
  std::lock_guard<std::mutex> lk(mu_);
  out.swap(results_);
}

void UrlProbe::shutdown() {
  {
    std::lock_guard<std::mutex> lk(mu_);
    quit_ = true;
    pending_.clear();
  }
  cv_.notify_all();
  if (thread_.joinable()) thread_.join();
  started_ = false;
}

void UrlProbe::run() {
  gst_init(nullptr, nullptr);
  std::unique_lock<std::mutex> lk(mu_);
  for (;;) {
    cv_.wait(lk, [this] { return quit_ || !pending_.empty(); });
    if (quit_) return;
    std::string url = std::move(pending_.front());
    pending_.clear();
    const uint64_t my_gen = gen_;
    lk.unlock();

    const bool ok = probe_one(url);

    lk.lock();
    if (quit_) return;
    // 期间又提交了新 URL、或本线程已被要求退出 → 结果作废（latest-wins）
    if (my_gen != gen_) continue;
    results_.push_back(Result{url, ok});
    lk.unlock();
    FR_LOG_INFO("[PROBE] {} → {}", ok ? "可播" : "不可播", url);
    lk.lock();
  }
}

bool UrlProbe::probe_one(const std::string& url) {
  // 只用 decodebin + fakesink：不建 sink、不解码，preroll 只做 demux/parse。
  GstElement* pipe = gst_pipeline_new("probe");
  GstElement* src = gst_element_factory_make("uridecodebin", "src");
  GstElement* sink = gst_element_factory_make("fakesink", "sink");
  if (pipe == nullptr || src == nullptr || sink == nullptr) {
    if (pipe != nullptr) gst_object_unref(pipe);
    FR_LOG_ERROR("[PROBE] 缺 uridecodebin/fakesink 插件");
    return false;
  }
  g_object_set(src, "uri", url.c_str(), nullptr);
  g_object_set(sink, "sync", FALSE, "async", FALSE, nullptr);
  gst_bin_add_many(GST_BIN(pipe), src, sink, nullptr);

  // 有 pad 才挂（decodebin 的 pad-added 动态出现）
  g_signal_connect(src, "pad-added",
                   G_CALLBACK(+[](GstElement*, GstPad* pad, gpointer data) {
                     GstElement* sink_el = static_cast<GstElement*>(data);
                     GstPad* sp = gst_element_get_static_pad(sink_el, "sink");
                     if (sp != nullptr) {
                       if (!GST_PAD_IS_LINKED(sp)) gst_pad_link(pad, sp);
                       gst_object_unref(sp);
                     }
                   }),
                   sink);

  // 有 track 才可播：ASYNC_DONE 与 EOS 两条退出路径共用同一判据。
  auto has_tracks = [src] {
    gint ntracks = 0;
    g_object_get(src, "n-tracks", &ntracks, nullptr);
    return ntracks > 0;
  };

  bool ok = false;
  if (gst_element_set_state(pipe, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE) {
    GstBus* bus = gst_element_get_bus(pipe);
    const GstClockTime deadline = gst_util_get_timestamp() + kProbeTimeoutNs;
    GstMessage* msg = nullptr;
    while ((msg = gst_bus_timed_pop_filtered(
                bus, deadline,
                static_cast<GstMessageType>(GST_MESSAGE_ASYNC_DONE | GST_MESSAGE_ERROR |
                                            GST_MESSAGE_EOS | GST_MESSAGE_STATE_CHANGED))) !=
           nullptr) {
      if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ASYNC_DONE) {
        // 走到 preroll/asnyc-done + 至少一条 track = 可播
        ok = has_tracks();
        gst_message_unref(msg);
        break;
      }
      if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
        gchar* dbg = nullptr;
        GError* ge = nullptr;
        gst_message_parse_error(msg, &ge, &dbg);
        FR_LOG_INFO("[PROBE] 失败: {}", ge != nullptr ? ge->message : "?");
        if (ge != nullptr) g_error_free(ge);
        g_free(dbg);
        gst_message_unref(msg);
        break;
      }
      if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS) {
        // 极短视频可能在 ASYNC_DONE 前就 EOS；有 track 也算可播
        ok = has_tracks();
        gst_message_unref(msg);
        break;
      }
      gst_message_unref(msg);
    }
    if (msg == nullptr) FR_LOG_INFO("[PROBE] 超时 {}s", kProbeTimeoutNs / GST_SECOND);
    gst_object_unref(bus);
  }
  gst_element_set_state(pipe, GST_STATE_NULL);
  gst_object_unref(pipe);
  return ok;
}

}  // namespace fr
