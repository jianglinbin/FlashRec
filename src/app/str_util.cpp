#include "app/str_util.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace fr {

double parse_hms_seconds(const std::string& s) {
  // 容错：纯秒数 / "MM:SS" / "H:MM:SS" / "H:MM:SS.mmm"；负数或乱码返回 -1
  // 修复：旧实现内层 sscanf("%d:%lf") 无条件重写 m/sec，两冒号时落回外层
  // return 用的是残值 → "0:02:58" 解析成 2s（实测实锤，H:MM:SS 全错）。
  // 改为按冒号个数分流，两段格式互不污染。
  if (s.empty()) return -1.0;
  bool all_num = true;
  for (char c : s)
    if (!(isdigit(static_cast<unsigned char>(c)) || c == '.')) all_num = false;
  if (all_num) return atof(s.c_str());
  const size_t c1 = s.find(':');
  if (c1 == std::string::npos) return -1.0;
  if (s.find(':', c1 + 1) == std::string::npos) {
    // "MM:SS"
    int m = 0;
    double sec = 0;
    if (sscanf(s.c_str(), "%d:%lf", &m, &sec) == 2) return m * 60.0 + sec;
    return -1.0;
  }
  // "H:MM:SS(.mmm)"
  int h = 0, m = 0;
  double sec = 0;
  if (sscanf(s.c_str(), "%d:%d:%lf", &h, &m, &sec) >= 2)
    return h * 3600.0 + m * 60.0 + sec;
  return -1.0;
}

namespace {

// 秒数 → 时分秒三段（四舍五入到秒；负数按 0）。format_hms_* 的唯一实现。
struct HmsParts {
  int h, m, s;
};

HmsParts split_hms(double sec) {
  if (sec < 0) sec = 0;
  const long long total = static_cast<long long>(sec + 0.5);
  return HmsParts{static_cast<int>(total / 3600), static_cast<int>((total % 3600) / 60),
                  static_cast<int>(total % 60)};
}

void format_hms_into(char* buf, std::size_t n, double sec, bool padded) {
  const HmsParts p = split_hms(sec);
  snprintf(buf, n, padded ? "%02d:%02d:%02d" : "%d:%02d:%02d", p.h, p.m, p.s);
}

}  // namespace

std::string format_hms_seconds(double sec) {
  char buf[32];
  format_hms_into(buf, sizeof(buf), sec, false);
  return buf;
}

std::string format_hms_padded(double sec) {
  char buf[32];
  format_hms_into(buf, sizeof(buf), sec, true);
  return buf;
}

const char* format_hms_to(char (&buf)[32], double sec) {
  format_hms_into(buf, sizeof(buf), sec, false);
  return buf;
}

void copy_truncated(char* dst, std::size_t cap, std::string_view src) {
  if (dst == nullptr || cap == 0) return;
  const std::size_t n = src.size() < cap - 1 ? src.size() : cap - 1;
  if (n > 0) std::memcpy(dst, src.data(), n);
  dst[n] = '\0';
}

std::string format_speed(double s) {
  char buf[16];
  // 档位都是 0.25 的整数倍：百分位为 0 → 一位小数（1.0/1.5/2.0），否则两位（0.75/1.25）
  const long long hundredths = llround(s * 100.0);
  if (hundredths % 10 == 0)
    snprintf(buf, sizeof(buf), "%.1fx", (double)hundredths / 100.0);
  else
    snprintf(buf, sizeof(buf), "%.2fx", (double)hundredths / 100.0);
  return buf;
}

std::string uri_without_fragment(const std::string& uri) {
  size_t pos = uri.find("#t=");
  if (pos == std::string::npos) return uri;
  return uri.substr(0, pos);
}

double uri_start_fragment(const std::string& uri) {
  size_t pos = uri.find("#t=");
  if (pos == std::string::npos) return -1.0;
  std::string frag = uri.substr(pos + 3);
  size_t amp = frag.find('&');
  if (amp != std::string::npos) frag = frag.substr(0, amp);
  return parse_hms_seconds(frag);
}

std::string_view trim_view(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' ||
                        s.front() == '\n'))
    s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' ||
                        s.back() == '\n'))
    s.remove_suffix(1);
  return s;
}

std::string trim_copy(std::string_view s) { return std::string(trim_view(s)); }

std::string to_lower_ascii(std::string_view s) {
  std::string out(s);
  for (char& c : out)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  return out;
}

std::string unwrap_cdata(const std::string& s) {
  const std::string_view t = trim_view(s);
  if (t.rfind("<![CDATA[", 0) == 0 && t.size() > 12 && t.compare(t.size() - 3, 3, "]]>") == 0)
    return std::string(trim_view(t.substr(9, t.size() - 12)));
  return std::string(t);
}

std::string xml_unescape(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] != '&') {
      out.push_back(s[i]);
      continue;
    }
    const size_t semi = s.find(';', i + 1);
    if (semi == std::string_view::npos || semi - i > 10) {  // 非实体/超长：原样
      out.push_back('&');
      continue;
    }
    const std::string_view ent = s.substr(i + 1, semi - i - 1);
    if (ent == "amp")
      out.push_back('&');
    else if (ent == "lt")
      out.push_back('<');
    else if (ent == "gt")
      out.push_back('>');
    else if (ent == "quot")
      out.push_back('"');
    else if (ent == "apos" || ent == "#39")
      out.push_back('\'');
    else
      out.append(s.substr(i, semi - i + 1));  // 未知实体原样保留（不吞字符）
    i = semi;
  }
  return out;
}

std::string xml_escape(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 16);
  for (char c : s) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&apos;"; break;
      default: out += c;
    }
  }
  return out;
}

std::string extract_dc_title(const std::string& didl) {
  if (didl.empty()) return {};
  // 容错：&lt;dc:title&gt; 可能是转义或原文两种形态
  for (int pass = 0; pass < 2; ++pass) {
    std::string t = pass == 0 ? didl : xml_unescape(didl);
    size_t p = t.find("<dc:title");
    if (p == std::string::npos) continue;
    size_t gt = t.find('>', p);
    size_t end = t.find("</dc:title>", gt);
    if (gt == std::string::npos || end == std::string::npos) continue;
    std::string inner = t.substr(gt + 1, end - gt - 1);
    return unwrap_cdata(xml_unescape(inner));
  }
  return {};
}

}  // namespace fr
