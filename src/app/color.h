#pragma once
// 颜色解析（app 基础设施，任何层可 include；不依赖 nanovg/平台）。
// 全库唯一实现：皮肤 JSON、内置皮肤常量、协议侧背景色都走这里（d562）。
#include <string_view>

namespace fr::color {

// 0..255 的 RGB + 0..1 的 alpha（与 CSS 写法一致）
struct Rgba {
  float r = 0.f;
  float g = 0.f;
  float b = 0.f;
  float a = 1.f;
};

// 支持 "#RRGGBB"（大小写不敏感；多余尾字符忽略）/ "rgb(r,g,b)" / "rgba(r,g,b,a)"。
// 首尾空白容忍。解析失败返回 false，out 不被修改。
bool parse(std::string_view s, Rgba* out);

}  // namespace fr::color
