#include "app/color.h"

#include <cstdio>
#include <string>

namespace fr::color {

namespace {

int hex_digit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

bool starts_with(std::string_view s, std::string_view p) {
  return s.size() >= p.size() && s.substr(0, p.size()) == p;
}

}  // namespace

bool parse(std::string_view s, Rgba* out) {
  if (!out) return false;
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' ||
                        s.back() == '\n'))
    s.remove_suffix(1);
  if (s.empty()) return false;

  if (s.front() == '#') {
    if (s.size() < 7) return false;
    unsigned v = 0;
    for (int i = 1; i <= 6; ++i) {
      const int h = hex_digit(s[i]);
      if (h < 0) return false;
      v = (v << 4) | (unsigned)h;
    }
    out->r = float((v >> 16) & 0xff);
    out->g = float((v >> 8) & 0xff);
    out->b = float(v & 0xff);
    out->a = 1.f;
    return true;
  }

  // std::sscanf 需要 NUL 结尾：仅在这两条分支上付一次小拷贝
  const std::string z(s);
  if (starts_with(s, "rgba(")) {
    float r = 0, g = 0, b = 0, a = 0;
    if (std::sscanf(z.c_str() + 5, "%f,%f,%f,%f", &r, &g, &b, &a) != 4) return false;
    out->r = r;
    out->g = g;
    out->b = b;
    out->a = a;
    return true;
  }
  if (starts_with(s, "rgb(")) {
    float r = 0, g = 0, b = 0;
    if (std::sscanf(z.c_str() + 4, "%f,%f,%f", &r, &g, &b) != 3) return false;
    out->r = r;
    out->g = g;
    out->b = b;
    out->a = 1.f;
    return true;
  }
  return false;
}

}  // namespace fr::color
