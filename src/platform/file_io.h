#pragma once
// 整文件读取（平台基础设施）。此前 config / theme_loader / autostart / main 各写一份
// ifstream+rdbuf / istreambuf_iterator 同构代码，d569 收敛为唯一实现。
// 放在 platform 层而非 app：autostart 等平台模块也要用，而规则 2 禁止 platform → app。
#include <string>

namespace fr::platform {

// 读整文件（二进制，不做换行转换）。成功返回 true 并写 *out；失败返回 false 且清空。
bool read_text_file(const std::string& path, std::string* out);

// 失败返回空串（与"成功但文件为空"不可区分；需要区分时用 bool 版）。
std::string read_text_file_or_empty(const std::string& path);

}  // namespace fr::platform
