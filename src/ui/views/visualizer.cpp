// d610：音频波纹六型绘制（AUDIO_VISUALIZER_PLAN.md §四）。
// 约束：
//   · 颜色只用 Theme：主色 theme.played、辅色 theme.subText（随皮肤自适应，零字面量色值）；
//   · 几何与时间常数取 theme.layout.viz*（规则 6）；
//   · 只做"看一眼就知道在放音"的低成本画法：每帧 4K 下预算 ≤0.8ms。
#include "ui/views/visualizer.h"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace fr {
namespace ui {

namespace {
inline float lerp(float a, float b, float t) { return a + (b - a) * t; }
inline float clamp01(float v) { return v < 0.f ? 0.f : (v > 1.f ? 1.f : v); }

NVGcolor with_alpha(NVGcolor c, float a) {
  c.a *= clamp01(a);
  return c;
}
}  // namespace

void Visualizer::set_type(VisualizerType t) {
  if (t == type_) return;

  prev_type_ = type_;
  type_ = t;
  fade_ = 0.0f;  // 触发交叉淡入（prev → 新类型）
  fade_t0_ = std::chrono::steady_clock::now();
}

void Visualizer::smooth(const Theme& th, const VisualizerFrame& f, double dt) {
  const float dt_ms = (float)(dt * 1000.0);
  auto step = [&](float target, float cur) {
    const float tau = (target > cur ? th.layout.vizAttackMs : th.layout.vizReleaseMs);
    const float k = tau <= 0.f ? 1.f : std::min(1.f, dt_ms / tau);
    return lerp(cur, target, k);
  };
  peak_ = step(clamp01(f.peak), peak_);
  rms_ = step(clamp01(f.rms * 2.2f), rms_);  // rms 天然小，视觉上放大一档
  for (int i = 0; i < 16; ++i) band_[i] = step(clamp01(f.band[i]), band_[i]);
  // 相位随响度加速（环形扩散、涟漪推进共用）
  phase_ += dt * (0.35 + 1.6 * (double)peak_);
  if (phase_ > 1e6) phase_ = 0.0;

}

void Visualizer::draw(NVGcontext* vg, const Theme& th, float x, float y, float w, float h,
                      const VisualizerFrame& f, double dt) {
  if (type_ == VisualizerType::Off || w <= 1.f || h <= 1.f) return;
  if (dt > 0.25) dt = 0.25;  // 窗口最小化/挂起后的跳帧保护
  smooth(th, f, dt);

  // 交叉淡入按墙钟推进（不依赖调用方 dt 的口径）
  if (fade_ < 1.0f) {
    const double ms = (double)(th.layout.vizCrossfadeMs > 0.f ? th.layout.vizCrossfadeMs : 200.f);
    const double elapsed =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - fade_t0_)
            .count();
    fade_ = (float)std::min(1.0, elapsed / ms);

  }
  const float cx = x + w * 0.5f;
  const float cy = y + h * 0.5f;
  const float s = std::min(w, h);  // 基准短边
  const float base = th.layout.vizOpacityMax;

  // d610：交叉淡入（墙钟计时，见上方 fade_ 推进）。prev 与 current 互补淡入淡出，
  // 完成态（fade_ = 1）prev 不再绘制，避免两型叠加残留。
  if (fade_ < 1.0f && prev_type_ != VisualizerType::Off && prev_type_ != type_) {
    draw_one(vg, th, prev_type_, cx, cy, s, w, h, base * (1.0f - fade_));
  }
  draw_one(vg, th, type_, cx, cy, s, w, h, base * fade_);
}

void Visualizer::draw_one(NVGcontext* vg, const Theme& th, VisualizerType t, float cx, float cy,
                          float s, float w, float h, float alpha) {

  switch (t) {
    case VisualizerType::Rings: draw_rings(vg, th, cx, cy, s, alpha); break;
    case VisualizerType::Bars: draw_bars(vg, th, cx, cy, s, w, h, alpha); break;
    case VisualizerType::Pulse: draw_pulse(vg, th, cx, cy, s, alpha); break;
    case VisualizerType::Dots: draw_dots(vg, th, cx, cy, s, alpha); break;
    case VisualizerType::Ripple: draw_ripple(vg, th, cx, cy, s, alpha); break;
    case VisualizerType::Glow: draw_glow(vg, th, cx, cy, s, alpha); break;
    default: break;
  }
}

// —— 1. 环形脉冲：核心圆 + 随峰值向外扩散的同心环 ——
void Visualizer::draw_rings(NVGcontext* vg, const Theme& th, float cx, float cy, float s,
                            float alpha) {
  const auto& L = th.layout;
  const float core = s * (0.055f + 0.05f * peak_);
  nvgBeginPath(vg);
  nvgCircle(vg, cx, cy, core);
  nvgFillColor(vg, with_alpha(th.played, alpha * (0.20f + 0.30f * rms_)));
  nvgFill(vg);

  nvgStrokeWidth(vg, L.vizRingWidth);
  const int n = std::max(1, L.vizRingCount);
  for (int i = 0; i < n; ++i) {
    const float k = (float)i / (float)n;
    // 每圈一个相位偏移，形成持续向外扩散
    const float grow = std::fmod((float)phase_ * (0.55f + 0.85f * peak_) + k, 1.0f);
    const float r = core + s * 0.42f * grow * (0.55f + 0.65f * peak_);
    const float a = alpha * (1.0f - grow) * (0.18f + 0.5f * band_[i % 4]);
    nvgBeginPath(vg);
    nvgCircle(vg, cx, cy, r);
    nvgStrokeColor(vg, with_alpha(th.played, a));
    nvgStroke(vg);
  }
}

// —— 2. 频谱柱：柱数随窗口宽度自适应（d613），高度 = 频段能量 ——
//   · 目标柱距 vizBarPitch，可用宽度 = min(窗宽 × 0.86, 短边 × 1.6)；
//   · 柱数夹在 [vizBarMinCount, vizBarMaxCount]，窄窗不至于挤成一坨、宽窗/全屏铺得开；
//   · 只有 16 个频段，多出来的柱用相邻频段线性插值，保持"中间低频、两侧高频"的镜像布局。
void Visualizer::draw_bars(NVGcontext* vg, const Theme& th, float cx, float cy, float s, float w,
                           float h, float alpha) {
  const auto& L = th.layout;
  const float usable = std::min(w * 0.86f, s * 1.6f);
  int n = (int)(usable / std::max(6.0f, L.vizBarPitch));
  n = std::max(L.vizBarMinCount, std::min(L.vizBarMaxCount, n));
  const float pitch = usable / (float)n;
  const float bw = std::max(2.0f, pitch - L.vizBarGap);
  const float radius = std::min(L.vizBarRadius, bw * 0.5f);
  const float max_h = std::min(h * 0.36f, s * 0.46f);
  const float half = (float)(n - 1) * 0.5f;
  const float x0 = cx - usable * 0.5f + pitch * 0.5f - bw * 0.5f;

  for (int i = 0; i < n; ++i) {
    // 镜像映射：中心 = 低频段 0，越靠两侧频率越高（0..15 线性插值）
    const float t = std::fabs((float)i - half) / std::max(1.0f, half);
    const float pos = t * 15.0f;
    const int i0 = std::min(15, (int)pos);
    const int i1 = std::min(15, i0 + 1);
    const float v = clamp01(lerp(band_[i0], band_[i1], pos - (float)i0));
    const float hh = max_h * (0.06f + 0.94f * v);
    const float x = x0 + (float)i * pitch;
    const float y = cy - hh * 0.5f;
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x, y, bw, hh, radius);
    nvgFillColor(vg, with_alpha(th.played, alpha * (0.35f + 0.55f * v)));
    nvgFill(vg);
    // 柱顶一点高光
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x, y, bw, std::max(1.5f, bw * 0.35f), radius);
    nvgFillColor(vg, with_alpha(th.subText, alpha * 0.30f * v));
    nvgFill(vg);
  }
}

// —— 3. 呼吸圆：单个大圆随响度缩放 + 一圈柔光 ——
void Visualizer::draw_pulse(NVGcontext* vg, const Theme& th, float cx, float cy, float s,
                            float alpha) {
  const auto& L = th.layout;
  const float base_r = s * 0.20f;
  const float r = base_r * (1.0f + (L.vizPulseScaleMax - 1.0f) * rms_);
  // 柔光（三圈递减，不引入发光滤镜）
  for (int i = 3; i >= 1; --i) {
    nvgBeginPath(vg);
    nvgCircle(vg, cx, cy, r * (1.0f + 0.22f * (float)i));
    nvgFillColor(vg, with_alpha(th.subText, alpha * 0.05f * (float)(4 - i) * (0.3f + rms_)));
    nvgFill(vg);
  }
  nvgBeginPath(vg);
  nvgCircle(vg, cx, cy, r);
  nvgFillColor(vg, with_alpha(th.played, alpha * (0.10f + 0.20f * rms_)));
  nvgFill(vg);
  nvgBeginPath(vg);
  nvgCircle(vg, cx, cy, r);
  nvgStrokeWidth(vg, L.vizRingWidth);
  nvgStrokeColor(vg, with_alpha(th.played, alpha * (0.45f + 0.35f * peak_)));
  nvgStroke(vg);
}

// —— 4. 点阵律动：5×3 点阵按频段放大/点亮 ——
void Visualizer::draw_dots(NVGcontext* vg, const Theme& th, float cx, float cy, float s,
                           float alpha) {
  const auto& L = th.layout;
  const int cols = 5;
  const int rows = std::max(1, L.vizDotRows);
  const float gap = L.vizDotGap;
  const float r0 = L.vizDotRadius;
  const float sx = (float)(cols - 1) * gap;
  const float sy = (float)(rows - 1) * gap;
  for (int ry = 0; ry < rows; ++ry) {
    for (int cx_i = 0; cx_i < cols; ++cx_i) {
      const int idx = (ry * cols + cx_i) % 16;
      const float v = clamp01(band_[idx]);
      const float r = r0 * (0.65f + 1.15f * v);
      const float px = cx - sx * 0.5f + (float)cx_i * gap;
      const float py = cy - sy * 0.5f + (float)ry * gap;
      nvgBeginPath(vg);
      nvgCircle(vg, px, py, r);
      nvgFillColor(vg, with_alpha(th.played, alpha * (0.18f + 0.62f * v)));
      nvgFill(vg);
    }
  }
  // 底部一条律动横线（给静音段一个"在放音"的静态基线）
  const float line_w = s * 0.34f * (0.3f + 0.7f * rms_);
  nvgBeginPath(vg);
  nvgRoundedRect(vg, cx - line_w * 0.5f, cy + sy * 0.5f + gap * 0.6f, line_w,
                 std::max(1.5f, r0 * 0.7f), r0);
  nvgFillColor(vg, with_alpha(th.subText, alpha * (0.25f + 0.35f * peak_)));
  nvgFill(vg);
}

// —— 5. 网格涟漪：网格线被低频峰值触发横向/纵向位移 ——
void Visualizer::draw_ripple(NVGcontext* vg, const Theme& th, float cx, float cy, float s,
                             float alpha) {
  const auto& L = th.layout;
  const float sp = std::max(8.0f, L.vizRippleSpacing);
  const float amp = L.vizRippleAmp * (0.15f + 0.85f * peak_);
  const float half = s * 0.44f;
  const int lines = std::max(2, (int)(half * 2.0f / sp));
  const float start = -half;
  nvgStrokeWidth(vg, 1.0f);
  for (int i = 0; i <= lines; ++i) {
    const float p = start + (float)i * sp;
    // 每条线的位移由"到中心的距离 + 相位"决定，形成向外推进的波纹
    const float d = std::fabs(p) / half;
    const float wave = (float)(std::sin((double)(d * 6.0f) - phase_ * 2.2) * (double)amp * (1.0 - (double)d * 0.6));
    // 竖线
    nvgBeginPath(vg);
    nvgMoveTo(vg, cx + p + wave * 0.5f, cy - half);
    nvgLineTo(vg, cx + p - wave * 0.5f, cy + half);
    nvgStrokeColor(vg, with_alpha(th.subText, alpha * (0.10f + 0.25f * band_[i % 16])));
    nvgStroke(vg);
    // 横线
    nvgBeginPath(vg);
    nvgMoveTo(vg, cx - half, cy + p + wave * 0.5f);
    nvgLineTo(vg, cx + half, cy + p - wave * 0.5f);
    nvgStrokeColor(vg, with_alpha(th.subText, alpha * (0.08f + 0.20f * band_[(i + 7) % 16])));
    nvgStroke(vg);
  }
}

// —— 6. 舞台光晕：中心径向光晕，半径/透明度随低频（无几何元素） ——
void Visualizer::draw_glow(NVGcontext* vg, const Theme& th, float cx, float cy, float s,
                           float alpha) {
  const auto& L = th.layout;
  const float low = clamp01((band_[0] + band_[1] + band_[2]) / 3.0f);
  const float r = s * L.vizGlowRadiusMax * (0.45f + 0.55f * low);
  NVGpaint p = nvgRadialGradient(vg, cx, cy, r * 0.05f, r,
                                 with_alpha(th.played, alpha * (0.18f + 0.28f * low)),
                                 with_alpha(th.played, 0.0f));
  nvgBeginPath(vg);
  nvgCircle(vg, cx, cy, r);
  nvgFillPaint(vg, p);
  nvgFill(vg);
  // 中心一点实心，避免静音时整块"什么都没画"
  nvgBeginPath(vg);
  nvgCircle(vg, cx, cy, s * (0.012f + 0.02f * rms_));
  nvgFillColor(vg, with_alpha(th.played, alpha * (0.25f + 0.35f * rms_)));
  nvgFill(vg);
}

}  // namespace ui
}  // namespace fr
