#pragma once
// 剪贴板链接可播性探测（d74 引入，d547 换引擎）：独立 GStreamer 管线「探测态」验证。
//
// 可播放的定义 = **本机管道真能打开**（typefind 成功、建出至少一条轨道、能进
// PAUSED/preroll）——TLS / HLS / DASH / 各种封装全自动覆盖；短视频分享页落地是
// text/html，uridecodebin 打不开 → 天然判死。
//
// 线程模型：内部 worker 线程持有一条临时管线（无任何窗口/音频 sink，不碰 GL、
// 不进 DMR 状态机——探测对协议层完全不可见）。同一时刻至多一个探测在跑，
// 新提交顶掉旧探测（latest-wins）；结果入池，主线程 drain（回调不跨线程直呼）。
// 管线每次探测即用即毁（复用会残留 seek/track 状态，误判可播性）。
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fr {

class UrlProbe {
 public:
  struct Result {
    std::string url;
    bool playable = false;
  };

  UrlProbe() = default;
  ~UrlProbe();
  UrlProbe(const UrlProbe&) = delete;
  UrlProbe& operator=(const UrlProbe&) = delete;

  // 提交探测（latest-wins：顶掉在跑的旧探测）。URL 形式校验由调用方负责。
  void submit(std::string url);

  // 主线程每轮取结果（线程安全）。结果按完成顺序给出。
  void drain_results(std::vector<Result>& out);

  // 停 worker（退出路径调用一次）。
  void shutdown();

 private:
  void run();
  bool probe_one(const std::string& url);  // 阻塞探测（worker 内）

  std::thread thread_;
  bool started_ = false;

  std::mutex mu_;  // 保护以下共享字段
  std::condition_variable cv_;  // submit/shutdown 唤醒 worker（避免 50ms 空转轮询）

  // 以下由 mu_ 保护
  std::deque<std::string> pending_;  // 待探测 URL（仅取最新）
  std::vector<Result> results_;      // 结果池（主线程 drain）
  bool quit_ = false;
  uint64_t gen_ = 0;  // 提交代数（worker 快照比对，防旧结果误报）
};

}  // namespace fr
