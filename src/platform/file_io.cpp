#include "platform/file_io.h"

#include <fstream>
#include <sstream>

namespace fr::platform {

bool read_text_file(const std::string& path, std::string* out) {
  if (out == nullptr) return false;
  out->clear();
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  std::ostringstream ss;
  ss << f.rdbuf();
  if (f.bad()) return false;
  *out = ss.str();
  return true;
}

std::string read_text_file_or_empty(const std::string& path) {
  std::string s;
  read_text_file(path, &s);
  return s;
}

}  // namespace fr::platform
