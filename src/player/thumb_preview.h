#pragma once
// 缩略图预览（d43 引入，d547 换引擎）：GStreamer 后台 worker（AGENTS.md 规则 1/4：
// 媒体 API 只在 player 层）。
//
// 用途：悬停/拖拽进度条时在浮层里显示目标位置的画面（IINA 式预览）。
// 管线：主线程 request(pos, uri) → worker（latest-wins，只处理最新请求）→
//   建一条「uridecodebin → videoconvert → videoscale → jpegenc → appsink」的
//   临时管线 → preroll 后 seek 到目标秒 → 取一帧 → jpeg 字节入结果槽（seq 递增）。
// 渲染线程经 latest() 取字节，nvgCreateImageMem 建 nanovg 图像（seq 变化才重建）。
//
// 为什么走 jpeg 字节而不是纹理：worker 线程没有 GL 上下文，渲染 API 用不了；
// jpeg 是"跨线程传一张图"最省内存的形式，且与主播放（GstGL 零拷贝）完全隔离，
// 不会争用主实例的解码器/时钟。
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fr {

struct ThumbFrame {
  uint64_t seq = 0;                  // 结果代数；0 = 从未产出
  double pos = -1;                   // 该帧对应的绝对秒
  std::vector<unsigned char> bytes;  // jpg 文件字节（可直接喂 nvgCreateImageMem）
};

class ThumbPreview {
 public:
  // d569：原 outdir 参数与 outdir_ 字段在 GStreamer 版（帧全在内存）后已成死代码，删除。
  bool init();
  void shutdown();  // 先停 worker 再销毁管线（顺序不可反）

  // 主线程：请求某绝对秒的缩略图。worker 只保留最新请求（拖拽中高频调用安全）。
  void request(double pos, const std::string& uri);
  bool ready() const { return started_; }

  // 渲染线程：取最新结果（拷贝；从未产出时 seq == 0）。
  // d52：先 latest_seq() 廉价查代数，变化了才调本函数 —— 结果槽是 jpg 全量字节
  //（可达 100KB+），以前每个 wake（含静默跳帧）都 mutex+深拷贝一遍是白吃。
  ThumbFrame latest();
  uint64_t latest_seq() const { return pub_seq_.load(std::memory_order_acquire); }

 private:
  void worker_loop();
  bool grab(const std::string& uri, double pos, std::vector<unsigned char>* jpg_out);
  void publish(double pos, std::vector<unsigned char>&& bytes);

  std::thread th_;
  std::atomic<bool> quit_{false};
  bool started_ = false;

  // —— 请求槽（latest-wins；写方 = 主线程，读方 = worker）——
  std::mutex req_mu_;
  std::condition_variable cv_;
  bool has_req_ = false;
  double req_pos_ = -1;
  std::string req_uri_;

  // —— 结果槽（写方 = worker，读方 = 渲染线程）——
  std::mutex res_mu_;
  ThumbFrame res_;
  std::atomic<uint64_t> pub_seq_{0};  // d52：res_ 代数的镜像

  // —— worker 私有 ——
  std::string cur_uri_;  // 已加载的 URI（空 = 未加载）
};

}  // namespace fr
