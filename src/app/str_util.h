#pragma once
// 轻量工具（app 基础设施，任何层可 include；不含第三方依赖）。
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace fr {

// "H:MM:SS" / "MM:SS" / 秒数 → 秒（DMR Seek 目标与 #t= fragment 共用，容错解析）
double parse_hms_seconds(const std::string& s);

// 秒 → "H:MM:SS"（**UI 专用**，小时位不补零，保持界面观感）
std::string format_hms_seconds(double sec);

// 秒 → "HH:MM:SS"（**协议专用**：GetPositionInfo/GetMediaInfo 的时长与位置、GENA LastChange）。
// DLNA 对 DMR 要求两位小时；iOS 侧惯用 "HH:mm:ss" 严格解析 ⇒ "0:03:49" 会解析失败，
// "00:03:49" 两种解析器都能吃（SPEC §3-R3，d135）。
std::string format_hms_padded(double sec);

// 栈缓冲版（== format_hms_seconds，零堆分配）：热路径（每帧几何/底栏/OSD）专用。
// 返回 buf 本身，便于直接传给 text()/nvgTextBounds。buf 建议 ≥ 32 字节。
const char* format_hms_to(char (&buf)[32], double sec);

// 固定缓冲拷贝（截断到 cap-1 并补 '\0'）。cap==0 空操作。
void copy_truncated(char* dst, std::size_t cap, std::string_view src);

// 两端空白（空格 \t \r \n）裁剪；返回原串视图（零拷贝）
std::string_view trim_view(std::string_view s);

// 两端空白裁剪后的新串
std::string trim_copy(std::string_view s);

// 仅 ASCII 小写归一化（哈希/标签比较；不碰非 ASCII 字节，无 locale 依赖）。
// d569：release_info 内 3 份 std::transform+std::tolower 的 lambda 折叠到此。
std::string to_lower_ascii(std::string_view s);

// 去掉 URI 的 #t=... 片段（重复 URI 判定按 base 比较）
// 倍速 -> 显示标签（d169）：0.5->"0.5x"、0.75->"0.75x"、1.0->"1.0x"、1.25->"1.25x"
std::string format_speed(double s);

std::string uri_without_fragment(const std::string& uri);

// 提取 #t=xx / #t=hh:mm:ss 片段秒数；无片段返回 -1
double uri_start_fragment(const std::string& uri);

// 从 DIDL-Lite 提取 dc:title（找不到返回空串）
std::string extract_dc_title(const std::string& didl);

// XML 基本反转义（&amp; &lt; &gt; &quot; &apos; &#39;；未知实体原样保留）——SOAP 入参 /
// Atom 解析共用（string_view 入参，调用方可零拷贝切片）。
std::string xml_unescape(std::string_view s);
// XML 基本转义（SOAP 出参侧）
std::string xml_escape(const std::string& s);
// 去掉 CDATA 包裹
std::string unwrap_cdata(const std::string& s);

}  // namespace fr
