#include "player/thumb_preview.h"

#include <chrono>

#include <gst/app/gstappsink.h>
#include <gst/gst.h>

#include "app/log.h"

namespace fr {

namespace {
constexpr GstClockTime kPrerollTimeoutNs = 10ull * GST_SECOND;
constexpr GstClockTime kFrameTimeoutNs = 6ull * GST_SECOND;
constexpr int kThumbWidth = 320;

// appsink 取 sample → jpeg 字节（GStreamer 已编码，直接就是文件内容）
void drain_appsink(GstElement* sink, std::vector<unsigned char>* out) {
  GstSample* s = gst_app_sink_try_pull_sample(GST_APP_SINK(sink), kFrameTimeoutNs);
  if (s == nullptr) return;
  GstBuffer* buf = gst_sample_get_buffer(s);
  GstMapInfo map;
  if (buf != nullptr && gst_buffer_map(buf, &map, GST_MAP_READ)) {
    out->assign(map.data, map.data + map.size);
    gst_buffer_unmap(buf, &map);
  }
  gst_sample_unref(s);
}

// pad-added → 挂到下游链头（decodebin 的 pad 是动态出现的）
void on_pad_added(GstElement* /*src*/, GstPad* pad, gpointer data) {
  auto* head = static_cast<GstElement*>(data);
  GstPad* sp = gst_element_get_static_pad(head, "sink");
  if (sp != nullptr) {
    if (!GST_PAD_IS_LINKED(sp)) gst_pad_link(pad, sp);
    gst_object_unref(sp);
  }
}
}  // namespace

bool ThumbPreview::init() {
  gst_init(nullptr, nullptr);
  started_ = true;
  th_ = std::thread([this] { worker_loop(); });
  return true;
}

void ThumbPreview::shutdown() {
  {
    std::lock_guard<std::mutex> lk(req_mu_);
    quit_.store(true, std::memory_order_release);
  }
  cv_.notify_all();
  if (th_.joinable()) th_.join();
  started_ = false;
}

void ThumbPreview::request(double pos, const std::string& uri) {
  if (!started_ || uri.empty() || pos < 0) return;
  {
    std::lock_guard<std::mutex> lk(req_mu_);
    req_pos_ = pos;
    req_uri_ = uri;
    has_req_ = true;
  }
  cv_.notify_one();
}

ThumbFrame ThumbPreview::latest() {
  std::lock_guard<std::mutex> lk(res_mu_);
  return res_;
}

void ThumbPreview::publish(double pos, std::vector<unsigned char>&& bytes) {
  if (bytes.empty()) return;
  std::lock_guard<std::mutex> lk(res_mu_);
  res_.seq = pub_seq_.load(std::memory_order_relaxed) + 1;
  res_.pos = pos;
  res_.bytes = std::move(bytes);
  pub_seq_.store(res_.seq, std::memory_order_release);
}

void ThumbPreview::worker_loop() {
  for (;;) {
    std::string uri;
    double pos = -1;
    {
      std::unique_lock<std::mutex> lk(req_mu_);
      cv_.wait_for(lk, std::chrono::milliseconds(200),
                   [this] { return has_req_ || quit_.load(std::memory_order_acquire); });
      if (quit_.load(std::memory_order_acquire)) return;
      if (!has_req_) continue;
      uri = req_uri_;
      pos = req_pos_;
      has_req_ = false;  // 消费掉：拖拽期间旧请求自然被覆盖
    }
    std::vector<unsigned char> jpg;
    if (grab(uri, pos, &jpg)) publish(pos, std::move(jpg));
  }
}

bool ThumbPreview::grab(const std::string& uri, double pos, std::vector<unsigned char>* jpg_out) {
  GstElement* pipe = gst_pipeline_new("thumb");
  GstElement* src = gst_element_factory_make("uridecodebin", nullptr);
  GstElement* conv = gst_element_factory_make("videoconvert", nullptr);
  GstElement* scale = gst_element_factory_make("videoscale", nullptr);
  GstElement* capsf = gst_element_factory_make("capsfilter", nullptr);
  GstElement* enc = gst_element_factory_make("jpegenc", nullptr);
  GstElement* sink = gst_element_factory_make("appsink", nullptr);
  if (pipe == nullptr || src == nullptr || conv == nullptr || scale == nullptr ||
      capsf == nullptr || enc == nullptr || sink == nullptr) {
    if (pipe != nullptr) gst_object_unref(pipe);
    return false;
  }
  GstCaps* caps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "I420", "width",
                                      G_TYPE_INT, kThumbWidth, nullptr);
  g_object_set(capsf, "caps", caps, nullptr);
  gst_caps_unref(caps);
  g_object_set(sink, "max-buffers", 1, "drop", TRUE, "sync", FALSE, nullptr);
  g_object_set(src, "uri", uri.c_str(), nullptr);

  gst_bin_add_many(GST_BIN(pipe), src, conv, scale, capsf, enc, sink, nullptr);
  if (!gst_element_link_many(conv, scale, capsf, enc, sink, nullptr)) {
    gst_object_unref(pipe);
    return false;
  }
  g_signal_connect(src, "pad-added", G_CALLBACK(on_pad_added), conv);

  bool ok = false;
  GstBus* bus = gst_element_get_bus(pipe);
  if (gst_element_set_state(pipe, GST_STATE_PAUSED) != GST_STATE_CHANGE_FAILURE) {
    GstMessage* m = gst_bus_timed_pop_filtered(
        bus, kPrerollTimeoutNs,
        static_cast<GstMessageType>(GST_MESSAGE_ASYNC_DONE | GST_MESSAGE_ERROR));
    const bool ready = (m != nullptr && GST_MESSAGE_TYPE(m) == GST_MESSAGE_ASYNC_DONE);
    if (m != nullptr) gst_message_unref(m);
    if (ready) {
      const gint64 t = static_cast<gint64>(pos * GST_SECOND);
      gst_element_seek_simple(pipe, GST_FORMAT_TIME,
                              static_cast<GstSeekFlags>(GST_SEEK_FLAG_FLUSH |
                                                        GST_SEEK_FLAG_ACCURATE),
                              t);
      if (gst_element_set_state(pipe, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE) {
        drain_appsink(sink, jpg_out);
        ok = !jpg_out->empty();
      }
    }
  }
  gst_object_unref(bus);
  gst_element_set_state(pipe, GST_STATE_NULL);
  gst_object_unref(pipe);
  return ok;
}

}  // namespace fr
