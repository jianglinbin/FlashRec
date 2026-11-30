#pragma once
// 单调时钟（app 基础设施，任何层可 include）。
// 全库唯一定义（d562）：主线程、渲染线程、播放控制器、GStreamer 后端共用一套，
// 禁止各文件再写一份 static 计时基准。返回值只用于做差，绝对值无业务语义。
#include <chrono>
#include <cstdint>

namespace fr {

// 单调时钟秒（steady_clock 纪元起点）
inline double mono_now() {
  using clock = std::chrono::steady_clock;
  return std::chrono::duration<double>(clock::now().time_since_epoch()).count();
}

// 同一时钟的纳秒值（AirPlay NTP 探针等需要 ns 精度的地方）
inline uint64_t mono_ns() {
  using clock = std::chrono::steady_clock;
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now().time_since_epoch())
          .count());
}

}  // namespace fr
