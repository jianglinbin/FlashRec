#pragma once
// d610：音频波纹可视化（AUDIO_VISUALIZER_PLAN.md）。
// 只在「纯音频会话」的舞台层绘制；颜色/几何全取 Theme token，本文件零字面量色值。
#include <chrono>

#include <nanovg.h>

#include "ui/theme.h"

namespace fr {
namespace ui {

// 与 settings.json player.visualizer 的字符串取值一一对应（0 = off）。
enum class VisualizerType {
  Off = 0,
  Rings = 1,   // 环形脉冲
  Bars = 2,    // 频谱柱
  Pulse = 3,   // 呼吸圆
  Dots = 4,    // 点阵律动
  Ripple = 5,  // 网格涟漪
  Glow = 6,    // 舞台光晕
};

inline const char* visualizer_key(VisualizerType t) {
  switch (t) {
    case VisualizerType::Rings: return "rings";
    case VisualizerType::Bars: return "bars";
    case VisualizerType::Pulse: return "pulse";
    case VisualizerType::Dots: return "dots";
    case VisualizerType::Ripple: return "ripple";
    case VisualizerType::Glow: return "glow";
    default: return "off";
  }
}

// 播放侧 30Hz 推送的一帧特征（与 BackendEvent::AudioSpectrum 同构，避免 ui 依赖 player）。
struct VisualizerFrame {
  bool valid = false;
  float peak = 0.0f;
  float rms = 0.0f;
  float band[16] = {};
};

// 绘制器：包络平滑、相位与类型交叉淡入都只在这里（渲染线程独占）。
class Visualizer {
 public:
  void set_type(VisualizerType t);
  VisualizerType type() const { return type_; }

  // 每帧调用：dt = 距上一帧秒数。可见性由调用方判断（仅纯音频会话调用）。
  void draw(NVGcontext* vg, const Theme& th, float x, float y, float w, float h,
            const VisualizerFrame& f, double dt);

 private:
  void smooth(const Theme& th, const VisualizerFrame& f, double dt);
  void draw_rings(NVGcontext* vg, const Theme& th, float cx, float cy, float s, float alpha);
  void draw_bars(NVGcontext* vg, const Theme& th, float cx, float cy, float s, float w, float h,
                 float alpha);
  void draw_pulse(NVGcontext* vg, const Theme& th, float cx, float cy, float s, float alpha);
  void draw_dots(NVGcontext* vg, const Theme& th, float cx, float cy, float s, float alpha);
  void draw_ripple(NVGcontext* vg, const Theme& th, float cx, float cy, float s, float alpha);
  void draw_glow(NVGcontext* vg, const Theme& th, float cx, float cy, float s, float alpha);
  void draw_one(NVGcontext* vg, const Theme& th, VisualizerType t, float cx, float cy, float s,
                float w, float h, float alpha);

  VisualizerType type_ = VisualizerType::Rings;
  VisualizerType prev_type_ = VisualizerType::Rings;
  float fade_ = 1.0f;  // 0 → 1：新类型淡入进度（墙钟推进，见 .cpp）
  std::chrono::steady_clock::time_point fade_t0_{};
  float peak_ = 0.0f;
  float rms_ = 0.0f;
  float band_[16] = {};
  double phase_ = 0.0;
};

}  // namespace ui
}  // namespace fr
