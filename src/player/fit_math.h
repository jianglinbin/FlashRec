#pragma once
// 纯几何：舞台 + 视频尺寸 + 填充模式/缩放/平移 → 画面四边形。
// 替代 mpv 的 panscan / keepaspect / video-zoom / video-pan（§5.3）：
// 这些属性消失后，几何只在这里算，合成器照结果画，后端完全不参与。
#include <algorithm>
#include <cmath>

namespace fr {

struct FitInput {
  int stage_w = 0, stage_h = 0;
  int video_w = 0, video_h = 0;
  int mode = 0;  // FitMode：0 Auto / 1 Cover / 2 Contain / 3 Stretch
  double zoom = 0.0;       // 2^z 标度（0 = 100%）
  double pan_x = 0.0, pan_y = 0.0;  // 视口比例（-1..1）
};

struct FitRect {
  float x = 0.f, y = 0.f, w = 0.f, h = 0.f;
};

inline FitRect fit_rect(const FitInput& in) {
  FitRect r;
  if (in.stage_w <= 0 || in.stage_h <= 0 || in.video_w <= 0 || in.video_h <= 0) return r;

  const double sw = (double)in.stage_w, sh = (double)in.stage_h;
  const double vw = (double)in.video_w, vh = (double)in.video_h;

  // Auto：宽高比谁更宽听谁（原 d281 的判决，等价于「源比舞台宽 → cover，否则 contain」）
  int mode = in.mode;
  if (mode == 0) mode = (vw / vh >= sw / sh) ? 1 : 2;

  double scale = 1.0;
  if (mode == 3) {
    // Stretch：非等比铺满（原 keepaspect=no）
    scale = 1.0;
    const double z = std::pow(2.0, in.zoom);
    r.w = (float)(sw * z);
    r.h = (float)(sh * z);
    r.x = (float)((sw - r.w) * 0.5 + in.pan_x * sw * 0.5);
    r.y = (float)((sh - r.h) * 0.5 + in.pan_y * sh * 0.5);
    if (r.w <= 0 || r.h <= 0) return FitRect{};
    return r;
  }

  const double sx = sw / vw, sy = sh / vh;
  scale = (mode == 1) ? std::max(sx, sy) : std::min(sx, sy);
  scale *= std::pow(2.0, in.zoom);

  r.w = (float)(vw * scale);
  r.h = (float)(vh * scale);
  r.x = (float)((sw - r.w) * 0.5 + in.pan_x * sw * 0.5);
  r.y = (float)((sh - r.h) * 0.5 + in.pan_y * sh * 0.5);
  return r;
}

}  // namespace fr
