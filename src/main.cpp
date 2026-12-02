// FlashRec 入口（app 层：唯一允许编排 dmr/player/ui/platform 的地方，规则 1/2）。
//
// 线程模型（ledger d15）：
//   主线程（消息/状态）—— glfw 事件、输入、DMR 与播放状态机、窗口形态操作。
//   渲染线程（RenderLoop）—— 独占 GL 上下文，跑 GstGL 帧→纹理/FBO→nanovg→swap 全链。
// 拆开的原因：Windows 拖拽窗口边缘时进入系统模态循环，glfwWaitEvents 不返回
// （GLFW 官方 FAQ 3.5 承认此为 Windows 设计使然），单线程下渲染整体停摆，
// 屏幕由 DWM 兜底拉伸 → "缩小正常、放大跟不上"。渲染搬线程后模态循环只能
// 阻塞消息线程，碰不到渲染线程。详见 src/app/render_loop.h 顶部注释。
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>   // d282：看门狗验收钩子（主线程人工卡死）
#include <vector>

// ★包含顺序铁律：log.h（→ spdlog → os-inl.h → windows.h）必须先于 glfw3.h——
// glfw3.h 把 APIENTRY 定义为 __stdcall 且不撤销，后到的 minwindef.h 重定义成
// WINAPI 会产生 C4005 宏重定义警告；windows.h 先到则 glfw3.h 检测已定义直接跳过。
#include "app/log.h"
#include "app/str_util.h"
#include "app/time_util.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include "app/config.h"

// 版本号由 CMake 从 project(VERSION) 下发（见 CMakeLists.txt，d99）。
// 留兜底只为让"绕过 CMake 手编"这种非常规操作仍能编过，不至于卡住排查。
#ifndef FLASHREC_VERSION
#define FLASHREC_VERSION "0.0.0-unknown"
#endif
#include "app/event_bus.h"
#include "app/i18n.h"  // v0.6.2 d362：界面文案多语言
#include "app/theme_loader.h"  // d180：JSON 皮肤加载（M1）
#include "app/render_loop.h"
#include "app/view_state.h"
#include "dmr/dmr_device.h"
#ifdef FR_AIRPLAY
#include "cast/airplay/airplay_source.h"  // v0.6.0：AirPlay 门面（d269 M0 装配）
#endif
#include "platform/net_if.h"   // 多网卡（d110）：启动打印候选接口
#include "platform/net_watch.h"  // ★d510：网络变化被动监听（自愈触发源）
#include "platform/autostart.h"  // d437：托盘「开机启动」
#include "platform/clipboard.h"
#include "platform/console.h"  // 运行时控制台（--console）+ UTF-8（d163）
#include "platform/file_io.h"   // d569：整文件读取唯一实现
#include "platform/keep_awake.h"
#include "platform/paths.h"
#include "platform/crash_dump.h"
#include "platform/single_instance.h"
#include "platform/tray.h"
#include "platform/update_install.h"
#include "platform/window_glfw.h"
#include "player/player_controller.h"
#include "player/thumb_preview.h"
#include "player/url_probe.h"
#include "update/update_service.h"
#include "update/verify.h"  // ★d495：便携换装安装前 zip 哈希复核（main→update 合法方向）
#include "ui/theme.h"
#include "ui/theme_compare.h"  // d180：逐字段自检（M1）
#include "ui/views/update_dialog.h"  // v0.6.4 d460：弹窗按钮语义（键盘 Enter 主操作用）

using namespace fr;

namespace {


// v0.6.2 d364：皮肤显示名（方案 D，KDE .desktop 多语言键模式）。
// 取链：当前语言 name[<后缀>]（en-us→en / zh-cn→zh，键已由 loader 小写归一）
// → name（基础字段）→ 任意非空 name[xx] → id。语言热切换时 apply_language 重建列表。
std::string skin_display_name(const SkinMeta& m) {
  const bool en = i18n::lang() == i18n::Lang::EnUs;
  const char* keys[2] = {en ? "en-us" : "zh-cn", en ? "en" : "zh"};
  for (const char* k : keys) {
    const auto it = m.localized_names.find(k);
    if (it != m.localized_names.end() && !it->second.empty()) return it->second;
  }
  if (!m.name.empty()) return m.name;
  for (const auto& kv : m.localized_names)
    if (!kv.second.empty()) return kv.second;
  return m.id;
}

// d74：从剪贴板文本提取首个 http(s) URL（形式校验只到 scheme 级——「可播」
// 的裁决交给 url_probe 探测，这里不做媒体特征猜测，用户拍板「任意 URL+探测确认」）。
std::string extract_clipboard_url(const std::string& text) {
  if (text.empty() || text.size() > 64 * 1024) return "";
  size_t pos = std::string::npos;
  for (const char* s : {"https://", "http://"}) {
    const size_t p = text.find(s);
    if (p != std::string::npos && (pos == std::string::npos || p < pos)) pos = p;
  }
  if (pos == std::string::npos) return "";
  const size_t scheme_len = text[pos] == 'h' && text.compare(pos, 8, "https://") == 0 ? 8 : 7;
  size_t end = pos + scheme_len;
  for (; end < text.size(); ++end) {
    const unsigned char c = (unsigned char)text[end];
    if (c <= 0x20 || c == '"' || c == '\'' || c == '<' || c == '>' || c == '`' || c == '\\')
      break;
  }
  std::string url = text.substr(pos, end - pos);
  // 句尾标点剥离（"看这个 https://x/a.mp4。"——中文标点非 ASCII 已天然截断）
  while (!url.empty() && std::strchr(".,;:!?)]}>\"'", url.back())) url.pop_back();
  if (url.size() < 11 || url.size() > 2048) return "";  // 短于最短合法 host 串 / 超长
  return url;
}

// —— d146 R4：多屏工具（启动恢复 / cast 管线 / 托盘投屏窗口共用；全主线程）——

// 可用屏收集：monitor_info 内部已做三步可用性判定（在列表 + 模式可取 + 工作区），
// false = 休眠/拔线/禁用，直接跳过。返回收到的条数（≤cap）。
int collect_monitors(MonitorInfo* out, int cap) {
  MonitorInfo raw[16];
  int rn = 0;
  const int total = WindowGLFW::monitor_count();
  for (int i = 0; i < total && rn < 16; ++i)
    if (WindowGLFW::monitor_info(i, &raw[rn])) ++rn;
  // d186：屏电源判定（DDC/CI 尽力而为）。策略：若存在"可判定"的屏（On/Off），
  // 则把"无响应(Unknown)"的屏也当作**已关**排除（本机实测：关屏 → DDC 无响应 ERR31）；
  // 若全部 Unknown（系统/显示器不支持 DDC/CI），则不排除任何屏，保持原行为，避免误迁。
  MonitorPower pw[16];
  bool any_decided = false;
  for (int i = 0; i < rn; ++i) {
    pw[i] = WindowGLFW::monitor_power(raw[i].idx);
    if (pw[i] != MonitorPower::Unknown) any_decided = true;
  }
  int n = 0;
  for (int i = 0; i < rn && n < cap; ++i) {
    if (pw[i] == MonitorPower::Off) continue;
    if (pw[i] == MonitorPower::Unknown && any_decided) continue;
    out[n++] = raw[i];
  }
  return n;
}

// 记忆条目按指纹查找（命中 = 这块屏的摆位记忆）
const MonitorMemory* mem_for(const Config& cfg, const char* fp) {
  for (const auto& m : cfg.ui_window_monitors)
    if (m.fp == fp) return &m;
  return nullptr;
}

// P2 摆位：尺寸先压进目标屏工作区、位置再夹进工作区（跨分辨率恢复先缩再夹）；
// 无记忆 = 默认 0.6×工作区居中。
void apply_placement(WindowGLFW& w, const MonitorInfo& target,
                     const MonitorMemory* mem) {
  if (!mem) {
    const int cw = target.aw * 6 / 10, ch = target.ah * 6 / 10;
    w.set_pos(target.ax + (target.aw - cw) / 2, target.ay + (target.ah - ch) / 2);
    w.set_window_size(cw, ch);
    return;
  }
  int x = mem->x, y = mem->y, cw = mem->w, ch = mem->h;
  if (cw > target.aw) cw = target.aw;
  if (ch > target.ah) ch = target.ah;
  if (x < target.ax) x = target.ax;
  if (y < target.ay) y = target.ay;
  if (x + cw > target.ax + target.aw) x = target.ax + target.aw - cw;
  if (y + ch > target.ay + target.ah) y = target.ay + target.ah - ch;
  w.set_pos(x, y);
  w.set_window_size(cw, ch);
}

// P3 显窗（R3 显窗是无条件的；面板不弹由"不碰 last_input"保证，d36 语义）
void ensure_window_shown(WindowGLFW& w) {
  if (glfwGetWindowAttrib(w.raw(), GLFW_ICONIFIED)) glfwRestoreWindow(w.raw());
  if (!glfwGetWindowAttrib(w.raw(), GLFW_VISIBLE)) w.show_window();
}

// P1 目标屏选择（§4.3 指纹降级链）。cur_idx ≥ 0 且可用 = 就地不动（不打扰）；
// prefer=cursor 走鼠标屏；否则走 last 链：①指纹完全命中 ②分辨率唯一命中
// ③位置包含 ④主屏兜底 → 首块可用屏。
const MonitorInfo* pick_target(const Config& cfg,
                                           const MonitorInfo* mons,
                                           int n, int cur_idx) {
  if (cur_idx >= 0)
    for (int i = 0; i < n; ++i)
      if (mons[i].idx == cur_idx) return &mons[i];
  const MonitorMemory* newest = nullptr;
  for (const auto& m : cfg.ui_window_monitors)
    if (!newest || m.last_used > newest->last_used) newest = &m;
  if (cfg.ui_window_prefer == "cursor") {
    int gx = 0, gy = 0;
    if (WindowGLFW::global_cursor(&gx, &gy))
      for (int i = 0; i < n; ++i)
        if (gx >= mons[i].x && gx < mons[i].x + mons[i].w && gy >= mons[i].y &&
            gy < mons[i].y + mons[i].h)
          return &mons[i];
  } else if (newest) {
    for (int i = 0; i < n; ++i)
      if (mons[i].fp == newest->fp) return &mons[i];  // ①
    if (newest->w > 0) {                              // ②
      const MonitorInfo* hit = nullptr;
      int hits = 0;
      for (int i = 0; i < n; ++i)
        if (mons[i].w == newest->w && mons[i].h == newest->h) {
          hit = &mons[i];
          ++hits;
        }
      if (hits == 1) return hit;
    }
    for (int i = 0; i < n; ++i)                       // ③
      if (newest->x >= mons[i].x && newest->x < mons[i].x + mons[i].w &&
          newest->y >= mons[i].y && newest->y < mons[i].y + mons[i].h)
        return &mons[i];
  }
  for (int i = 0; i < n; ++i)                         // ④
    if (mons[i].primary) return &mons[i];
  return n > 0 ? &mons[0] : nullptr;
}

// P5 记忆写回：窗口中心所在屏的条目更新（无则插入，>4 条淘汰 last_used 最旧，
// §13）→ patch_monitors 整体落盘（键值无变化时内部不写盘）。
void save_window_geometry(Config& cfg, WindowGLFW& w, const std::string& path) {
  MonitorInfo mons[8];
  const int n = collect_monitors(mons, 8);
  const int cur = w.monitor_index_of_window();
  if (cur < 0) return;
  const MonitorInfo* cm = nullptr;
  for (int i = 0; i < n; ++i)
    if (mons[i].idx == cur) cm = &mons[i];
  if (!cm) return;
  int x, y, ww, wh;
  w.pos_size(&x, &y, &ww, &wh);
  const long long t = (long long)mono_now();
  bool updated = false;
  for (auto& m : cfg.ui_window_monitors)
    if (m.fp == cm->fp) {
      m.x = x;
      m.y = y;
      m.w = ww;
      m.h = wh;
      m.maximized = w.maximized();
      m.fullscreen = w.fullscreen();
      m.last_used = t;
      updated = true;
    }
  if (!updated) {
    MonitorMemory m;
    m.fp = cm->fp;
    m.x = x;
    m.y = y;
    m.w = ww;
    m.h = wh;
    m.maximized = w.maximized();
    m.fullscreen = w.fullscreen();
    m.last_used = t;
    if (cfg.ui_window_monitors.size() >= 4) {
      auto it = std::min_element(cfg.ui_window_monitors.begin(),
                                 cfg.ui_window_monitors.end(),
                                 [](const MonitorMemory& a, const MonitorMemory& b) {
                                   return a.last_used < b.last_used;
                                 });
      cfg.ui_window_monitors.erase(it);
    }
    cfg.ui_window_monitors.push_back(std::move(m));
  }
  Config::patch_monitors(path, cfg.ui_window_monitors);
}

}  // namespace

int main(int argc, char** argv) {
  // 控制台策略（d163）：默认无控制台（GUI 子系统）；带 `--console` 才申请一个。
  // 必须在 init_logger 之前，控制台 sink 才能在构造时拿到有效句柄。
  bool want_console = false;
  // ★d497 调试开关：--update-version=<版本串> 把更新检测口径的「当前版本」临时
  // 视作指定值（如 0.6.2），令更新检测对 GitHub 最新版判出升级，用于真机端到端
  // 自动更新演练。仅影响更新检测口径，UI/帮助面板的真实版本不受影响；未传即正常。
  std::string fake_update_version;
  double quit_after_sec = 0;  // ★d523：--quit-after=<sec> 到点走 on_quit_request（E2E 验证退出链路）
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--console") == 0 || std::strcmp(argv[i], "-c") == 0) {
      want_console = true;
    } else if (std::strncmp(argv[i], "--update-version=", 17) == 0) {
      fake_update_version = argv[i] + 17;
    } else if (std::strncmp(argv[i], "--quit-after=", 13) == 0) {
      quit_after_sec = std::atof(argv[i] + 13);
    }
  }
  bool have_console = want_console ? console_open() : console_available();
  if (have_console && !want_console) console_set_utf8();

  paths::init();
  // GStreamer 插件目录（Windows 便携布局）：必须在任何 gst_init 之前注入。
  // 只设 *_1_0 变量，避免污染系统的 GStreamer 安装（开发机两者可共存）。
  if (const std::string gpd = paths::gst_plugin_dir(); !gpd.empty()) {
    paths::set_env("GST_PLUGIN_PATH_1_0", gpd);
    paths::set_env("GST_PLUGIN_SYSTEM_PATH_1_0", gpd);
  }
  // GIO 模块目录同样必须在 gst_init 之前：TLS 后端（gioopenssl.dll）不在默认
  // 搜索路径里的话，souphttpsrc 对 https 源一律 "Internal data stream error"，
  // 手机端 DLNA 推 https 视频时表现为黑屏/连接失败。
  if (const std::string gio = paths::gst_gio_module_dir(); !gio.empty()) {
    paths::set_env("GIO_MODULE_DIR", gio);
    paths::set_env("GIO_EXTRA_MODULES", gio);
  }
  crash_dump::install(paths::log_dir());  // 未处理异常 → minidump（事后定位崩溃模块）
  Config cfg = Config::load(paths::config_file());
  // v0.6.2 d362：UI 语言。"auto"（默认）= 跟随系统界面语言（探测收口在
  // platform/paths，规则 5）；显式值白名单映射在 i18n::init（未知 → 英文回落）。
  i18n::init(cfg.ui_language == "auto" ? paths::system_ui_language()
                                       : cfg.ui_language);
  init_logger(paths::log_dir(), cfg.log_level, have_console);
  FR_LOG_INFO("[APP] FlashRec 启动 v{}（控制台={}）", FLASHREC_VERSION,
              have_console ? "on" : "off");

  // d22：pupnp 全量请求入口日志（miniserver.c 的 fr_http_trace 补丁读此变量）。
  // 默认关闭（settings.json 加 "log.http_entry": true 才开）——每个请求一次
  // fopen/fclose 且无轮转，常开会在大流量轮询下拖慢协议层并撑爆磁盘。
  // 必须在 dmr.start()（UpnpInit）之前设置；关掉时必须清空变量（防止外部环境残留）。
  if (cfg.log_http_entry) {
    const std::string http_trace = paths::log_dir() + "/http_trace.log";
    paths::set_env("FR_HTTP_TRACE_LOG", http_trace);
    FR_LOG_INFO("[APP] HTTP 入口跟踪开启: {}", http_trace);
  } else {
    paths::set_env("FR_HTTP_TRACE_LOG", "");
    FR_LOG_INFO("[APP] HTTP 入口跟踪关闭（settings.json: log.http_entry）");
  }

  // d144：请求原文「收件箱」—— pupnp 收件箱补丁（miniserver.c 的 fr_soap_inbox）读此变量。
  // 与 http_entry 的区别：那条是每请求一行摘要（体积小、可长开），这条是**整段请求原文**
  // （含报文体全文、逐字节、单文件不轮转）。挂点在 dispatch_request 的第一条语句 ⇒
  // 内容早于我方任何内部逻辑落盘，下游"静默 return"吞不掉它。同样必须在 UpnpInit 之前设好。
  // ⚠️ 体积：1Hz 轮询下约 4–5 MB/小时，取证完就关（settings.json: log.soap_inbox = false）。
  if (cfg.log_soap_inbox) {
    const std::string soap_inbox = paths::log_dir() + "/soap_inbox.log";
    paths::set_env("FR_SOAP_INBOX_LOG", soap_inbox);
    FR_LOG_INFO("[APP] SOAP 收件箱开启: {}", soap_inbox);
  } else {
    paths::set_env("FR_SOAP_INBOX_LOG", "");
    FR_LOG_INFO("[APP] SOAP 收件箱关闭（settings.json: log.soap_inbox）");
  }

  // d603：AirPlay 请求原文收件箱（cmake/airplay_inbox.cmake 的 UxPlay httpd 锚点补丁读此变量）。
  // 与 SOAP 收件箱同一窗口、同一开关语义；补丁只在 -DFR_AIRPLAY_INBOX=ON 的构建里存在，
  // 未打补丁时设了也没人读（空转，无副作用）。
  if (cfg.log_airplay_inbox) {
    const std::string airplay_inbox = paths::log_dir() + "/airplay_inbox.log";
    paths::set_env("FR_AIRPLAY_INBOX_LOG", airplay_inbox);
    FR_LOG_INFO("[APP] AirPlay 收件箱开启: {}", airplay_inbox);
  } else {
    paths::set_env("FR_AIRPLAY_INBOX_LOG", "");
  }

  if (!single_instance::acquire()) {
    single_instance::raise_existing();
    FR_LOG_WARN("[APP] 已有实例运行，退出");
    shutdown_logger();
    return 0;
  }

  // —— 窗口（主线程；GL 上下文稍后交给渲染线程）——
  WindowGLFW window;
  // d181（M2）：皮肤由 JSON 驱动 —— 启动即从 assets/skins.json 载入 cfg.skin；
  // 失败 / 缺 id 一律回落编译期默认（Theme::make_default），保证首帧必有可用皮肤。
  Theme theme = Theme::make_default();
  std::vector<NamedTheme> skin_pack;
  std::vector<std::string> skin_warns;
  std::string skin_err;
  const std::string user_skins_dir = paths::app_data_dir() + "/skins";  // d183：用户皮肤目录
  const bool skin_ok = load_all_skins(paths::asset_file("skins.json"), user_skins_dir,
                                      Theme::make_default(), &skin_pack, &skin_warns, &skin_err);
  bool skin_found = false;
  if (skin_ok) {
    for (const auto& s : skin_pack)
      if (s.meta.id == cfg.skin) {
        theme = s.theme;
        skin_found = true;
        break;
      }
    if (!skin_found) FR_LOG_WARN("[SKIN] 皮肤 {} 不在包内，回落默认", cfg.skin);
    for (const auto& w : skin_warns) FR_LOG_WARN("[SKIN] {}", w);
  } else {
    FR_LOG_ERROR("[SKIN] 皮肤包加载失败：{}（回落默认）", skin_err);
  }
  FR_LOG_INFO("[SKIN] 当前皮肤 = {}（来源={}）", cfg.skin, skin_found ? "json" : "builtin");
  // d180（M1）：自检开关 —— 校验 JSON 结果与内置 6 套逐字段一致。
  if (std::getenv("FR_SKIN_SELFCHECK") && skin_ok) {
    int ok = 0, bad = 0;
    for (const auto& s : skin_pack) {
      bool builtin = false;
      for (int i = 0; i < Theme::kSkinCount; i++)
        if (s.meta.id == Theme::kSkinIds[i]) builtin = true;
      if (!builtin) continue;  // 用户皮肤不参与内置一致性自检
      const char* d = theme_first_diff(s.theme, Theme::get(s.meta.id));
      if (d) {
        ++bad;
        FR_LOG_WARN("[SKIN] 自检 {} 与内置不一致：{}", s.meta.id, d);
      } else {
        ++ok;
      }
    }
    FR_LOG_WARN("[SKIN] 自检汇总：一致 {} / 不一致 {}（共 {}）", ok, bad, (int)skin_pack.size());
  }
  if (!window.create(theme.layout.winW, theme.layout.winH, cfg.friendly_name.c_str())) {
    FR_LOG_ERROR("[APP] 窗口初始化失败，退出");
    shutdown_logger();
    return 1;
  }
  // v0.6.4 d459：自动更新服务 —— 唯一工作线程，启动后 startup_delay_sec 首查、
  // 此后每 check_interval_hours 一次；网络/哈希/写盘全在该线程，主线程只取快照。
  // ★d497：--update-version=<版本串> 启动参数生效时打 warning（d498 改参：环境
  // 变量方案退役——启动参数不依赖会话环境传播，SSH/桌面/快捷键三种拉起方式行为一致）。
  std::string updater_version =
      fake_update_version.empty() ? std::string(FLASHREC_VERSION) : fake_update_version;
  if (!fake_update_version.empty())
    FR_LOG_WARN("[UPD] 调试开关生效：当前版本视作 {}（--update-version）", updater_version);
  if (quit_after_sec > 0)
    FR_LOG_WARN("[APP] 调试开关生效：{}s 后自动退出（--quit-after，走 on_quit_request 全链）",
                quit_after_sec);
  fr::update::UpdateService updater;
  updater.start(cfg.update, updater_version, paths::config_file());
  // d83：托盘模式下启动即隐窗。先隐再跑播放后端/DMR 初始化（全程不闪现）；
  // 若托盘装载失败，后面恢复显示。渲染循环对隐藏窗口照常工作。
  // d91：全部显隐一律走 window.hide_window()/show_window() 包装 —— 它们负责
  // 与渲染线程的交换闸门握手，直接调 glfwHideWindow 会踩 Wayland 竞态（见 ledger d91）。
  // v0.6.1 d342：启动即应用持久化的窗口置顶（ui.always_on_top；Wayland 下
  // GLFW_FLOATING 可能是 no-op，行为以真机为准，见 d342 验收项）。
  window.set_floating(cfg.ui_always_on_top);
  window.hide_window();

  // d146 R4：启动恢复窗口几何 —— 最新记忆条目的指纹命中当前某块可用屏才恢复
  //（尺寸变了走夹取；没命中保持 create() 的默认居中）。在隐窗后做，不改变
  // "启动即隐窗"的托盘语义；无记忆 = 什么都不动。
  {
    MonitorInfo ms[8];
    const int n = collect_monitors(ms, 8);
    {  // d186：打印各屏电源判定，便于核对"关屏是否被排除"
      const int total = WindowGLFW::monitor_count();
      std::string sb;
      for (int i = 0; i < total; ++i) {
        const MonitorPower p = WindowGLFW::monitor_power(i);
        const char* s = p == MonitorPower::On ? "on"
                        : p == MonitorPower::Off ? "off" : "unknown";
        char b[48];
        std::snprintf(b, sizeof(b), " %d:%s", i, s);
        sb += b;
      }
      FR_LOG_INFO("[APP] 屏幕电源判定：{} → 可用 {} 块", sb.c_str(), n);
      spdlog::default_logger()->flush();  // 该行在启动早期，显式 flush 便于取证
    }
    const MonitorMemory* newest = nullptr;
    for (const auto& m : cfg.ui_window_monitors)
      if (!newest || m.last_used > newest->last_used) newest = &m;
    if (newest)
      for (int i = 0; i < n; ++i)
        if (ms[i].fp == newest->fp) {
          apply_placement(window, ms[i], newest);
          break;
        }
  }

  // —— 播放 + DMR（主线程持有状态机）——
  EventBus bus;
  // ★d581：把"投递即唤醒"接到窗口事件循环。libupnp / UxPlay 的 lib 回调线程
  //   调用 publish_dmr / publish_airplay 后立刻 glfwPostEmptyEvent，主循环的
  //   glfwWaitEventsTimeout（空闲 50ms）当场返回，命令当轮就执行 ——
  //   投屏"手机点下去 → 首帧上屏"这一段里不再有最多 50ms 的白等。
  //   主循环停止后回调仍在（进程收尾期），glfwPostEmptyEvent 在 GLFW 终止后不再被调
  //   （stop 在窗口销毁前完成），故无需注销。
  bus.set_wake_cb([] { glfwPostEmptyEvent(); });
  PlayerController player(bus, cfg);
  if (!player.init()) {
    FR_LOG_ERROR("[APP] 播放后端初始化失败（继续运行，投屏不可用）");
  }
  // ★d425：画面填充模式（player.fit_mode 持久偏好，默认自动）。d427：皮肤不再
  //   参与填充 —— 原 d184 的 set_panscan(stageCover) 路径退役（FIT_MODE_PLAN §三.7）。
  player.set_fit_mode(cfg.player_fit_mode);
  // d196：留边底色 = 皮肤 stageBg（contain 时 letterbox 用舞台底色，不是死黑）
  auto stage_bg_rgb = [](const NVGcolor& c) {
    char b[8];
    auto q = [](float v) { int x = (int)(v * 255.0f + 0.5f); return x < 0 ? 0 : (x > 255 ? 255 : x); };
    std::snprintf(b, sizeof(b), "#%02x%02x%02x", q(c.r), q(c.g), q(c.b));
    return std::string(b);
  };
  player.set_background_color(stage_bg_rgb(theme.stageBg));
  // d163：恢复持久化的音量/静音 —— 上次调好的音量跨重启保留。bilibili 投屏开始
  // 在 Play 后 ~1.5s 才推 SetVolume，恢复缺位的窗口期就是"默认 100 最响很炸"的那段。
  if (cfg.player_volume != 100 || cfg.player_muted) {
    DmrCommand vc;
    vc.type = DmrCommand::Type::SetVolume;
    vc.volume = cfg.player_volume;
    player.on_command(vc);  // req#0：本地恢复（与 UI 操作同口径）
    if (cfg.player_muted) {
      DmrCommand mc;
      mc.type = DmrCommand::Type::SetMute;
      mc.mute = true;
      player.on_command(mc);
    }
    FR_LOG_INFO("[APP] 音量恢复 {}{}（settings.json: player.*）", cfg.player_volume,
                cfg.player_muted ? " 静音" : "");
  }
  // d169：恢复持久化的倍速（player.speed）。倍速是全局属性，启动设一次即
  // 对后续所有 loadfile 生效（含后端降级重载），无需在文件加载后再补。
  if (cfg.player_speed != 1.0) {
    DmrCommand sc;
    sc.type = DmrCommand::Type::SetSpeed;
    sc.speed = cfg.player_speed;
    player.on_command(sc);
    FR_LOG_INFO("[APP] 倍速恢复 {}x（settings.json: player.speed）", cfg.player_speed);
  }
  DmrDevice dmr(bus, cfg);
#ifdef FR_AIRPLAY
  // d269：AirPlay 门面（失败仅 WARN 不致命，与 dmr.start 同待遇；D6 会话互斥
  // ——两协议常驻监听，任意新投屏无条件接管，以最新投屏为播放内容）
  cast::AirplaySource airplay(bus, cfg, &player);
#endif
  // —— 多网卡（v0.5.0 / d110）：把参与 SSDP/HTTP 的候选接口全列出来 ——
  // 排查「控制点搜不到设备」的第一现场就是「选错了网卡」，此前只能靠猜（本机真被
  // Hyper-V 虚拟交换机抢过）。顺序即选路优先级：物理网卡在前，虚拟/隧道在后；
  // 列表首项是 ALIVE 广播与跨网段兜底用的主接口。必须在 dmr.start() 之前打印，
  // 这样它与紧接着的「协议栈就绪 ip=…」对照着看，一眼能看出 libupnp 原本选的是哪块。
  {
    const int n = fr_net_if_scan();
    FR_LOG_INFO("[APP] 候选网络接口 {} 个（顺序=优先级，主接口={}）", n,
                n > 0 ? fr_net_if_ip(0) : "无");
    for (int i = 0; i < n; ++i) {
      FR_LOG_INFO("[APP]   接口[{}] ip={} mask={} ifindex={} name={}", i,
                  fr_net_if_ip(i) ? fr_net_if_ip(i) : "?",
                  fr_net_if_mask(i) ? fr_net_if_mask(i) : "?",
                  fr_net_if_index(i),
                  fr_net_if_name(i) ? fr_net_if_name(i) : "?");
    }
    if (n == 0) {
      FR_LOG_WARN("[APP] 未枚举到可用 IPv4 接口 —— SSDP/HTTP 退回单接口行为");
    }
  }
  if (!dmr.start()) {
    FR_LOG_WARN("[APP] DMR 启动失败（检查端口占用/防火墙），UI 继续运行");
  }
#ifdef FR_AIRPLAY
  if (!airplay.start()) {
    FR_LOG_WARN("[APP] AirPlay 启动失败（mDNS/端口），DLNA 继续运行");
  }
#endif

  // —— FR_FAKE_LIVE=<Annex-B 文件>：无手机自检直播链（M2 的离线等价物）——
  // 走的是和 AirPlay 完全相同的路径：投一条 SetUri("airplay://live", hint="live")
  // 让状态机进 PLAYING，再按 30fps 把文件里的 AU 推给 MediaSink（= appsrc）。
  // 用来在没有 iPhone 的机器上验证 appsrc→硬解→GL→UI 整链，以及 flush/停止。
  std::atomic<bool> fake_live_run{false};
  std::thread fake_live_thr;
  if (const char* fake_path = std::getenv("FR_FAKE_LIVE"); fake_path && *fake_path) {
    std::string path = fake_path;
    fake_live_run.store(true, std::memory_order_release);
    fake_live_thr = std::thread([&player, &bus, &fake_live_run, path] {
      // 等渲染线程把 GL 交给 GstGL（attach_gl 之后 push 才会建链）
      for (int i = 0; i < 20 && fake_live_run.load(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      std::string raw;
      if (!platform::read_text_file(path, &raw)) {
        FR_LOG_ERROR("[FAKE] 打不开 {}", path);
        return;
      }
      std::vector<uint8_t> bytes(raw.begin(), raw.end());
      // Annex-B → AU 分组：appsrc 声明 alignment=au，一个 buffer 必须是一整帧。
      // 先按起始码切 NAL（记起始码偏移与 nal_unit_type），再按 H.264 的 AU 规则合并：
      // 一帧可由多个 slice NAL 组成（x264enc 默认按线程切 slices），只有
      // first_mb_in_slice == 0（ue(v) 首比特为 1）才代表新图像；VCL 之后遇到
      // AUD(9)/SPS(7)/PPS(8)/SEI(6) 同样开新 AU。
      struct Nal { size_t sc; size_t payload; size_t end; int type; };
      std::vector<Nal> nals;
      size_t sc = std::string::npos;
      size_t payload = 0;
      for (size_t i = 0; i + 3 <= bytes.size(); ++i) {
        if (bytes[i] == 0 && bytes[i + 1] == 0 && bytes[i + 2] == 1) {
          if (sc != std::string::npos)
            nals.push_back({sc, payload, i, bytes[payload] & 0x1f});
          sc = i;
          payload = i + 3;
          if (payload < bytes.size() && bytes[payload] == 0) {  // 4 字节起始码
            ++payload;
            ++i;
          }
        }
      }
      if (sc != std::string::npos && payload < bytes.size())
        nals.push_back({sc, payload, bytes.size(), bytes[payload] & 0x1f});

      std::vector<std::pair<size_t, size_t>> aus;
      size_t au_begin = std::string::npos;
      bool au_has_vcl = false;
      for (const auto& n : nals) {
        const bool vcl = (n.type == 1 || n.type == 5);
        const bool new_pic =
            vcl && n.payload + 1 < bytes.size() && (bytes[n.payload + 1] & 0x80) != 0;
        const bool boundary =
            au_has_vcl &&
            ((vcl && new_pic) || n.type == 6 || n.type == 7 || n.type == 8 || n.type == 9);
        if (boundary) {
          aus.emplace_back(au_begin, n.sc - au_begin);
          au_begin = n.sc;
          au_has_vcl = false;
        }
        if (au_begin == std::string::npos) au_begin = n.sc;
        if (vcl) au_has_vcl = true;
      }
      if (au_begin != std::string::npos) aus.emplace_back(au_begin, bytes.size() - au_begin);
      FR_LOG_INFO("[FAKE] 直播自检：{} 个 NAL → {} 个 AU，{} 字节", nals.size(), aus.size(),
                  bytes.size());

      DmrCommand c;
      c.type = DmrCommand::Type::SetUri;
      c.source = CastSource::AirPlay;
      c.uri = "airplay://live";
      c.load_format = "live";
      c.title = "FAKE LIVE";
      bus.publish_dmr(c);
      // 等状态机把 SetUri 落到 backend（load_uri 建好 live 管线）再推第一帧：
      // 抢在前面 push 会自己建一条管线，随后被 load_uri 的 teardown 拆掉，数据全丢。
      std::this_thread::sleep_for(std::chrono::milliseconds(1200));
      int64_t pts = 0;
      for (const auto& au : aus) {
        if (!fake_live_run.load(std::memory_order_acquire)) break;
        player.push_video(bytes.data() + au.first, au.second, pts, true);
        pts += 33'333'333;
        std::this_thread::sleep_for(std::chrono::milliseconds(33));
      }
      FR_LOG_INFO("[FAKE] 直播自检推流结束（{} 帧）", aus.size());
    });
  }
  keep_awake::set(true);

  // —— 网络自愈（★d510）——
  // 背景：协议栈此前只在启动时碰一次运气，启动时无网（或某网段没起）就永远
  // 起不来。现在三路触发：① 系统事件（net_watch 被动监听）② 60s 低频轮询兜底
  //（watcher 失效/事件遗漏）③ 投屏会话结束补做。统一 2s 防抖 + 接口快照对比，
  // 快照没变不动作（VPN/虚拟网卡抖动不拆栈）；会话中暂缓重建，结束后自动补。
  // 粒度 = 每张网卡的 ip+name 集：任一网段（如 192.168.1.x）后恢复都会被
  // 快照差异捕捉，与「哪张先起」无关。探测走 net_watch_list_interfaces
  //（无副作用）—— fr_net_if_scan 会覆写共享全局列表，pupnp 线程并发读会撕裂。
  auto net_fingerprint = [] {
    auto ifs = platform::net_watch_list_interfaces();
    std::sort(ifs.begin(), ifs.end());
    ifs.erase(std::unique(ifs.begin(), ifs.end()), ifs.end());  // 单网卡多地址行去重
    std::string fp = std::to_string(ifs.size());
    for (const auto& if_pair : ifs) {
      fp += "|";
      fp += if_pair.first;
      fp += ",";
      fp += if_pair.second;
    }
    return fp;
  };
  auto net_rebuild = [&] {
    // 已启动的栈整栈重建（LOCATION/组播绑死旧接口集）；没启动的补启
    //（启动时无网的场景，网络恢复事件正好补上这一脚）。
    const bool dmr_was = dmr.started();
    if (dmr_was) dmr.stop();
    if (dmr.start()) {
      FR_LOG_INFO("[APP] DMR {}（网络自愈）",
                  dmr_was ? "已按新接口集重新上线" : "启动成功（网络恢复）");
    } else {
      FR_LOG_WARN("[APP] DMR {}失败，等待下次网络事件再试", dmr_was ? "重建" : "启动");
    }
#ifdef FR_AIRPLAY
    const bool ap_was = airplay.running();
    if (ap_was) airplay.stop();
    if (airplay.start()) {
      FR_LOG_INFO("[APP] AirPlay {}（网络自愈）",
                  ap_was ? "已按新接口集重新上线" : "启动成功（网络恢复）");
    } else {
      FR_LOG_WARN("[APP] AirPlay {}失败，等待下次网络事件再试", ap_was ? "重建" : "启动");
    }
#endif
  };
  std::string net_fp = net_fingerprint();
  if (platform::net_watch_start()) {
    FR_LOG_INFO("[APP] 网络变化监听已启动（接口快照基线 {} 接口）", net_fp);
  } else {
    FR_LOG_WARN("[APP] 网络变化监听不可用，仅靠 60s 轮询兜底");
  }
  bool net_dirty = false;        // 有未处理的变化（事件/轮询共用一盏灯）
  double net_dirty_at = 0.0;     // 置脏时刻（2s 防抖窗起点）
  double net_poll_at = mono_now() + 60.0;  // 兜底轮询下一次触发时刻
  bool net_pending = false;      // 会话中暂缓的重建（has_session 清零后补做）

  // —— 跨线程通道 + 渲染线程 ——
  ViewStateChannel channel;
  RenderLoop render(window, bus, player, channel, theme);
  render.set_friendly_name(cfg.friendly_name.c_str());
  // d44→d146：show_fps/show_video_fps 为无菜单项的诊断键（决策点 7，settings.json
  // 直开）；show_info = 三合一媒体信息徽章总开关（唯一菜单勾选项）；
  // cast_auto_fullscreen 初值同步给右键菜单勾选态。
  render.set_show_fps(cfg.ui_show_fps);
  render.set_show_video_fps(cfg.ui_show_video_fps);
  render.set_show_info(cfg.ui_show_info);
  render.set_cast_auto_fullscreen(cfg.ui_cast_auto_fullscreen);
  // d610：音频波纹类型初值（settings.json player.visualizer；缺省 1 = 环形脉冲）
  render.set_visualizer(cfg.player_visualizer);
  FR_LOG_INFO("[APP] 音频波纹初值 = {}", cfg.player_visualizer);
  // v0.6.1 d342：窗口置顶勾选初值（渲染线程镜像；窗口侧 set_floating 在 create 后同步）
  render.set_always_on_top(cfg.ui_always_on_top);
  // v0.6.1 d346：窗口缩放档位初值 100%（用户体感默认；会话级，不持久化）
  render.set_zoom(100);
  // d182：皮肤列表交给渲染线程（顶栏 / 右键皮肤弹层）；当前下标 = cfg.skin
  std::vector<std::string> skin_ids, skin_names;
  for (const auto& s : skin_pack) {
    skin_ids.push_back(s.meta.id);
    skin_names.push_back(skin_display_name(s.meta));  // d364：按语言取名
  }
  int cur0 = 0;
  for (int i = 0; i < (int)skin_ids.size(); ++i)
    if (skin_ids[i] == cfg.skin) cur0 = i;
  render.set_skin_list(skin_ids, skin_names, cur0);
  if (cfg.ui_show_fps || cfg.ui_show_video_fps)
    FR_LOG_INFO("[APP] 帧率诊断开启：ui={} video={}", cfg.ui_show_fps, cfg.ui_show_video_fps);
  // 缩略图预览（d27）：worker 出目标帧 jpg → 渲染线程 nvgCreateImageMem 上传。
  // 失败不致命：预览退化为占位框。worker 线程不碰 GL，先于渲染线程启动无碍。
  ThumbPreview thumb;
  // FR_NO_THUMB=1：临时二分开关（排查渲染崩溃用）
  if (!getenv("FR_NO_THUMB") && thumb.init()) {
    render.set_thumb(&thumb);
  } else {
    FR_LOG_WARN("[APP] 缩略图预览初始化失败（悬停进度条无预览图）");
  }
  window.release_context();   // 交出 GL 上下文（GLFW 要求先在旧线程 make null）
  render.start();             // 渲染线程接管：make current → 初始化 GL 资源 → 循环
  // ★d282：主线程卡死看门狗（AppHang 类故障没有异常、没有 dump、日志在卡死瞬间
  //   整齐断掉 —— 2026-09-30 两起真机挂起就是这种"手上什么都没有"的局面）。
  //   判据 = 心跳停滞 + IsHungAppWindow 为真（拖拽窗口那种合法模态循环不误报）。
  crash_dump::start_hang_watchdog(window.native_handle(), 5000);

  // —— d74 剪贴板链接 → 可播性探测 → 提示条（settings.json: clipboard.play）——
  // Win 事件模式（系统级监听，免前台）；Linux/macOS 返回 false → 主循环 1s 轮询。
  UrlProbe url_probe;
  bool clip_event_mode = false;
  bool tray_active = false;  // d81：托盘可用 = 关闭窗口改隐到托盘（DMR 持续在线）
  std::string clip_last_url;          // 最近提交探测的 URL（2s 短窗：同值连发事件吞掉；
                                      //   长期按文本去重会封死「忽略后重贴同一链接」，d74b 改）
  double clip_last_url_at = -1e9;
  std::string clip_last_ok;           // 提示条当前展示的 URL（播放动作取值真值）
  std::string clip_played_url;        // 最近点「播放」的 URL（10 分钟免打扰只对它生效）
  double clip_played_at = -1e9;
  double clip_poll_at = 0;
  auto clip_on_text = [&](const std::string& text) {
    if (text.empty()) return;
    const std::string url = extract_clipboard_url(text);
    if (url.empty()) return;
    const double now = mono_now();
    if (url == clip_last_url && now - clip_last_url_at < 2.0) return;  // 单次复制连发
    clip_last_url = url;
    clip_last_url_at = now;
    if (url == clip_played_url && now - clip_played_at < 600) return;  // 已播过的免打扰
    FR_LOG_INFO("[CLIP] 提交探测 {}", url);
    url_probe.submit(url);
  };
  if (cfg.clipboard_play) {
    clip_event_mode = clipboard::start_listener(window.raw());
    // 事件由 window_glfw 的 wndproc 收 WM_CLIPBOARDUPDATE 后触发本 lambda
    window.on_clipboard_update = [&] { clip_on_text(clipboard::get_text(window.raw())); };
    // d79：启动即检一次剪贴板——复制好的链接不必再复制一遍才出提示
    clip_on_text(clipboard::get_text(window.raw()));
    FR_LOG_INFO("[CLIP] 剪贴板监听已启动（{}）",
                clip_event_mode ? "Win 事件模式" : "1s 轮询模式");
  }

  // —— 输入采集（主线程）——
  ViewInput& in = channel.writable();
  double prev_now = mono_now();
  // 起始时刻即视为"刚有过输入"：ViewInput::last_input 默认 0，而 now 取的是单调时钟
  // （数值很大），若不初始化，idle_sec 一上来就是天文数字 → 播放态 chrome 直接处于
  // 淡出终态，用户投屏后第一眼看到的就是"按钮全无"（d19 修）。
  in.last_input = prev_now;
  in.now = prev_now;

  // 画中画态（无 chrome，点击画面退出）
  bool pip_mode = false;
  // v0.6.1 d350：画面缩放/平移状态（渲染侧，窗口不动）——Ctrl+↑↓/Ctrl+滚轮 ±1%
  //（50–500%，锚点 = 画面中心）；Ctrl+左键拖拽 = 平移画面（手抓画面，查看被裁
  // 部分）。实现 = 后端 zoom / pan（fit_math）（正交于 panscan 填充，
  // d184/d281）——纯渲染属性，DLNA 直链/AirPlay 回流/HLS 三路径统一生效，
  // SOAP/GENA/镜像数据流零感知（协议面结论记 d350 台账）。
  // 会话级：新会话/会话结束重置 100%/零平移（后端 load_uri 已重置属性，main
  // 侧经快照边沿同步——见主循环）。100% 时无可平移内容：Ctrl+左键不进 pan。
  int video_zoom_pct = 100;
  double video_pan_x = 0.0, video_pan_y = 0.0;
  bool pan_drag = false;       // Ctrl+左键拖拽进行中（渲染线程冻结舞台手势）
  float pan_last_x = 0, pan_last_y = 0;
  bool help_open = false;      // F1 帮助面板（主线程镜像；渲染线程 help_open_ 绘制）
  // v0.6.1 d342：窗口置顶 —— 主线程唯一真值（初值 = 持久化配置）。画中画恒置顶
  //（进入时强制 true），但**不再拥有置顶语义**：退出画中画恢复本值而非恒 false
  //（旧行为会把用户手动开的置顶静默吃掉）。切换入口：右键菜单（经 UiPrefChanged
  // 意图）/ 托盘勾选 / Ctrl+T —— 后两者直接走 toggle_always_on_top()。
  bool always_on_top = cfg.ui_always_on_top;
  // 统一执行：窗口置顶 + 渲染侧勾选镜像回推。落盘由各入口自行决定
  //（右键菜单走 UiPrefChanged 分支落盘；托盘/快捷键走下方 toggle_always_on_top）。
  auto apply_always_on_top = [&](bool on) {
    always_on_top = on;
    window.set_floating(on || pip_mode);  // 画中画恒置顶，不被手动关闭覆盖
    render.set_always_on_top(on);
    cfg.ui_always_on_top = on;  // 运行值同步（Config 对象其余字段不动）
  };
  int pip_x = 0, pip_y = 0, pip_w = 0, pip_h = 0;   // 进入前窗口矩形
  constexpr int kPipW = 420, kPipH = 236;           // 16:9 小窗（默认尺寸）
  int pip_last_w = kPipW, pip_last_h = kPipH;       // 本次运行最后一次小窗尺寸（仅内存）
  // 画中画的"单击恢复 vs 按住拖动"判定（d25，用户定的两条规则）：
  //   1. 弹起位置与按下位置相距 > kPipDragPx → 拖动意图（进入 OS 拖拽）；
  //   2. 按下超过 200ms 仍未弹起 → 拖动意图。
  //   都不满足（快速原地按下弹起）→ 恢复窗口。
  bool pip_pressed = false;                          // 左键已按下且尚未判定
  bool pip_drag = false;                             // 已进入 OS 拖拽（本次按下不再恢复）
  double pip_press_t = 0;                            // 按下时刻
  float pip_press_x = 0, pip_press_y = 0;            // 按下位置
  constexpr float kPipDragPx = 6.f;                  // 防抖范围（物理像素，与边缘缩放带同量级）

  // 最大化前的"还原矩形"（d68 §7：最大化态拖标题栏 = 还原并跟手）。
  // 进入最大化那一刻捕获；拖还原跟手时用它定位还原后的窗口。
  int norm_x = 0, norm_y = 0, norm_w = 0, norm_h = 0;

  // —— 统一窗口拖拽状态机（d39：全平台一致，纯 GLFW API）——
  // 移动 = 顶栏空白区/画中画小窗按下拖动；缩放 = 边缘带按下拖动（几何与原
  // WM_NCHITTEST 版一致）。渲染线程降级沿用 resizing_ 标记（缩放中冻结 FBO 重建）。
  bool win_move_drag = false;                        // 移动中（顶栏/画中画小窗）
  // d90：本次移动已交给合成器（Wayland 原生 xdg_toplevel_move）。为 true 时
  // 本地跟手必须整体让位 —— 该后端下 glfwSetWindowPos 是空操作，且与合成器的
  // 抓取抢同一件事。拖拽结束（弹起）时清零。
  bool win_move_system = false;
  bool win_resize_drag = false;                      // 边缘缩放中
  WindowGLFW::WinEdge resize_edge = WindowGLFW::WinEdge::None;
  bool drag_global = false;                          // 锚定方式：true=全局光标（首选）
  int drag_gx0 = 0, drag_gy0 = 0;                    // 按下时全局光标屏幕坐标（锚点）
  float drag_px0 = 0, drag_py0 = 0;                  // 按下时光标的物理屏幕坐标（回退锚点）
  int drag_wx0 = 0, drag_wy0 = 0;                    // 按下时窗口屏幕位置
  int drag_ww0 = 0, drag_wh0 = 0;                    // 按下时窗口尺寸
  constexpr int kWinMinW = 320, kWinMinH = 180;      // 缩放下限
  // 回退锚定：GLFW 光标坐标是相对窗口的——窗口一动基准就变。换算成物理屏幕
  // 坐标（客户区坐标 + 当前窗口位置）。仅当取不到全局光标时用（X11 上窗口
  // 位置异步生效，拖动期间读到旧值会漂移——X11 必须走全局光标路径）。
  auto cursor_phys = [&](double x, double y, int* ox, int* oy) {
    int wx, wy, ww, wh;
    window.pos_size(&wx, &wy, &ww, &wh);
    *ox = int(x) + wx;
    *oy = int(y) + wy;
  };
  // 拖拽锚点（移动与缩放共用一份，d562）：全局光标优先，失败回退物理换算
  auto anchor_drag = [&](int wx, int wy, int ww, int wh) {
    if ((drag_global = WindowGLFW::global_cursor(&drag_gx0, &drag_gy0))) {
      drag_px0 = float(drag_gx0); drag_py0 = float(drag_gy0);
    } else {
      drag_px0 = in.mx + wx; drag_py0 = in.my + wy;
    }
    drag_wx0 = wx; drag_wy0 = wy; drag_ww0 = ww; drag_wh0 = wh;
  };
  auto win_drag_start_move = [&]() {
    if (win_move_system) return;                     // 已交给合成器，勿重复抓取
    // d90：Wayland 下本地跟手无效（协议不允许客户端定位窗口）→ 优先把移动整体
    // 交给合成器。成功即返回，不设锚点不记状态：后续 on_mouse_move 只需让位。
    if (window.begin_system_move(false)) {
      win_move_drag = true;
      win_move_system = true;
      return;
    }
    win_move_drag = true;
    int wx, wy, ww, wh;
    window.pos_size(&wx, &wy, &ww, &wh);
    // 锚点二选一：全局光标（X11 首选，与窗口位置无关）失败则回退物理换算。
    // 全局成功时把 px0/py0 直接覆写为全局值 —— 两条路径共用同一套 dx/dy 数学。
    anchor_drag(wx, wy, ww, wh);
  };
  auto win_drag_start_resize = [&](WindowGLFW::WinEdge e) {
    win_resize_drag = true;
    resize_edge = e;
    int wx, wy, ww, wh;
    window.pos_size(&wx, &wy, &ww, &wh);
    anchor_drag(wx, wy, ww, wh);
    window.set_resizing(true);                       // 渲染线程：缩放中冻结 FBO 重建
  };

  // —— 面板醒睡 + 光标显隐（d36）——
  // 面板唤醒**唯一**来源 = 鼠标移动（带防抖：位移超过 kMouseWakePx 才算有效）。
  // 键盘 / 点击 / 滚轮 / 手机端 DMR 命令（含投屏进入）一律不唤醒面板 ——
  // 动作反馈走 OSD，沉浸画面不被打扰（用户定值）。光标停在底栏热区上时
  // ui 层 hit.any() 仍会强制显示面板（悬停即亮，不受防抖影响）。
  bool chrome_awake = true;              // 面板醒（主线程镜像；ui 层按 last_input 算 fade）
  float wake_ax = 0, wake_ay = 0;        // 转睡时的光标位置（防抖基准点）
  constexpr float kMouseWakePx = 6.f;    // 唤醒防抖阈值（物理像素，与画中画 kPipDragPx 同口径）
  bool mouse_inside = true;              // 光标是否在窗口客户区内（on_mouse_enter 维护）
  bool cursor_hidden = false;            // 当前是否已隐藏光标

  // 任何输入都唤醒渲染线程（保证即时跟手）。
  // ⚠️ 必须 publish()：in 是 channel.writable() 返回的**主线程自有缓冲**，
  // 渲染线程只有经 publish() 才能看到（不 publish 等于输入石沉大海 ——
  // 曾导致"鼠标一动不动的悬停态永不出现、两栏永远停在 idle 淡出态"）。
  auto touch = [&]() {
    in.now = mono_now();
    in.last_input = in.now;
    chrome_awake = true;
    channel.publish();
    render.wake();
  };
  // 仅发布、不当作"用户输入"（键盘/点击/滚轮/DMR 命令不唤醒面板：d36 用户定值）
  auto publish_only = [&]() {
    in.now = mono_now();
    channel.publish();
    render.wake();
  };
  // d47：发布 + 唤醒（渲染线程已改按需睡眠，不再被主循环每 8ms 踢醒 ——
  // 一切改动点必须自行 publish+wake，漏一个 = 渲染线程睡着看不见这个变化）。
  // 所有原先裸调 channel.publish() 的地位一律换成它。
  auto publish_wake = [&]() {
    channel.publish();
    render.wake();
  };

  // —— v0.6.4 d460：自动更新弹窗（主线程是唯一策略层；渲染线程只读 in.update）——
  // 快照 O(1) 复制；网络/哈希/写盘全在 UpdateService 工作线程。这里只做四件事：
  //   1) 快照 → 展示字段映射；2) Ready 何时自动弹（窗口可见、非全屏/画中画/投屏中）；
  //   3) 手动检查的「检查中」即时反馈与结果卡自动收起；4) 按钮/键盘意图 → 服务与平台动作。
  UpdateUi update_ui{};
  fr::update::UpdateSnapshot upd_snap{};  // 最近一次快照（按钮语义/资产路径取值）
  bool upd_manual_wait = false;           // 手动检查进行中（45s 预算由服务保证）
  bool upd_sticky_error = false;          // 安装器启动失败/手动检查超时：错误卡保持到用户处理
  long long upd_manual_seq = -1;          // 发起手动检查时的 check_seq 基线
  double upd_manual_at = 0;               // 手动检查发起时刻（超时兜底）
  double upd_result_at = -1;              // 手动 UpToDate/Skipped 结果卡起始（5s 自动收）
  const platform::InstallShape upd_shape = platform::detect_install_shape();
  FR_LOG_INFO("[UPD] 运行形态 = {}", platform::install_shape_name(upd_shape));

  // 固定缓冲拷贝：与 update_service 的 copy_fixed 同一实现（d569 收敛到 str_util）。
  auto upd_copy = [](char* dst, size_t cap, const char* src) {
    copy_truncated(dst, cap, src != nullptr ? std::string_view(src) : std::string_view());
  };
  auto upd_size_text = [](long long bytes) -> std::string {
    char b[24];
    const double v = (double)std::max<long long>(0, bytes);
    if (bytes >= (1LL << 30))
      std::snprintf(b, sizeof(b), "%.1f GB", v / (double)(1LL << 30));
    else if (bytes >= (1LL << 20))
      std::snprintf(b, sizeof(b), "%.1f MB", v / (double)(1LL << 20));
    else if (bytes >= (1LL << 10))
      std::snprintf(b, sizeof(b), "%.0f KB", v / (double)(1LL << 10));
    else
      std::snprintf(b, sizeof(b), "%.0f B", v);
    return b;
  };
  auto upd_error_text = [](fr::update::UpdateError e) {
    i18n::StrId id = i18n::StrId::UpdErrUnknown;
    switch (e) {
      case fr::update::UpdateError::Network: id = i18n::StrId::UpdErrNetwork; break;
      case fr::update::UpdateError::Verify: id = i18n::StrId::UpdErrVerify; break;
      case fr::update::UpdateError::Disk: id = i18n::StrId::UpdErrDisk; break;
      case fr::update::UpdateError::Permission: id = i18n::StrId::UpdErrPermission; break;
      case fr::update::UpdateError::Install: id = i18n::StrId::UpdErrInstall; break;
      case fr::update::UpdateError::Unknown: id = i18n::StrId::UpdErrUnknown; break;
      case fr::update::UpdateError::None: break;
    }
    return i18n::trf(i18n::StrId::UpdDlgErrorFmt, {tr(id)});
  };
  auto update_apply = [&](const fr::update::UpdateSnapshot& us, bool cast_active) {
    UpdateUi& u = update_ui;
    u.asset = upd_shape;
    // d531：deb + polkit 三件套齐备 → Ready 弹窗给「立即安装」（按钮矩阵据此分流）
    u.deb_auto =
        upd_shape == platform::InstallShape::LinuxDeb && platform::deb_polkit_supported();
    u.cast_active = cast_active;
    u.download_available = us.download_available;
    u.can_retry = false;
    u.progress = -1.f;
    u.size[0] = '\0';
    u.error[0] = '\0';
    if (!cast_active) u.confirm_install = false;
    UpdateStage st = UpdateStage::Hidden;
    if (upd_manual_wait) {
      st = UpdateStage::Checking;
    } else {
      switch (us.state) {
        case fr::update::UpdateState::Idle: st = UpdateStage::Hidden; break;
        case fr::update::UpdateState::Checking: st = UpdateStage::Checking; break;
        case fr::update::UpdateState::UpToDate: st = UpdateStage::UpToDate; break;
        case fr::update::UpdateState::Downloading: st = UpdateStage::Downloading; break;
        case fr::update::UpdateState::Ready: st = UpdateStage::Ready; break;
        case fr::update::UpdateState::ManualOnly: st = UpdateStage::ManualOnly; break;
        case fr::update::UpdateState::Backoff: st = UpdateStage::Failed; break;
        case fr::update::UpdateState::Skipped: st = UpdateStage::Skipped; break;
        case fr::update::UpdateState::Installing: st = UpdateStage::Installing; break;
      }
    }
    if (st == UpdateStage::Downloading && us.progress_percent >= 0)
      u.progress = std::clamp((float)us.progress_percent / 100.f, 0.f, 1.f);
    if ((st == UpdateStage::Ready ||
         (st == UpdateStage::ManualOnly && us.download_available)) &&
        us.asset_size > 0)
      upd_copy(u.size, sizeof(u.size), upd_size_text(us.asset_size).c_str());
    if (st == UpdateStage::Failed && us.state == fr::update::UpdateState::Backoff) {
      u.can_retry = true;
      upd_copy(u.error, sizeof(u.error), upd_error_text(us.error).c_str());
    }
    upd_copy(u.version, sizeof(u.version), us.latest_version);
    upd_copy(u.current, sizeof(u.current), us.current_version);
    upd_copy(u.notes_zh, sizeof(u.notes_zh), us.notes_zh);
    upd_copy(u.notes_en, sizeof(u.notes_en), us.notes_en);
    if (st != UpdateStage::Ready) u.confirm_install = false;
    u.stage = st;
    if (st == UpdateStage::Hidden && u.prompt) u.prompt = false;
  };
  auto update_sync_input = [&] { in.update = update_ui; };
  auto update_open_dialog = [&] {
    update_ui.prompt = true;
    update_ui.confirm_install = false;
    upd_result_at = -1;
    // 主线程的帮助镜像与渲染侧浮层栈同步收起（渲染侧看到 prompt 也会再兜底一次）
    if (help_open) {
      help_open = false;
      render.set_help(false);
    }
    update_sync_input();
    publish_wake();
  };
  auto update_close_dialog = [&] {
    update_ui.prompt = false;
    update_ui.confirm_install = false;
    upd_result_at = -1;
    update_sync_input();
    publish_wake();
  };
  auto update_primary_intent = [&]() -> UiIntent::Kind {
    const UpdateButtons b = update_dialog_buttons(update_ui);
    if (b.count <= 0) return UiIntent::Kind::UpdateLater;
    switch (b.kinds[b.count - 1]) {
      case UpdateButtonKind::Install:
      case UpdateButtonKind::InstallRestart: return UiIntent::Kind::UpdateInstall;
      case UpdateButtonKind::Download: return UiIntent::Kind::UpdateDownload;
      case UpdateButtonKind::Retry: return UiIntent::Kind::UpdateRetry;
      case UpdateButtonKind::OpenFolder:
      case UpdateButtonKind::OpenFolderDeb: return UiIntent::Kind::UpdateOpenFolder;
      case UpdateButtonKind::OpenPage: return UiIntent::Kind::UpdateOpenPage;
      default: return UiIntent::Kind::UpdateLater;  // Later / Close / None
    }
  };
  auto update_start_manual_check = [&] {
    upd_snap = updater.snapshot();
    upd_sticky_error = false;
    const auto st = upd_snap.state;
    if (st == fr::update::UpdateState::Downloading || st == fr::update::UpdateState::Ready ||
        st == fr::update::UpdateState::Installing) {
      // 已有下载/待安装：手动入口只负责把当前状态呈现出来，不发起重复检查
      ensure_window_shown(window);
      update_apply(upd_snap, bus.snapshot().has_session);
      update_open_dialog();
      return;
    }
    upd_manual_wait = true;
    upd_manual_seq = upd_snap.check_seq;
    upd_manual_at = mono_now();
    upd_result_at = -1;
    updater.request_check(true);
    ensure_window_shown(window);  // 托盘/隐藏态主动检查：先显窗再弹
    update_ui.stage = UpdateStage::Checking;
    update_ui.can_retry = false;
    update_ui.error[0] = '\0';
    update_ui.confirm_install = false;
    update_open_dialog();
    FR_LOG_INFO("[UPD] 手动检查（基线 check_seq={}）", upd_manual_seq);
  };
  auto update_begin_download = [&] {
    upd_sticky_error = false;
    updater.request_download();
    update_ui.stage = UpdateStage::Downloading;
    update_ui.progress = 0.f;
    update_ui.confirm_install = false;
    update_sync_input();
    publish_wake();
    FR_LOG_INFO("[UPD] 用户确认下载安装包");
  };
  auto update_install_now = [&] {
    if (update_ui.stage != UpdateStage::Ready) return;
    if (upd_snap.asset_path[0] == '\0') {
      FR_LOG_WARN("[UPD] 安装包路径为空，改为打开发布页");
      if (upd_snap.release_url[0] != '\0') platform::open_url(upd_snap.release_url);
      return;
    }
    // 自安装分流（★d495/d496 扩展）：Setup 走 Inno 向导；AppImage 走重启助手；
    // 便携 ZIP 在 exe 目录可写时走自动换装（助手分离进程），deb 在 polkit 环境
    // 齐备时走提权自动安装（detached shell 助手）；条件不满足回退 Ready 弹窗。
    const bool portable_auto =
        upd_shape == platform::InstallShape::WindowsPortable &&
        platform::portable_swap_supported();
    const bool deb_auto =
        upd_shape == platform::InstallShape::LinuxDeb && platform::deb_polkit_supported();
    const bool self_install = upd_shape == platform::InstallShape::WindowsSetup ||
                              upd_shape == platform::InstallShape::LinuxAppImage ||
                              portable_auto || deb_auto;
    if (!self_install) {
      FR_LOG_INFO("[UPD] 形态 {} 无自安装交接，打开 Ready 弹窗",
                  platform::install_shape_name(upd_shape));
      update_open_dialog();
      return;
    }
    // ★d495/d496 安装前复核哈希（d473/d474 决议：防下载校验后到安装前的文件窗口
    // 被换）。main→update 是合法依赖方向，复核放这里而非 platform 层。
    // d533：AppImage 一并纳入（助手内还有第二道复核）。
    if ((portable_auto || deb_auto ||
         upd_shape == platform::InstallShape::LinuxAppImage) &&
        upd_snap.asset_sha256[0] != '\0') {
      std::string hex, err;
      if (!fr::update::sha256_file(upd_snap.asset_path, &hex, &err) ||
          hex != upd_snap.asset_sha256) {
        FR_LOG_WARN("[UPD] 安装前哈希复核失败（{}），回退 Ready 弹窗",
                    err.empty() ? "mismatch" : err);
        upd_sticky_error = true;
        update_ui.stage = UpdateStage::Failed;
        update_ui.can_retry = true;
        upd_copy(update_ui.error, sizeof(update_ui.error),
                 upd_error_text(fr::update::UpdateError::Verify).c_str());
        update_sync_input();
        publish_wake();
        return;
      }
      FR_LOG_INFO("[UPD] 安装前哈希复核通过");
    }
    // 投屏中安装：顶栏按钮第一下只打开警告弹窗并切「仍要安装」，第二下才真正交接（计划 §9.2）
    if (update_ui.cast_active && !update_ui.confirm_install) {
      update_open_dialog();  // 先开弹窗（会重置 confirm），再置二次确认
      update_ui.confirm_install = true;
      update_sync_input();
      publish_wake();
      FR_LOG_INFO("[UPD] 投屏中安装 → 等待用户二次确认");
      return;
    }
    update_ui.stage = UpdateStage::Installing;
    update_ui.can_retry = false;
    update_ui.confirm_install = false;
    update_sync_input();
    publish_wake();
    FR_LOG_INFO("[UPD] 启动安装/交接：shape={} path={}", platform::install_shape_name(upd_shape),
                upd_snap.asset_path);
    if (platform::launch_update_installer(upd_shape, upd_snap.asset_path,
                                          upd_snap.asset_sha256)) {
      FR_LOG_INFO("[UPD] 安装器已启动，退出应用");
      glfwSetWindowShouldClose(window.raw(), GLFW_TRUE);
    } else {
      upd_sticky_error = true;
      update_ui.stage = UpdateStage::Failed;
      update_ui.can_retry = true;
      upd_copy(update_ui.error, sizeof(update_ui.error),
               upd_error_text(fr::update::UpdateError::Install).c_str());
      update_sync_input();
      publish_wake();
      FR_LOG_WARN("[UPD] 安装器启动失败：{}", upd_snap.asset_path);
    }
  };

  window.on_mouse_move = [&](double xp, double yp) {
    // d210：把 GLFW 光标换算到 UI 的 DIP 坐标。换算系数随平台不同（见 WindowGLFW::dip_scale）：
    // Windows 光标是物理像素、需 /scale；Wayland 光标已是逻辑坐标、系数=1。命中/悬停/阈值随之对齐。
    const double s = (double)window.dip_scale();
    const double x = xp * s;
    const double y = yp * s;
    in.mx = (float)x;
    in.my = (float)y;
    // d222：全局屏幕坐标（物理像素）—— 拖拽/双击判定的唯一基准（免疫窗口几何跳变）。
    // 取不到（Wayland 无 X11/合成器不公开）时回落为窗口内物理坐标。
    {
      int gx = 0, gy = 0;
      if (WindowGLFW::global_cursor(&gx, &gy)) {
        in.gx = (float)gx;
        in.gy = (float)gy;
      } else {
        in.gx = (float)xp;
        in.gy = (float)yp;
      }
    }
    // v0.6.4 d460：更新弹窗模态 —— 只更新指针位置；拖拽/平移/边缘光标全部让位。
    // 弹窗打开可能撞上进行中的拖拽（自动弹出），这里先复位主线程侧的拖拽状态。
    if (in.update.prompt) {
      if (pan_drag) {
        pan_drag = false;
        render.set_pan_drag(false);
      }
      if (win_move_drag) {
        win_move_drag = false;
        win_move_system = false;
      }
      if (win_resize_drag) {
        win_resize_drag = false;
        resize_edge = WindowGLFW::WinEdge::None;
        window.set_resizing(false);
      }
      pip_pressed = false;
      window.update_cursor_for_edge(WindowGLFW::WinEdge::None);
      publish_only();
      return;
    }
    // —— v0.6.1 d350：Ctrl+左键拖拽 = 平移画面（手抓画面 1:1 跟手）——
    // pan 单位 = viewport 宽高比（按视口宽高比）；除 zoom 使放大 N 倍时
    // 拖拽 N 倍距离对应画面同像素位移。方向假设「正 = 画面随鼠标同向移动」，
    // 符号如与真机体感相反，翻转 dx/dy 符号即可（d350 台账记验证项）。
    if (pan_drag) {
      const double dx = (double)x - pan_last_x, dy = (double)y - pan_last_y;
      pan_last_x = (float)x;
      pan_last_y = (float)y;
      const double zf = video_zoom_pct / 100.0;
      // d439：位移与分母单位必须一致。x/y 是 DIP（dip_scale 换算后），分母若用
      // 物理像素，高 DPI 下平移量会小 scale 倍（150% 只走 2/3）。
      const double lw = std::max(1, window.logical_width());
      const double lh = std::max(1, window.logical_height());
      video_pan_x += dx / lw / zf;
      video_pan_y += dy / lh / zf;
      player.set_video_pan(video_pan_x, video_pan_y);
      publish_wake();
      return;
    }
    // —— 统一窗口拖拽（d39）：全局光标锚定跟随（X11 免疫异步 move），纯 GLFW API ——
    // px/py 取当前光标的锚定坐标系坐标（全局成功=屏幕坐标，否则物理换算），数学同构。
    if (win_move_drag) {
      // d90：合成器接管中 —— 本地跟手整体让位（Wayland 上 set_pos 是空操作，
      // 在这里算出来的坐标只会被丢弃；X11/Win32 不会走到这个分支）。
      if (win_move_system) {
        publish_wake();
        return;
      }
      int px, py;
      if (drag_global) {
        if (!WindowGLFW::global_cursor(&px, &py)) { publish_wake(); return; }
      } else {
        cursor_phys(xp, yp, &px, &py);
      }
      window.set_pos(drag_wx0 + px - int(drag_px0), drag_wy0 + py - int(drag_py0));
      publish_wake();
      return;
    }
    if (win_resize_drag) {
      int px, py;
      if (drag_global) {
        if (!WindowGLFW::global_cursor(&px, &py)) { publish_wake(); return; }
      } else {
        cursor_phys(xp, yp, &px, &py);
      }
      const int dx = px - int(drag_px0), dy = py - int(drag_py0);
      int nx = drag_wx0, ny = drag_wy0, nw = drag_ww0, nh = drag_wh0;
      if (resize_edge == WindowGLFW::WinEdge::W ||
          resize_edge == WindowGLFW::WinEdge::NW || resize_edge == WindowGLFW::WinEdge::SW) {
        nw = std::max(kWinMinW, drag_ww0 - dx);
        nx = drag_wx0 + (drag_ww0 - nw);           // 左缘追光标
      } else if (resize_edge == WindowGLFW::WinEdge::E ||
                 resize_edge == WindowGLFW::WinEdge::NE || resize_edge == WindowGLFW::WinEdge::SE) {
        nw = std::max(kWinMinW, drag_ww0 + dx);
      }
      if (resize_edge == WindowGLFW::WinEdge::N ||
          resize_edge == WindowGLFW::WinEdge::NW || resize_edge == WindowGLFW::WinEdge::NE) {
        nh = std::max(kWinMinH, drag_wh0 - dy);
        ny = drag_wy0 + (drag_wh0 - nh);
      } else if (resize_edge == WindowGLFW::WinEdge::S ||
                 resize_edge == WindowGLFW::WinEdge::SW || resize_edge == WindowGLFW::WinEdge::SE) {
        nh = std::max(kWinMinH, drag_wh0 + dy);
      }
      window.set_pos(nx, ny);
      window.set_window_size(nw, nh);
      // 画中画：记本次运行的最后尺寸（含焦点丢失打断的路径），下次进小窗沿用
      if (pip_mode) {
        pip_last_w = nw;
        pip_last_h = nh;
      }
      publish_wake();
      return;
    }
    // 画中画：按住且移动超出防抖范围 → 进入统一拖拽（移动小窗）
    if (pip_mode && pip_pressed && !pip_drag && in.down) {
      const float dx = (float)x - pip_press_x, dy = (float)y - pip_press_y;
      if (dx * dx + dy * dy > kPipDragPx * kPipDragPx) {
        pip_pressed = false;
        pip_drag = true;                            // 弹起时不再判定"恢复"
        win_drag_start_move();                      // d39：不再走 OS 模态拖拽
        return;
      }
    }
    // 边缘带光标暗示（非拖拽）：贴边/贴角即换 resize 光标。
    // d442：画中画同样可拖边缩放；最大化态仅画中画放行（小窗自管矩形，
    // Win32 的 SetWindowPos 在 maximized 标记下仍能改实际尺寸）。
    if (!window.fullscreen() && (!window.maximized() || pip_mode))
      window.update_cursor_for_edge(
          WindowGLFW::hit_window_edge(window.logical_width(), window.logical_height(), in.mx, in.my));
    // 面板唤醒防抖（d36）：面板隐藏后光标位移超过阈值才算"有效移动"；
    // 微动只更新光标位置（悬停判定仍工作），面板保持隐藏。
    if (!chrome_awake) {
      const float dx = (float)x - wake_ax, dy = (float)y - wake_ay;
      if (dx * dx + dy * dy > kMouseWakePx * kMouseWakePx)
        touch();              // 有效移动 → 唤醒面板 + 恢复光标（主循环统一管理显隐）
      else
        publish_only();
      return;
    }
    touch();
  };
  window.on_mouse_btn = [&](int button, int action, int mods) {
    publish_only();           // d36：点击不唤醒面板（动作反馈走 OSD；热区悬停本身已亮面板）
    // v0.6.4 d460：更新弹窗模态 —— 只有左键的按下/抬起进入渲染侧弹窗按钮状态机，
    // 右键/中键/侧键一律不产生任何意图（弹窗独占输入）。
    if (in.update.prompt) {
      if (button == GLFW_MOUSE_BUTTON_LEFT) in.down = action == GLFW_PRESS;
      publish_wake();
      return;
    }
    if (button == GLFW_MOUSE_BUTTON_MIDDLE) {
      // v0.6.1 d356：Ctrl+中键 = 画面缩放复位 100%（post 意图经 exec_intent 消费；
      // 不置 down_middle，避免同时触发中键静音）。无修饰中键 = 静音（渲染线程）。
      if (action == GLFW_PRESS && (mods & GLFW_MOD_CONTROL)) {
        channel.post_intent(UiIntent{UiIntent::Kind::VideoZoomReset});
        publish_wake();
        return;
      }
      in.down_middle = action == GLFW_PRESS;
      publish_wake();
      return;
    }
    if (button == GLFW_MOUSE_BUTTON_RIGHT) {
      // d45：右键状态透传给渲染线程（按下/弹起边沿检测、防抖与开菜单都在那边 ——
      // 菜单几何/绘制/hit-test 与 chrome 同源，归渲染线程）
      // d438：按下时顺便定死弹出可用区（窗口 ∩ 锚点所在显示器工作区）。GLFW 窗口/
      // 显示器查询只在主线程做，渲染线程只消费这两个纯数据字段。
      if (action == GLFW_PRESS) {
        float pl = 0, pt = 0, pr = 0, pb = 0;
        if (window.popup_area_ui(in.mx, in.my, &pl, &pt, &pr, &pb)) {
          in.popup_l = pl;
          in.popup_t = pt;
          in.popup_r = pr;
          in.popup_b = pb;
        } else {
          in.popup_l = in.popup_t = in.popup_r = in.popup_b = 0;
        }
      }
      in.down_right = action == GLFW_PRESS;
      publish_wake();
      return;
    }
    if (button != GLFW_MOUSE_BUTTON_LEFT) {
      // d68 §7（采纳）：鼠标侧键 XBUTTON1/2 = 上一集/下一集（GLFW 按钮 4/5，
      // 按下沿触发；无会话时 Prev/Next 意图本身无动作，见 exec_intent）。
      if (button == GLFW_MOUSE_BUTTON_4 || button == GLFW_MOUSE_BUTTON_5) {
        if (action == GLFW_PRESS) {
          channel.post_intent(UiIntent{button == GLFW_MOUSE_BUTTON_4
                                           ? UiIntent::Kind::Prev
                                           : UiIntent::Kind::Next});
          publish_wake();
        }
      }
      return;
    }
    in.down = action == GLFW_PRESS;
    // d222：按键时刷新全局坐标（拖拽/双击判定基准；无移动也能拿到当前位置）
    {
      int gx = 0, gy = 0;
      if (WindowGLFW::global_cursor(&gx, &gy)) {
        in.gx = (float)gx;
        in.gy = (float)gy;
      }
    }
    if (pip_mode) {
      if (action == GLFW_PRESS) {
        // d442：画中画边缘带优先 = 拖拽缩放（与普通窗口同一边缘几何）。
        // 内部区域仍保留 d25 的语义：快速单击恢复 / 按住移动小窗。
        const WindowGLFW::WinEdge e = WindowGLFW::hit_window_edge(
            window.logical_width(), window.logical_height(), in.mx, in.my);
        if (e != WindowGLFW::WinEdge::None) {
          pip_pressed = false;
          pip_drag = false;
          win_drag_start_resize(e);
          publish_wake();
          return;
        }
        // 画中画：记录按下，等待"移动/超时 → 拖动"或"原地弹起 → 恢复"
        pip_pressed = true;
        pip_drag = false;
        pip_press_t = mono_now();
        pip_press_x = in.mx;
        pip_press_y = in.my;
      } else if (win_resize_drag) {
        // 缩放结束：尺寸已在移动时记入 pip_last_*（见 on_mouse_move），
        // 本次按下不再判定"恢复"
        win_resize_drag = false;
        resize_edge = WindowGLFW::WinEdge::None;
        window.set_resizing(false);
        pip_pressed = false;
        pip_drag = false;
      } else if (win_move_drag) {
        // 统一拖拽结束（d39）：拖动后弹起，不再判定"恢复"
        win_move_drag = false;
        win_move_system = false;                     // d90：合成器抓取在弹起时自然结束
        pip_pressed = false;
        pip_drag = false;
      } else if (pip_pressed) {
        // 原地快速弹起（未超时、未越出防抖范围）→ 恢复窗口（经意图队列，
        // exec_intent 定义在本回调之后，此处不可直接调用）
        pip_pressed = false;
        channel.post_intent(UiIntent{UiIntent::Kind::Pip});
        publish_wake();
        return;
      }
      publish_wake();
      return;
    }
    // 统一拖拽结束（d39）：弹起即收
    if (action == GLFW_RELEASE) {
      // d350：Ctrl+左键拖拽结束（画面平移）——恢复渲染线程舞台手势
      if (pan_drag) {
        pan_drag = false;
        render.set_pan_drag(false);
        publish_wake();
        return;
      }
      if (win_move_drag) {
        win_move_drag = false;
        win_move_system = false;                     // d90：合成器抓取在弹起时自然结束
        publish_wake();
        return;
      }
      if (win_resize_drag) {
        win_resize_drag = false;
        resize_edge = WindowGLFW::WinEdge::None;
        window.set_resizing(false);                 // 渲染线程恢复常态
        publish_wake();
        return;
      }
    }
    // —— 统一窗口拖拽（d39）：边缘缩放优先于顶栏移动（角落带盖过顶栏），与
    // 原 WM_NCHITTEST 优先序一致；全屏/最大化不进入 ——
    if (in.down && !window.fullscreen() && !window.maximized()) {
      const WindowGLFW::WinEdge e =
          WindowGLFW::hit_window_edge(window.logical_width(), window.logical_height(), in.mx, in.my);
      if (e != WindowGLFW::WinEdge::None) {
        win_drag_start_resize(e);
        publish_wake();
        return;
      }
    }
    // —— v0.6.1 d350：Ctrl+左键按下 = 画面平移拖拽手势（仅舞台区；顶栏保留
    // 原交互；边缘带已被上面的缩放判定提前 return 排除）。放大 ≤100% 无被裁
    // 内容，不进 pan（Ctrl+左键在 100% 时无动作）。——
    if (in.down && !pip_mode && (mods & GLFW_MOD_CONTROL) && !pan_drag &&
        video_zoom_pct > 100 && bus.snapshot().has_session) {
      // d439：in.my 与 theme.layout.topBarH 同为 DIP，直接比较；此前把 token 乘
      // content_scale 当物理像素，高 DPI 下阈值偏大，顶栏内的 Ctrl+按下会误入平移。
      const float topbar_h = window.fullscreen() ? 0.f : theme.layout.topBarH;
      if (in.my > topbar_h) {  // 舞台区（DIP 坐标，顶栏占顶部）
        pan_drag = true;
        pan_last_x = in.mx;
        pan_last_y = in.my;
        render.set_pan_drag(true);  // 渲染线程冻结舞台三态/单击消歧（防误触发播放）
        publish_wake();
        return;
      }
    }
    // （d68）顶栏「按下即拖」已废除：窗口移动改由渲染线程三态机的 DragMove
    // 意图（超 kDragPx 防抖阈值）触发，见 exec_intent —— 按下→原地弹起不再
    // 进入拖拽态，顶栏单击/双击/拖动三者由此互斥（UI_INTERACTION_PLAN §1#1）。
    publish_wake();
  };
  // 画中画"按住 200ms 未弹起 = 拖动意图"（用户规则 2）：主循环巡检兜底
  auto pip_hold_check = [&]() {
    if (pip_mode && pip_pressed && !pip_drag && in.down &&
        mono_now() - pip_press_t > 0.2) {
      pip_pressed = false;
      pip_drag = true;
      win_drag_start_move();                            // d39：不再走 OS 模态拖拽
      publish_wake();
    }
  };
  // 通用小步进动作（键 + 滚轮共用；滚轮回调在 on_key 之后也需要它们）
  // OSD 触发统一入口（d28 问题 3）：同类型同值且旧面板还在显示期 → 不重新淡入
  //（直接置为"已完全出现"，静默续期），消除"画面还在又闪一次"的重触发闪烁。
  // d32：dir 参数 = 进度方向（触发时定格，防 seek 完成后按实时位置误判）；
  // kind3 = 动作反馈，value 直接编码动作 id（1 播放 2 暂停 3 进全屏 4 退全屏 5/6 画中画）。
  // d32 修复（音量 OSD 闪烁回归）：d32 曾把续期收紧为"同 kind+同 value+同 dir"，
  // 但 kind1/2 连发时 value/dir 每次都变（音量滚轮每格 +1、方向键 ±5s）→ renew 永不
  // 成立 → 每次触发重置 osd_at 从 0 淡入 → 闪烁。改为：kind1/2 属持续调节型面板，
  // 显示期内一律续期（内容实时更新，不重置淡入）；kind3 才是离散动作事件，
  // 同 value 重复触发续期、value 变化 = 新事件重新淡入（面板宽度随标签变化）。
  auto show_osd = [&](int kind, double value, int dir = 1) {
    const double now = mono_now();
    // v0.6.1 d350：kind6（画面缩放）同入持续调节型集合 —— 步进连发防闪烁（d346 同款）。
    const bool panel = kind == 1 || kind == 2 || kind == 5 || kind == 6;
    const bool renew = in.osd_kind == kind && (panel || in.osd_value == value) &&
                       now - in.osd_at < theme.layout.osdFadeIn + theme.layout.osdHold;
    if (renew) {
      in.osd_at = now - theme.layout.osdFadeIn;
    } else {
      in.osd_at = now;
    }
    in.osd_kind = kind;
    in.osd_value = value;
    in.osd_dir = dir;
    // d47：OSD 状态入 master_，必须自行发布+唤醒（原先靠主循环每 8ms 的
    // 无条件 publish 兜底出画；调用点在 publish_only 之后改动的路径同样被覆盖）。
    publish_wake();
  };
  // ★d432：解码 OSD id 表（与 chrome.cpp kind3 的 case 10–13 / 16–19 一一对应）。
  //   16–19 = AirPlay 会话中挂起，文案追加「投屏中无法切换，下次生效」。
  auto decode_osd_id = [](int m) { return m == 1 ? 10 : m == 0 ? 11 : m == 2 ? 12 : 13; };
  auto decode_pending_osd_id = [](int m) {
    return m == 1 ? 16 : m == 0 ? 17 : m == 2 ? 18 : 19;
  };
  auto play_pause = [&]() {
    PlaybackSnapshot s = bus.snapshot();
    // ★d478：AirPlay 会话禁用播放/暂停（与底栏 d318 / 右键菜单 d322 同判定——
    //   直播流单 IDR，暂停后恢复无法回到当前画面）。空格键入口同样过门控：
    //   被禁用的功能不发命令、不弹 OSD。
    // ★d526：无会话（Idle）同样不动作不弹 OSD —— Play 在 Idle 属非法（SOAP 层回
    //   701，handle_play 落警告分支），空格键却仍弹「播放」OSD，用户误解为已开始播放。
    if (s.source == CastSource::AirPlay || !s.has_session) return;
    DmrCommand c;
    c.type = s.state == TransportState::Playing ? DmrCommand::Type::Pause
                                                : DmrCommand::Type::Play;
    player.on_command(c);
    // d32：动作反馈 OSD（kind3：1=播放 2=暂停）
    show_osd(3, s.state == TransportState::Playing ? 2 : 1);
  };
  auto nudge_volume = [&](int delta) {
    PlaybackSnapshot s = bus.snapshot();
    int v = s.volume + delta;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    if (v == s.volume) return;
    DmrCommand c;
    c.type = DmrCommand::Type::SetVolume;
    c.volume = v;
    player.on_command(c);
    show_osd(1, v);           // d28：音量 OSD（键/滚轮/拖拽释放共用）
  };
  // v0.6.1 d342：置顶切换（托盘勾选 / Ctrl+T 共用；右键菜单走 UiPrefChanged 意图，
  // 主线程在该分支里单独落盘 —— 勾选态由渲染线程先行翻转，这里只执行 + 回推）。
  auto toggle_always_on_top = [&]() {
    apply_always_on_top(!always_on_top);
    Config::patch(paths::config_file(),
                  {{"ui", "always_on_top", always_on_top ? "true" : "false"}});
    show_osd(3, always_on_top ? 8 : 9);  // d32 动作反馈：8 置顶开 9 置顶关（d342）
    FR_LOG_INFO("[APP] 窗口置顶 = {}（已落盘）", always_on_top);
  };
  // v0.6.2 d362：UI 语言切换（托盘勾选入口；右键语言子菜单已于 d421 撤除）。
  // 做四件事：设语言（原子量，渲染线程
  // tr() 下帧即新值）→ 落盘 → 托盘 tooltip 同步 → 回推渲染线程全帧重绘。
  auto apply_language = [&](i18n::Lang lang) {
    i18n::set_lang(lang);
    Config::patch(paths::config_file(),
                  {{"ui", "language",
                    lang == i18n::Lang::ZhCn ? "\"zh-CN\"" : "\"en-US\""}});
    tray::set_tooltip(tr(i18n::StrId::TrayTooltip));  // 未挂托盘 = 空操作
    // d364：皮肤显示名随语言热切换 —— 按新语言重建名称列表回推渲染线程
    //（id 与当前下标不变，仅显示名换；两列表同源同长，直接按下标覆盖）。
    for (size_t i = 0; i < skin_pack.size() && i < skin_names.size(); ++i)
      skin_names[i] = skin_display_name(skin_pack[i].meta);
    {
      int skin_cur = 0;
      for (int i = 0; i < (int)skin_ids.size(); ++i)
        if (skin_ids[i] == cfg.skin) skin_cur = i;
      render.set_skin_list(skin_ids, skin_names, skin_cur);
    }
    render.set_language((int)lang);                   // force_dirty 全帧重绘
    show_osd(3, lang == i18n::Lang::ZhCn ? 14 : 15);  // 动作反馈（d362）
    FR_LOG_INFO("[APP] UI 语言 = {}（已落盘）",
                lang == i18n::Lang::ZhCn ? "zh-CN" : "en-US");
  };
  // v0.6.1 d343/d346：数字键 1/2/3/4 快速缩放 + 步进扩展 —— 目标窗口 = 视频**显示
  // 尺寸**（SAR 修正，video-out-params/dw/dh）× 档位系数；高 = 舞台高 + 顶栏（复用
  // 主循环 d281 的 stage 换算口径：窗口模式下舞台 = 窗口高 − topBarH，此处是它的
  // 逆运算）。守卫：画中画 / 全屏 / 最大化 / 无会话 → 无动作（档位值也不更新——
  // 菜单勾选与真实窗口保持一致）；超工作区按视频宽高比等比缩小；不持久化（瞬时
  // 动作；按屏记忆 d146 对任何窗口矩形变化自动生效，无需新逻辑）。
  // d346 体感扩展（issue #1 追加需求）：zoom_pct 会话级档位真值，默认 100%；
  //   数字键 1–7 = 快捷档 50/100/150/200/300/400/500%（d354 上限扩展）；
  //   右键菜单七档入口勾选当前档。缩放百分比会话内连续（步进的
  //   基准是上次结果），重启回默认 100%（不持久化）。
  int zoom_pct = 100;
  auto set_zoom = [&](int pct) {
    pct = std::clamp(pct, 50, 500);
    // v0.6.1 d357：画中画同样生效（用户需求）——数字键 1–7 在小窗内缩放窗口；
    // 全屏/最大化仍排除（窗口矩形由系统管理）。右键菜单在画中画本就不弹
    //（渲染线程进小窗即收弹层），数字键是唯一入口，语义自洽。
    // d439：最大化态进画中画时 OS 的 maximized 标记仍保留（见 Pip 意图），
    // 小窗矩形由我们自己管理 —— 画中画内不能再被这条守卫挡住缩放。
    if (window.fullscreen() || (window.maximized() && !pip_mode)) return;
    if (!bus.snapshot().has_session) return;
    int vw = 0, vh = 0;
    if (!player.video_display_size(&vw, &vh) || vw <= 0 || vh <= 0) return;
    // PotPlayer 语义（d348 搜索核实）：百分比锚定**视频输出尺寸**，100% =
    // pixel for pixel（画面逐像素等于视频），超屏 cap 到显示器。
    // ★口径全部走**物理像素**：视频显示尺寸是物理像素；顶栏 token topBarH 是
    // 逻辑像素，必须乘 DPI 换算成物理——否则高 DPI 下（如 1.5x，顶栏实际占
    // 60 物理像素而只加了 40）舞台比目标矮 → 画面被 contain 缩小，100% 永远
    // 达不到逐像素（实测 1080p@1.5x 偏差 ~2%）。窗口尺寸经
    // set_window_size_physical 下发（Wayland 逻辑单位在后端内部换算）。
    // ★d357：画中画不画顶栏（render_loop topbar_shown=false），top_h 记 0 ——
    // 否则小窗高度凭空多一份顶栏 token，100% 又对不上逐像素。
    const double top_h = pip_mode ? 0.0
                                  : (double)theme.layout.topBarH * (double)window.content_scale();
    double ww = (double)vw * pct / 100.0;
    double wh = (double)vh * pct / 100.0 + top_h;
    // 夹取到所在屏工作区（保持视频宽高比；顶栏高度不参与比例缩放）。
    MonitorInfo ms[8];
    const int n = collect_monitors(ms, 8);
    const int cur = window.monitor_index_of_window();
    int nx = 0, ny = 0;
    bool have_pos = false;
    for (int i = 0; i < n; ++i) {
      if (ms[i].idx != cur) continue;
      const double avail_w = (double)ms[i].aw;
      const double avail_h = (double)ms[i].ah - top_h;
      if (ww > avail_w || wh - top_h > avail_h) {
        const double k = std::min(avail_w / ww, avail_h / (wh - top_h));
        ww *= k;
        wh = (wh - top_h) * k + top_h;
      }
      // 位置：窗口完整落在工作区内（Wayland 下 set_pos 是空操作，仅 X11/Win 生效）
      int cx = 0, cy = 0, cw = 0, ch = 0;
      window.pos_size(&cx, &cy, &cw, &ch);
      nx = std::clamp(cx, ms[i].ax, std::max(ms[i].ax, ms[i].ax + ms[i].aw - (int)ww));
      ny = std::clamp(cy, ms[i].ay, std::max(ms[i].ay, ms[i].ay + ms[i].ah - (int)wh));
      have_pos = true;
      break;
    }
    ww = std::max(ww, (double)kWinMinW);
    wh = std::max(wh, (double)kWinMinH);
    if (have_pos) window.set_pos(nx, ny);
    window.set_window_size_physical((int)ww, (int)wh);
    zoom_pct = pct;
    render.set_zoom(pct);      // d346：菜单勾选镜像回推
    show_osd(5, (double)pct);  // d343/d346：缩放反馈面板（kind5，「窗口 100%」）
    FR_LOG_INFO("[APP] 窗口缩放 {}% → {}x{}（物理，含顶栏 {:.0f}）", pct, (int)ww, (int)wh,
                top_h);
  };
  // v0.6.1 d350：画面缩放统一入口：clamp 50–500 → 后端 zoom → OSD kind6。
  // ★d351 修正映射：zoom 是 2 的幂指数标度（0=适配基准，1=2 倍，-1=半），
  // d350 误按线性倍率直传（100% → 1.0 = 放大 2 倍、50% → 0.5 仍 1.41 倍），用户
  // 实测「100% 已放大、50% 不缩小」即此因。现统一 log2 换算：100% → 0（原大）。
  // 缩回 100% 时平移归零（无内容可平移）。不持久化（会话级，重置见主循环边沿）。
  auto set_video_zoom = [&](int pct) {
    pct = std::clamp(pct, 50, 500);
    if (!bus.snapshot().has_session) return;
    video_zoom_pct = pct;
    const double z = std::log2(pct / 100.0);
    player.set_video_zoom(z);
    if (pct == 100 && (video_pan_x != 0.0 || video_pan_y != 0.0)) {
      video_pan_x = video_pan_y = 0.0;
      player.set_video_pan(0.0, 0.0);
    }
    show_osd(6, (double)pct);  // d350：画面缩放反馈（kind6，「画面 N%」）
    render.set_video_zoom_pct(pct);  // 右键菜单勾选镜像回推（键盘/菜单/复位共用此入口）
    FR_LOG_INFO("[APP] 画面缩放 {}%（video-zoom={:+.3f}）", pct, z);
  };
  // 键盘拖动进度状态（d29）：左右键按住 = 进度条动 + 预览，**不 seek**；抬起才提交
  bool kb_progress = false;
  float kb_progress_value = 0.f;
  constexpr double kKbPreviewHoldSec = 0.6;  // 抬起后预览保留时长（防单发闪烁）
  window.on_mouse_enter = [&](bool entered) {
    mouse_inside = entered;   // d36：光标显隐前提之一；离开窗口立即恢复光标显示
    publish_only();
  };
  // d440：窗口失焦 = 本次交互作废。GLFW（以及 Win32 的 WM_CAPTURECHANGED）在焦点
  // 被系统/别的窗口抓走时不会补发按键抬起：主线程的 in.down、拖拽/平移/键盘拖动
  // 状态，以及渲染线程的边沿基准都会卡在「按下」。这里先登记复位请求、再复位并
  // 发布输入 —— 顺序不能反：复位请求必须先于新快照可见，渲染线程无论在哪一帧
  // 消费请求，都会先把指针状态清成 Idle，之后才可能看到「抬起」，不会合成点击。
  window.on_focus_lost = [&] {
    render.request_input_reset();
    in.down = false;
    in.down_middle = false;
    in.down_right = false;
    in.kb_progress = false;
    pan_drag = false;
    render.set_pan_drag(false);
    pip_pressed = false;
    pip_drag = false;
    win_move_drag = false;
    win_move_system = false;
    win_resize_drag = false;
    resize_edge = WindowGLFW::WinEdge::None;
    window.set_resizing(false);
    kb_progress = false;
    publish_wake();
  };
  window.on_key = [&](int key, int action, int mods) {
    // v0.6.4 d460：更新弹窗模态 —— Esc = 稍后，Enter = 主操作，其余快捷键不响应。
    // 只吃按下沿（REPEAT 不重复投递），抬起一律吞掉，避免穿透到进度控制。
    if (in.update.prompt) {
      if (action == GLFW_PRESS) {
        if (key == GLFW_KEY_ESCAPE)
          channel.post_intent(UiIntent{UiIntent::Kind::UpdateLater});
        else if (key == GLFW_KEY_ENTER || key == GLFW_KEY_KP_ENTER)
          channel.post_intent(UiIntent{update_primary_intent()});
      }
      publish_only();
      return;
    }
    // —— 左右键抬起：键盘拖动结束，此刻才真正 seek（d29 问题 1）——
    if (action == GLFW_RELEASE) {
      if (kb_progress && (key == GLFW_KEY_LEFT || key == GLFW_KEY_RIGHT)) {
        kb_progress = false;
        PlaybackSnapshot s = bus.snapshot();
        if (s.duration > 0) {
          const double target = kb_progress_value * s.duration;
          DmrCommand c;
          c.type = DmrCommand::Type::Seek;
          c.seek_to = target;
          player.on_command(c);
          show_osd(2, target, target > s.position + 0.25 ? 1 : 0);  // 方向触发时定格（d32）
        }
        in.kb_progress = false;
        in.kb_preview_until = mono_now() + kKbPreviewHoldSec;  // 预览延迟消失
      }
      publish_only();
      return;
    }
    if (action != GLFW_PRESS && action != GLFW_REPEAT) return;
    // 连发（REPEAT）只对音量/进度步进键有意义：连按空格=连切播放/暂停、Ctrl+Enter
    // 连切全屏都不可接受
    const bool step_key = key == GLFW_KEY_LEFT || key == GLFW_KEY_RIGHT;
    if (action == GLFW_REPEAT && !step_key && key != GLFW_KEY_UP && key != GLFW_KEY_DOWN) return;
    // 进度步进（拖动语义）：d36 键盘彻底不唤醒面板 —— publish_only 发布预览
    //（chrome.cpp 侧进度条/时间/缩略图用 track_alpha 独立于面板 fade 绘制）
    if (step_key && bus.snapshot().duration > 0) {
      publish_only();
      if (!kb_progress) {
        kb_progress = true;
        kb_progress_value = (float)(bus.snapshot().position / bus.snapshot().duration);
      }
      const float step = (key == GLFW_KEY_RIGHT ? 5.f : -5.f) /
                         (float)bus.snapshot().duration;
      kb_progress_value = std::clamp(kb_progress_value + step, 0.f, 1.f);
      in.kb_progress = true;
      in.kb_progress_value = kb_progress_value;
      in.kb_preview_until = 0;  // 按住期间预览常显（由 kb_progress 驱动）
      return;
    }
    publish_only();
    switch (key) {
      case GLFW_KEY_SPACE:   play_pause(); break;
      case GLFW_KEY_UP:
        // v0.6.1 d350：Ctrl+↑ = 画面缩放步进（50–500，中心放大；窗口不动）；
        // 无修饰 = 音量 +5（原行为）。d346 的窗口缩放改由数字键/右键菜单承担。
        // d352：步进 1% → 10%（用户体感：1% 太细，滚轮一格一眼看不出变化）。
        if (mods & GLFW_MOD_CONTROL) set_video_zoom(video_zoom_pct + 10);
        else nudge_volume(+5);
        break;
      case GLFW_KEY_DOWN:
        if (mods & GLFW_MOD_CONTROL) set_video_zoom(video_zoom_pct - 10);
        else nudge_volume(-5);
        break;
      case GLFW_KEY_F1:
        // v0.6.1 d350：F1 = 帮助面板开关（全部快捷键一览；再按 F1/点击/ESC 关闭）
        // d441：画中画无帮助面板（进小窗即收），F1 不再在无面板的小窗里翻转镜像。
        if (pip_mode) break;
        channel.post_intent(UiIntent{UiIntent::Kind::ToggleHelp});
        publish_wake();
        break;
      case GLFW_KEY_ENTER:
      case GLFW_KEY_KP_ENTER:
        if (mods & GLFW_MOD_CONTROL) {
          window.toggle_fullscreen();
          show_osd(3, window.fullscreen() ? 3 : 4);   // d32：全屏动作反馈
        }
        break;
      case GLFW_KEY_ESCAPE:
        // v0.6.1 d350：帮助面板开着 → ESC 先关帮助（分层收起，同子菜单语义）
        if (help_open) {
          help_open = false;
          render.set_help(false);
          publish_wake();
        } else if (pip_mode) {
          show_osd(3, 6);                             // d32：退出画中画反馈
          channel.post_intent(UiIntent{UiIntent::Kind::Pip});
          publish_wake();
        } else if (window.fullscreen()) {
          window.toggle_fullscreen();
          show_osd(3, 4);                             // d32：退出全屏反馈
        } else {
          // d45：窗口态 ESC = 先关右键菜单；菜单没开时渲染线程回投 Close（原关窗行为）
          render.request_menu_dismiss();
        }
        break;
      case GLFW_KEY_T:
        // v0.6.1 d342：Ctrl+T = 切换窗口置顶（与托盘勾选同管线）
        if (mods & GLFW_MOD_CONTROL) toggle_always_on_top();
        break;
      case GLFW_KEY_1:
      case GLFW_KEY_2:
      case GLFW_KEY_3:
      case GLFW_KEY_4:
      case GLFW_KEY_5:
      case GLFW_KEY_6:
      case GLFW_KEY_7:
        // v0.6.1 d343/d346：数字键快捷档 = 视频显示尺寸的 50–500%（PotPlayer
        // 语义；d354 扩展到七档 1–7；守卫见 set_zoom —— 画中画/全屏/最大化/无
        // 会话无动作）
        set_zoom(key == GLFW_KEY_1 ? 50 : key == GLFW_KEY_2 ? 100
                 : key == GLFW_KEY_3 ? 150 : key == GLFW_KEY_4 ? 200
                 : key == GLFW_KEY_5 ? 300 : key == GLFW_KEY_6 ? 400 : 500);
        break;
      default: break;
    }
  };
  // 滚轮 → 音量（d25：一格 ±5，与方向键同步长，任意位置可用）；d36 不唤醒面板
  // v0.6.1 d350：Ctrl+滚轮 = 画面缩放步进（50–500，中心放大；窗口不动，
  // 与 Ctrl+↑↓ 同粒度；d352：步进改 10%）；无修饰键 = 音量（原行为）。mods 由
  // window_glfw 的 scroll 回调用 glfwGetKey 现查（d346）。
  window.on_scroll = [&](double, double y, int mods) {
    // v0.6.4 d460：更新弹窗模态 —— 滚轮不调音量/不缩放画面
    if (in.update.prompt) {
      publish_only();
      return;
    }
    publish_only();
    if (y == 0) return;
    if (mods & GLFW_MOD_CONTROL) {
      set_video_zoom(video_zoom_pct + (y > 0 ? 10 : -10));
      return;
    }
    nudge_volume(y > 0 ? +5 : -5);
  };
  // 系统请求重绘（模态循环内唯一出帧通道）：v0.4.0 d56 起升级为全窗重绘请求
  //（表面可能已失效，必须整窗补画 —— render_loop 归因表里 forced = add_all）
  window.on_refresh = [&] { render.request_full_repaint(); };
  // d92：显窗后必须补一帧整窗重绘 —— Wayland 的 glfwShowWindow 不提交缓冲，
  // 按需渲染下静默帧又不出图，不补这一帧窗口会空等 2s 心跳才露面
  //（详见 window_glfw.cpp 的 show_window 注释）。挂在 on_shown 上，显窗点无一可漏。
  window.on_shown = [&] { render.request_full_repaint(); };

  // d182：换肤执行（皮肤列表下标）—— 更新主线程副本 + 交接渲染线程 + 落盘
  auto apply_skin = [&](int idx) {
    if (idx < 0 || idx >= (int)skin_pack.size()) return;
    theme = skin_pack[idx].theme;
    render.set_theme(skin_pack[idx].theme);
    render.set_skin_list(skin_ids, skin_names, idx);
    // ★d427：皮肤不再参与画面填充 —— panscan 归「画面填充」模式（player.fit_mode）
    //   管，与皮肤无关，d184 的 stageCover 下发路径与 d295 的
    //   restore_fit_after_skin_change 闸门一并退役（皮肤不再碰 panscan，无覆盖可防）。
    //   切皮肤导致的舞台比例变化（顶栏高度可能不同）由主循环 set_stage_aspect 推送，
    //   Auto 模式自适应重判；固定档（铺满/完整画面/拉伸）画面不随皮肤跳变。
    player.set_background_color(stage_bg_rgb(theme.stageBg));  // d196：随皮肤更新留边底色
    cfg.skin = skin_pack[idx].meta.id;
    Config::patch(paths::config_file(), {{"ui", "skin", "\"" + cfg.skin + "\""}});
    FR_LOG_INFO("[SKIN] 切换皮肤 = {}（已落盘）", cfg.skin);
  };

  // d183：热重载 —— 重扫内置 bundle + 用户目录（丢入新皮肤 json 后即时生效）
  auto reload_skins = [&] {
    std::vector<NamedTheme> pack;
    std::vector<std::string> warns;
    std::string err;
    if (!load_all_skins(paths::asset_file("skins.json"), user_skins_dir, Theme::make_default(),
                        &pack, &warns, &err)) {
      FR_LOG_ERROR("[SKIN] 重载失败：{}", err);
      return;
    }
    for (const auto& w : warns) FR_LOG_INFO("[SKIN] {}", w);
    skin_pack = std::move(pack);
    skin_ids.clear();
    skin_names.clear();
    for (const auto& s : skin_pack) {
      skin_ids.push_back(s.meta.id);
      skin_names.push_back(skin_display_name(s.meta));  // d364：按语言取名
    }
    int idx = 0;
    for (int i = 0; i < (int)skin_ids.size(); ++i)
      if (skin_ids[i] == cfg.skin) idx = i;
    render.set_skin_list(skin_ids, skin_names, idx);
    apply_skin(idx);
    FR_LOG_WARN("[SKIN] 皮肤已重载（{} 套，当前 {}）", (int)skin_ids.size(),
                skin_ids.empty() ? "" : skin_ids[idx]);
  };

  // —— 意图执行（渲染线程 → 主线程）——
  auto exec_intent = [&](const UiIntent& it) {
    switch (it.kind) {
      case UiIntent::Kind::Close:
        // d68 §5：先隐窗再收尾 —— 视觉秒退（DWM 立即停止合成，GPU/CPU 即时归零），
        // BYEBYE 等网络清理由主循环退出后的收尾段原样执行（顺序铁律不动）。
        // 三入口（三键/右键菜单/ESC 回投）同路。
        // d81：托盘可用 = 关闭窗口改「隐到托盘」（DMR 持续在线可继续投屏），
        // 真正退出只走托盘菜单「退出」；无托盘维持关闭即退出。
        window.hide_window();
        if (!tray_active) glfwSetWindowShouldClose(window.raw(), GLFW_TRUE);
        break;
      case UiIntent::Kind::Minimize:
        glfwIconifyWindow(window.raw());
        break;
      case UiIntent::Kind::ToggleMaximize:
        if (!window.maximized())
          window.pos_size(&norm_x, &norm_y, &norm_w, &norm_h);  // 捕获还原矩形（拖还原跟手用）
        window.toggle_maximized();
        break;
      case UiIntent::Kind::DragMove: {
        // d68 §2：拖动指令统一入口，消费与否按区域决定。目前唯一消费者 = TopBar。
        if (it.region != UiIntent::DragRegion::TopBar) break;  // Stage/Widget：已识别，无动作
        // 边缘缩放带（N 带与顶栏重叠）已接管本次按住 → 不能再启动移动拖拽
        if (win_move_drag || win_resize_drag) break;
        if (window.fullscreen()) break;                        // 全屏无标题栏语义
        if (win_move_system) break;                            // d90：本次已交给合成器
        // d90：Wayland 下窗口位置由合成器掌管 —— 优先请它接管一次原生移动抓取
        // （xdg_toplevel_move）。最大化态传 unmaximize=true：先请求还原再拖，等价于
        // GNOME 原生「拖最大化标题栏 = 还原并跟手」，比客户端拼矩形更稳。
        // 成功即整体接管：下面那些 set_pos 矩形数学在 Wayland 上全是空转。
        // 失败（X11/Win32 后端、或拿不到 serial/toplevel）自动回退原逻辑，零回归。
        if (window.begin_system_move(window.maximized())) {
          win_move_drag = true;
          win_move_system = true;
          publish_wake();
          break;
        }
        if (window.maximized()) {
          // §7（采纳）：最大化态拖标题栏 = 还原并跟手。抓取点在最大化宽度上的
          // 相对位置映射到还原宽度，标题栏保持在光标下不跳变。
          int gx = 0, gy = 0;
          const bool global = WindowGLFW::global_cursor(&gx, &gy);
          float fx = 0.5f;
          int grab_dy = std::max(0, (int)in.my);
          int wx, wy, ww, wh;
          window.pos_size(&wx, &wy, &ww, &wh);
          // d441：系统最大化（Win+↑/系统菜单）不经 ToggleMaximize 意图，norm_* 仍
          // 全 0（窗口还带 maximized 标记时 pos_size 给的是最大化矩形）。用当前
          // 矩形兜底，至少保证抓取点映射有个合理宽度，不会把窗口甩到光标右侧。
          const int restore_w = norm_w > 0 ? norm_w : ww;
          const int restore_h = norm_h > 0 ? norm_h : wh;
          if (global) {
            if (ww > 0) fx = std::clamp((float)(gx - wx) / (float)ww, 0.f, 1.f);
            grab_dy = std::max(0, gy - wy);
          }
          window.toggle_maximized();  // 还原（Win 同步生效；X11 异步 → 下面的锚定矩形兜底）
          const int tx = gx - (int)(fx * (float)restore_w);
          const int ty = gy - grab_dy;
          window.set_pos(tx, ty);
          // 接管 d39 跟手机：锚 = 计算出的还原矩形 + 当前光标
          win_move_drag = true;
          drag_global = global;
          drag_gx0 = gx; drag_gy0 = gy;
          drag_px0 = (float)gx; drag_py0 = (float)gy;
          drag_wx0 = tx; drag_wy0 = ty; drag_ww0 = restore_w; drag_wh0 = restore_h;
        } else {
          win_drag_start_move();
        }
        break;
      }
      case UiIntent::Kind::ToggleFullscreen:
        window.toggle_fullscreen();
        show_osd(3, window.fullscreen() ? 3 : 4);   // d32：全屏动作反馈
        break;
      case UiIntent::Kind::Pip: {
        if (pip_mode) {
          // 退出小窗：还原矩形与置顶
          // v0.6.1 d342：置顶恢复 always_on_top 用户真值，而非恒 false —— 旧行为
          // 会把用户手动开的置顶在退画中画时静默吃掉。
          pip_mode = false;
          render.set_pip(false);
          window.set_floating(always_on_top);
          window.set_pos(pip_x, pip_y);
          window.set_window_size(pip_w, pip_h);
          show_osd(3, 6);                           // d32：退出画中画反馈
        } else {
          // 全屏下直接进画中画是未定义行为：窗口还挂在显示器上（fullscreen 态），
          // 对全屏窗口 set_window_size 实测把整个显示器变黑（d24 用户实测）。
          // 故必须先退全屏（还原到进入前的窗口矩形），再取矩形、再缩进小窗。
          // d439：最大化态**不退最大化**（X11 退最大化是异步的，紧接着改小窗
          // 尺寸会被 WM 随后的还原矩形覆盖）——保留 OS 的 maximized 标记，小窗
          // 矩形由下面 set_window_size/move_to_workarea_corner 直接管理；窗口
          // 圆角与数字键缩放按「画中画优先」的特例放行（render_loop/main 侧）。
          if (window.fullscreen()) window.toggle_fullscreen();
          // d441：帮助面板与画中画互斥 —— 渲染线程也会在进小窗时收面板，但主线程
          // 镜像必须同步清零，否则 ESC/F1 会以为面板还开着（分层收起错乱）。
          if (help_open) {
            help_open = false;
            render.set_help(false);
          }
          pip_mode = true;
          render.set_pip(true);
          window.pos_size(&pip_x, &pip_y, &pip_w, &pip_h);
          window.set_floating(true);
          // d442：沿用本次运行最后一次拖拽缩放后的尺寸（未缩放过 = 420×236）
          window.set_window_size(pip_last_w, pip_last_h);
          window.move_to_workarea_corner(pip_last_w, pip_last_h);
          show_osd(3, 5);                           // d32：进入画中画反馈
        }
        break;
      }
      case UiIntent::Kind::PlayPause: {
        PlaybackSnapshot s = bus.snapshot();
        // ★d478：AirPlay 会话禁用（与底栏 d318 / 右键菜单 d322 同判定）。
        //   入口：舞台单击（三段式立即发/挂起待消歧都会走到这）。被禁用的功能
        //   不发命令、不弹暂停 OSD —— 意图消费点是所有 UI 入口的统一闸门。
        // ★d526：无会话（待机态舞台单击 / 空格键）同样静默 —— 与空格键入口同判定。
        if (s.source == CastSource::AirPlay || !s.has_session) break;
        DmrCommand c;
        c.type = s.state == TransportState::Playing ? DmrCommand::Type::Pause
                                                    : DmrCommand::Type::Play;
        player.on_command(c);
        show_osd(3, s.state == TransportState::Playing ? 2 : 1);  // d32：动作反馈
        break;
      }
      case UiIntent::Kind::Prev:
        // 无 playlist 概念（DMR 侧 Previous 恒 710），本地按钮无动作
        break;
      case UiIntent::Kind::Next: {
        // 与 DMR 层 Next action 同语义：有 next_uri 则切过去，否则无动作
        // （本地按钮不做 710 —— 那是 SOAP 侧的约定；按钮点了没反应即可）
        const PlaybackSnapshot s = bus.snapshot();
        if (!s.next_uri.empty()) {
          DmrCommand c;
          c.type = DmrCommand::Type::SetUri;
          c.uri = s.next_uri;
          c.metadata = s.next_metadata;
          player.on_command(c);
        }
        break;
      }
      case UiIntent::Kind::Stop: {
        // d158：停止键（无上/下一集数据时替换 prev/next 两键）——与 DMR 层 Stop action
        // 同语义：走 handle_stop（暂停 + STOPPED + 保持期）；无会话时按钮本就禁用。
        DmrCommand c;
        c.type = DmrCommand::Type::Stop;
        player.on_command(c);
        show_osd(3, 7);  // d32 动作反馈：7 = 停止
        break;
      }
      case UiIntent::Kind::Seek: {
        const PlaybackSnapshot s = bus.snapshot();
        DmrCommand c;
        c.type = DmrCommand::Type::Seek;
        c.seek_to = it.value;
        player.on_command(c);
        show_osd(2, it.value, it.value > s.position + 0.25 ? 1 : 0);  // d32：方向触发时定格
        break;
      }
      case UiIntent::Kind::Volume: {
        DmrCommand c;
        c.type = DmrCommand::Type::SetVolume;
        c.volume = (int)std::lround(it.value * 100);
        player.on_command(c);
        show_osd(1, c.volume);    // d28：音量条拖拽释放同样弹 OSD
        break;
      }
      case UiIntent::Kind::Mute: {
        DmrCommand c;
        c.type = DmrCommand::Type::SetMute;
        c.mute = it.flag;
        player.on_command(c);
        break;
      }
      case UiIntent::Kind::SkinChanged:  // d182
        apply_skin((int)std::lround(it.value));
        break;
      case UiIntent::Kind::WindowZoom:
        // v0.6.1 d346：右键菜单缩放档位（value = 百分比 50..500）。档位真值在
        // 主线程 zoom_pct，set_zoom 内部守卫可能拒绝（守卫态下窗口与档位不动），
        // 菜单勾选经 set_zoom → render.set_zoom 回推后自然对齐。
        set_zoom((int)std::lround(it.value));
        break;
      case UiIntent::Kind::DecodeMode:
        // v0.6.1 d353：解码方式选择（右键「解码」子菜单；value = 0 软解/1 自动/
        // 2 NVDEC/3 DXVA2）。d352 二值开关升级：真机证实 auto-safe 选中的
        // d3d11va-copy（本机双显卡，疑走 Intel 核显）花屏，提供 NVDEC（RTX 3080
        // 专用解码器）/DXVA2 备选。重载会重置渲染属性 → 按当前画面缩放/平移重放。
        {
          const int m = (int)std::lround(it.value);
          const bool applied = player.set_hwdec_mode(m);
          if (applied) {
            player.set_video_zoom(std::log2(video_zoom_pct / 100.0));
            player.set_video_pan(video_pan_x, video_pan_y);
            show_osd(3, decode_osd_id(m));
            FR_LOG_WARN("[APP] 解码方式 → {}（立即生效）",
                        m == 0 ? "软解" : m == 1 ? "自动" : m == 2 ? "NVDEC" : "DXVA2");
          } else {
            // ★d432：AirPlay 单 IDR 约束 —— 只记录，下次 SetUri 的 loadfile 前生效。
            show_osd(3, decode_pending_osd_id(m));
            FR_LOG_WARN("[APP] 解码方式 → {}（AirPlay 会话中挂起，下次投屏生效）",
                        m == 0 ? "软解" : m == 1 ? "自动" : m == 2 ? "NVDEC" : "DXVA2");
          }
        }
        break;
      case UiIntent::Kind::VideoZoomReset:
        // v0.6.1 d356：Ctrl+中键 = 画面缩放复位 100%（set_video_zoom 内含平移
        // 归零 + OSD kind6 + 无会话守卫；on_mouse_btn 在此之前定义，故经意图
        // 通道中转——lambda 前向引用坑第三次，d342/d350 同款）。
        set_video_zoom(100);
        break;
      case UiIntent::Kind::VideoZoom:
        // 右键菜单「画面缩放」档位（value = 百分比 50..500）。档位真值在主线程
        // video_zoom_pct，set_video_zoom 内部守卫（无会话）可能拒绝——守卫态下
        // 档位与勾选都不动；执行后经 render.set_video_zoom_pct 回推自然对齐。
        set_video_zoom((int)std::lround(it.value));
        break;
      case UiIntent::Kind::FitMode: {
        // d426：画面填充模式（右键「画面填充」子菜单；value = 0 自动/1 铺满/
        // 2 完整画面/3 拉伸）。持久偏好（区别于会话级的画面缩放，不随会话重置）：
        // 运行值 + 落盘 + 下发播放器（会话活跃立即生效，新会话由 handle_set_uri
        // 按模式下初值）+ OSD kind7 + 渲染线程勾选回推。
        const int m = std::clamp((int)std::lround(it.value), 0, 3);
        cfg.player_fit_mode = m;
        Config::patch(paths::config_file(), {{"player", "fit_mode", std::to_string(m)}});
        player.set_fit_mode(m);
        show_osd(7, (double)m);
        render.set_fit_mode(m);
        FR_LOG_INFO("[APP] 画面填充模式 = {}（已落盘）",
                    m == 0 ? "自动" : m == 1 ? "铺满" : m == 2 ? "完整画面" : "拉伸");
        break;
      }
      case UiIntent::Kind::Visualizer: {
        // d610：音频波纹类型（右键「音频波纹」子菜单；0 关 / 1..6 六型）。
        // 真值 = settings.json player.visualizer（缺省 = 1，见 d609）；此处运行值 +
        // 落盘（字符串）+ 回推渲染线程勾选镜像。有画面（镜像/视频）时不绘制，
        // 但配置照写——回到音频会话自动沿用（规格 §六）。
        const int v = std::clamp((int)std::lround(it.value), 0, 6);
        static const char* const kKeys[] = {"off",     "rings", "bars", "pulse",
                                            "dots",    "ripple", "glow"};
        cfg.player_visualizer = v;
        Config::patch(paths::config_file(), {{"player", "visualizer", kKeys[v]}});
        render.set_visualizer(v);
        FR_LOG_INFO("[APP] 音频波纹 = {}（已落盘）", kKeys[v]);
        break;
      }
      case UiIntent::Kind::ToggleHelp:
        // v0.6.1 d350：F1 帮助面板（F1/点击面板 → 统一经此切换，主线程持镜像）
        help_open = !help_open;
        render.set_help(help_open);
        // 帮助与其它浮层互斥：开帮助时收右键菜单（渲染线程 set_help 内连带）
        FR_LOG_INFO("[APP] 帮助面板 = {}", help_open);
        publish_wake();
        break;
      case UiIntent::Kind::Speed: {
        // d169：倍速选择 —— 落盘 player.speed、下发播放器、OSD 反馈。
        // ★d322/d478：AirPlay 回流倍速由追赶控制器接管 —— 按 d478 定则被禁用的
        //   功能零反馈：不发命令、不落盘、不弹 OSD。UI 按钮已灰显，此处兜底经
        //   右键/其它入口投递的意图。（d479 的 DLNA 直播门控随控制器一并撤除。）
        {
          const PlaybackSnapshot s = bus.snapshot();
          if (s.source == CastSource::AirPlay) break;
        }
        cfg.player_speed = it.value;
        {
          char raw[16];
          std::snprintf(raw, sizeof(raw), "%g", it.value);
          Config::patch(paths::config_file(), {{"player", "speed", raw}});
        }
        DmrCommand c;
        c.type = DmrCommand::Type::SetSpeed;
        c.speed = it.value;
        player.on_command(c);
        show_osd(4, it.value);  // d169：倍速反馈面板（kind4）
        break;
      }
      case UiIntent::Kind::Preview: {
        // 悬停进度条：请求目标位置缩略图（worker latest-wins，高频投递安全）
        const PlaybackSnapshot s = bus.snapshot();
        if (s.duration > 0 && !s.uri.empty() && thumb.ready())
          thumb.request(it.value * s.duration, s.uri);
        break;
      }
      case UiIntent::Kind::DismissMenu:
        // d45：ESC 关菜单（菜单没开 → 渲染线程自己回投 Close，不在主线程判断）
        render.request_menu_dismiss();
        break;
      case UiIntent::Kind::ClipboardPlay: {
        // d74：提示条「播放」——与投屏 SetUri 完全同管线（R1 语义：无条件
        // 接受 + 自动开播）。URL 真值 = 主线程持有的 clip_last_ok。
        if (clip_last_ok.empty()) break;
        DmrCommand c;
        c.type = DmrCommand::Type::SetUri;
        c.uri = clip_last_ok;
        player.on_command(c);
        clip_played_url = clip_last_ok;  // 10 分钟免打扰只记「播过的」
        clip_played_at = mono_now();
        in.clip_visible = false;  // 动作完成即收提示条（regions 侧同帧生效）
        publish_wake();
        break;
      }
      case UiIntent::Kind::ClipboardDismiss:
        in.clip_visible = false;
        publish_wake();
        break;
      case UiIntent::Kind::UiPrefChanged:
        // d146 R1：渲染线程已即时翻转勾选（本帧反馈）；这里补三件事 —— 运行值、
        // 落盘、日志。Config::patch 文本级修补（不洗掉用户手写的未知键），主线程唯一调用方。
        if (it.pref == (int)UiIntent::UiPref::ShowInfo) {
          cfg.ui_show_info = it.flag;
          Config::patch(paths::config_file(),
                        {{"ui", "show_info", it.flag ? "true" : "false"}});
          FR_LOG_INFO("[APP] 媒体信息徽章 = {}（已落盘）", it.flag);
        } else if (it.pref == (int)UiIntent::UiPref::CastAutoFullscreen) {
          cfg.ui_cast_auto_fullscreen = it.flag;
          Config::patch(paths::config_file(),
                        {{"ui", "cast_auto_fullscreen", it.flag ? "true" : "false"}});
          render.set_cast_auto_fullscreen(it.flag);
          FR_LOG_INFO("[APP] 投屏自动全屏 = {}（已落盘）", it.flag);
        } else if (it.pref == (int)UiIntent::UiPref::AlwaysOnTop) {
          // v0.6.1 d342：窗口置顶（右键菜单入口）。渲染线程已翻转勾选镜像，这里
          // 执行 + 落盘；apply_always_on_top 会把真值经 set_always_on_top 回推
          //（与渲染线程本地翻转结果一致，幂等）。
          apply_always_on_top(it.flag);
          Config::patch(paths::config_file(),
                        {{"ui", "always_on_top", it.flag ? "true" : "false"}});
          show_osd(3, it.flag ? 8 : 9);  // d32 动作反馈：8 置顶开 9 置顶关（d342）
          FR_LOG_INFO("[APP] 窗口置顶 = {}（已落盘）", it.flag);
        }
        break;
      case UiIntent::Kind::LanguageChanged:
        // d362 引入；d421 起无生产者（右键语言子菜单已撤）——分支保留作废条目，
        // 行为与托盘勾选一致（apply_language 幂等），误投也无副作用。
        apply_language(it.value < 0.5 ? i18n::Lang::ZhCn : i18n::Lang::EnUs);
        break;
      // —— v0.6.4 d460：更新弹窗按钮（渲染线程只投意图，I/O 全在主线程/工作线程）——
      case UiIntent::Kind::UpdateInstall:
        update_install_now();
        break;
      case UiIntent::Kind::UpdateDownload:
        update_begin_download();
        break;
      case UiIntent::Kind::UpdateLater:
        // 「稍后」只关闭当前弹窗；Ready 顶栏按钮仍在（不再有自动弹窗需要抑制）
        upd_sticky_error = false;
        update_close_dialog();
        break;
      case UiIntent::Kind::UpdateSkip:
        upd_manual_wait = false;
        upd_sticky_error = false;
        updater.skip_current_version();
        update_close_dialog();
        FR_LOG_INFO("[UPD] 用户跳过 v{}", upd_snap.latest_version);
        break;
      case UiIntent::Kind::UpdateRetry:
        update_start_manual_check();
        break;
      case UiIntent::Kind::UpdateOpenFolder:
        if (upd_snap.asset_path[0] != '\0')
          platform::open_containing_folder(upd_snap.asset_path);
        // 便携 ZIP/deb：打开目录后由用户手动完成覆盖/安装（Ready 按钮保持，可再次打开）
        update_close_dialog();
        break;
      case UiIntent::Kind::UpdateOpenPage:
        if (upd_snap.release_url[0] != '\0')
          platform::open_url(upd_snap.release_url);
        else if (upd_snap.asset_path[0] != '\0')
          platform::open_containing_folder(upd_snap.asset_path);
        update_close_dialog();
        break;
    }
    render.wake();
  };

  // —— d81 托盘（platform/tray；Win=Shell_NotifyIcon，Linux=SNI→XEmbed 探测）——
  // 回调全部在主线程触发（Win：GLFW 主循环泵托盘消息窗口）。菜单每次右键
  // 实时构建（标签随播放态/窗口可见态变化）；「退出」= 真退出，关窗 = 隐托盘。
  auto tray_toggle_window = [&] {
    if (glfwGetWindowAttrib(window.raw(), GLFW_VISIBLE)) {
      window.hide_window();
    } else {
      if (glfwGetWindowAttrib(window.raw(), GLFW_ICONIFIED)) glfwRestoreWindow(window.raw());
      // d186：所在屏若已关/不可用（如关掉副屏）→ 先迁移到可用屏再显示，避免显示在黑屏上
      MonitorInfo ms[8];
      const int n = collect_monitors(ms, 8);
      const int cur = window.monitor_index_of_window();
      bool cur_usable = false;
      for (int i = 0; i < n; ++i)
        if (ms[i].idx == cur) cur_usable = true;
      if (n > 0 && !cur_usable) {
        const MonitorInfo* tgt = pick_target(cfg, ms, n, -1);
        if (tgt) {
          if (window.fullscreen()) window.toggle_fullscreen();
          // d441：最大化态迁移必须还原，否则 apply_placement 改矩形时窗口仍带
          // maximized 标记（Win32 会把新尺寸当临时值，用户再点还原就跳回旧屏）。
          if (window.maximized()) window.toggle_maximized();
          apply_placement(window, *tgt, mem_for(cfg, tgt->fp));
          FR_LOG_INFO("[APP] 所在屏不可用（关屏/拔出）→ 迁移到屏 {}（{}×{}）", tgt->idx, tgt->w,
                      tgt->h);
        }
      }
      window.show_window();
    }
    publish_wake();  // 隐/显改变渲染可见性（隐窗后渲染线程可能沉睡）
  };
  window.on_close_request = [&] {
    // Alt+F4 / 系统关机广播：托盘可用 = 隐到托盘（同关窗语义）；否则默认关闭
    if (!tray_active) return false;
    window.hide_window();
    return true;
  };
  // d117：真退出的统一入口（托盘菜单「退出」与外部协议 tools/quit_app.py 共用）：
  // 先隐窗（d71 视觉秒退）再置 should_close，主循环退出后收尾段照常执行。
  window.on_quit_request = [&] {
    window.hide_window();
    glfwSetWindowShouldClose(window.raw(), GLFW_TRUE);
  };
  // FR_DBG_NO_TRAY=1：跳过托盘安装 → 走"常规窗口模式"（窗口常显）。
  // 只为诊断用：托盘模式下窗口隐着、swap 被 d91 闸门挡住，任何窗口截图都是黑的，
  // 没法肉眼核对画面（尤其"软件渲染到底出没出画"）。与 FR_DBG_SIZE/FR_DBG_DAMAGE 同族。
  // ★副作用（2026-09-17 用户实测踩到）：它同时改变**关闭语义** —— 没有托盘 ⇒
  //   `on_close_request` 返回 false、自绘 ✕ 走 `glfwSetWindowShouldClose` ⇒ **关窗即真退出**，
  //   而不是"隐到托盘"。诊断完记得去掉这个开关再让用户碰。
  const bool dbg_no_tray = std::getenv("FR_DBG_NO_TRAY") != nullptr;
  tray_active = !dbg_no_tray && tray::create(
      window.raw(), tr(i18n::StrId::TrayTooltip),  // d362：tooltip 随当前语言
      paths::asset_file("icons/app_32.png").c_str(),
      TrayCallbacks{
          .menu_provider =
              [&] {
                std::vector<TrayMenuItem> items;
                // v0.6.2 d362：托盘菜单标签走 i18n（menu_provider 每次打开实时
                // 构建，语言热切换后下一开即新语言，无需额外刷新）
                TrayMenuItem show;
                show.id = 1;
                show.label = glfwGetWindowAttrib(window.raw(), GLFW_VISIBLE)
                                 ? std::string(tr(i18n::StrId::TrayHide))
                                 : std::string(tr(i18n::StrId::TrayShow));
                items.push_back(show);
                items.push_back(TrayMenuItem::Sep());
                // v0.6.1 d342：窗口置顶勾选项（与右键菜单同真值 always_on_top）
                {
                  TrayMenuItem top;
                  top.id = 4;
                  top.label = tr(i18n::StrId::TrayAlwaysTop);
                  top.checked = always_on_top;
                  top.checkable = true;
                  items.push_back(top);
                }
                {  // d437：开机启动勾选（真值 = 系统启动项本身，不落 settings.json）
                  TrayMenuItem boot;
                  boot.id = 5;
                  boot.label = tr(i18n::StrId::TrayStartOnBoot);
                  boot.checked = autostart::enabled();
                  boot.checkable = true;
                  items.push_back(boot);
                }
                {  // v0.6.4 d459：自动更新入口。菜单每次打开实时取快照（O(1) 复制），
                  // 检查/下载/安装中禁用，就绪显示安装入口，手动检查完短暂显示"已是最新"。
                  const fr::update::UpdateSnapshot us = updater.snapshot();
                  const long long now_s =
                      std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
                  TrayMenuItem up;
                  up.id = 6;
                  up.label = tr(i18n::StrId::UpdTrayCheck);
                  switch (us.state) {
                    case fr::update::UpdateState::Checking:
                      up.label = tr(i18n::StrId::UpdTrayChecking);
                      up.enabled = false;
                      break;
                    case fr::update::UpdateState::Downloading:
                      up.label = i18n::trf(
                          i18n::StrId::UpdTrayDownloadingFmt,
                          {std::to_string(std::max(0, us.progress_percent)).c_str()});
                      up.enabled = false;
                      break;
                    case fr::update::UpdateState::Installing:
                      up.label = tr(i18n::StrId::UpdTrayInstalling);
                      up.enabled = false;
                      break;
                    case fr::update::UpdateState::Ready:
                      up.label =
                          i18n::trf(i18n::StrId::UpdTrayReadyFmt, {us.latest_version});
                      break;
                    case fr::update::UpdateState::ManualOnly:
                      if (us.download_available) {
                        up.label = i18n::trf(i18n::StrId::UpdTrayDownloadFmt,
                                             {us.latest_version});
                      }
                      break;
                    case fr::update::UpdateState::UpToDate:
                      // 仅手动检查后 10s 内显示，避免常驻占用菜单项
                      //（纯动作文案不带版本号——托盘是动作入口，数据反馈在弹窗 d534）
                      if (us.last_check_manual && us.last_check_at > 0 &&
                          now_s - us.last_check_at <= 10) {
                        up.label = tr(i18n::StrId::UpdTrayUpToDate);
                      }
                      break;
                    default:
                      break;
                  }
                  items.push_back(up);
                }
                items.push_back(TrayMenuItem::Sep());
                {  // d146 R4：投屏窗口 —— 每块可用屏一项（选屏判断失手时的人工兜底硬保障）
                  MonitorInfo ms[8];
                  const int n2 = collect_monitors(ms, 8);
                  for (int i = 0; i < n2; ++i) {
                    TrayMenuItem mw;
                    mw.id = 100 + ms[i].idx;
                    // d362：整句带占位（语序差异交给 trf 的 "{}" 顺序替换）
                    mw.label = i18n::trf(
                        i18n::StrId::TrayCastScreenFmt,
                        {std::to_string(i + 1).c_str(), std::to_string(ms[i].w).c_str(),
                         std::to_string(ms[i].h).c_str(),
                         ms[i].primary ? tr(i18n::StrId::TrayPrimary) : ""});
                    items.push_back(mw);
                  }
                  if (n2 > 0) items.push_back(TrayMenuItem::Sep());
                }
                // d185：按用户要求，托盘右键菜单**去掉皮肤选择项**（改由顶栏皮肤按钮 / 右键菜单承载）。
                // 仅保留「重载皮肤」这一功能性入口（热重载用户目录），它不是"皮肤选择"。
                {
                  TrayMenuItem rl;
                  rl.id = 900;
                  rl.label = tr(i18n::StrId::TrayReloadSkin);
                  items.push_back(rl);
                }
                // v0.6.2 d362：语言勾选组（两项平铺）。SNI dbusmenu 菜单为严格
                // 平铺结构（tray_sni_linux.cpp，id=index+1 映射），真子菜单需重写
                // 其序列化且本机不可验 —— 托盘侧用平铺勾选对替代右键菜单的语言
                // 子菜单（语义等价：勾选态镜像 i18n::lang，激活走 apply_language）。
                {
                  TrayMenuItem lz;
                  lz.id = 20;
                  lz.label = tr(i18n::StrId::LangZhName);
                  lz.checked = i18n::lang() == i18n::Lang::ZhCn;
                  lz.checkable = true;
                  items.push_back(lz);
                  TrayMenuItem le;
                  le.id = 21;
                  le.label = tr(i18n::StrId::LangEnName);
                  le.checked = i18n::lang() == i18n::Lang::EnUs;
                  le.checkable = true;
                  items.push_back(le);
                }
                TrayMenuItem quit;
                quit.id = -1;
                quit.label = tr(i18n::StrId::TrayQuit);
                items.push_back(quit);
                return items;
              },
          .on_menu_action =
              [&](int id) {
                switch (id) {
                  case 1:
                    tray_toggle_window();
                    break;
                  case 4:  // v0.6.1 d342：托盘切换窗口置顶（toggle_always_on_top 内含落盘+OSD）
                    toggle_always_on_top();
                    break;
                  case 5: {  // d437：开机启动（真值 = 系统启动项；写入失败不弹「开」）
                    const bool want = !autostart::enabled();
                    if (autostart::set_enabled(want) && autostart::enabled() == want) {
                      show_osd(3, want ? 20 : 21);
                      FR_LOG_INFO("[APP] 开机启动 = {}（系统启动项已{}）", want ? "开" : "关",
                                  want ? "写入" : "移除");
                    } else {
                      FR_LOG_WARN("[APP] 开机启动 = {} 设置失败（系统启动项不可写）",
                                  want ? "开" : "关");
                    }
                    break;
                  }
                  case 20:  // v0.6.2 d362：托盘语言勾选（apply_language 内含落盘+tooltip+重绘）
                    apply_language(i18n::Lang::ZhCn);
                    break;
                  case 21:
                    apply_language(i18n::Lang::EnUs);
                    break;
                  case 6: {  // v0.6.4 d459/d460：更新入口（手动检查 / 待确认下载 / 就绪）
                    const fr::update::UpdateSnapshot us = updater.snapshot();
                    upd_snap = us;
                    const bool cast_active = bus.snapshot().has_session;
                    if (us.state == fr::update::UpdateState::Ready) {
                      // 用户主动点托盘：显窗 + 直接弹安装卡（不受「稍后」抑制）
                      ensure_window_shown(window);
                      upd_sticky_error = false;
                      update_apply(us, cast_active);
                      update_open_dialog();
                    } else if (us.state == fr::update::UpdateState::ManualOnly &&
                               us.download_available) {
                      // 主动确认下载：打开弹窗展示下载进度
                      ensure_window_shown(window);
                      update_apply(us, cast_active);
                      update_open_dialog();
                      update_begin_download();
                    } else if (us.state == fr::update::UpdateState::Checking ||
                               us.state == fr::update::UpdateState::Downloading ||
                               us.state == fr::update::UpdateState::Installing) {
                      // 菜单项在这些状态本应禁用；误点也只呈现当前进度，不重复发请求
                      ensure_window_shown(window);
                      update_apply(us, cast_active);
                      update_open_dialog();
                    } else {
                      update_start_manual_check();
                    }
                    break;
                  }
                  case -1:  // 退出：统一走 on_quit_request（隐窗 + 置关闭，d117）
                    if (window.on_quit_request) window.on_quit_request();
                    break;
                  default:
                    if (id == 900) {  // d183/d185：重载皮肤（托盘仅保留此功能入口）
                      reload_skins();
                      break;
                    }
                    if (id >= 100) {  // d146 R4：托盘「投到屏幕 N」→ 迁移窗口到指定屏
                      MonitorInfo ms[8];
                      const int n2 = collect_monitors(ms, 8);
                      for (int i = 0; i < n2; ++i) {
                        if (ms[i].idx != id - 100) continue;
                        if (window.fullscreen()) window.toggle_fullscreen();
                        if (window.maximized()) window.toggle_maximized();
                        apply_placement(window, ms[i], mem_for(cfg, ms[i].fp));
                        ensure_window_shown(window);
                        publish_wake();
                        break;
                      }
                    }
                    break;
                }
              },
          .on_toggle_window =
              [&] {
                tray_toggle_window();
              },
      });
  if (tray_active) {
    FR_LOG_INFO("[APP] 托盘模式：启动即隐窗（托盘唤回），关窗=隐托盘，退出走托盘菜单");
  } else {    // 托盘没装上：恢复显示窗口（启动隐窗只为消除初始化闪现）
    window.show_window();
    FR_LOG_INFO("[APP] 无托盘：常规窗口模式");
  }

  // —— d146 R2/R3/R4：投屏呈现管线（cast 事件 → 2s 防抖 → P1 选屏 → P2 摆位
  //     → P3 显示 → P4 自动全屏；P5 记忆写回在主循环几何去抖段 + 退出兜底）——
  std::string cast_last_uri;   // 上次管线触发的 URI（去 #fragment）
  double cast_last_at = -1e9;
  auto run_cast_pipeline = [&](const CastEvent& ce) {
    const double tnow = mono_now();
    const size_t frag = ce.uri.find('#');
    const std::string u = frag == std::string::npos ? ce.uri : ce.uri.substr(0, frag);
    if (!u.empty() && u == cast_last_uri && tnow - cast_last_at < 2.0) {
      FR_LOG_INFO("[CAST] 2s 内重复推送，合并（duplicate={}）", ce.duplicate);
      return;  // d144 实证控制点 390ms 连推；合并后不重复触发显窗/全屏
    }
    cast_last_uri = u;
    cast_last_at = tnow;
    FR_LOG_INFO("[CAST] 呈现管线触发 duplicate={} uri={}", ce.duplicate, ce.uri);
    if (pip_mode) {
      // d366（用户拍板）：画中画重投屏**不退回窗口模式** —— 小窗原地续播新流。
      // 仅兜底显窗（R3：投屏必现画面，覆盖托盘隐窗态）；不做选屏/摆位/自动全屏
      //（P1–P4 是窗口形态语义，会把 420×236 恒置顶小窗打回常规窗）。
      FR_LOG_INFO("[CAST] 画中画重投屏：原地续播，不改窗口形态");
      ensure_window_shown(window);
      publish_wake();
      return;
    }
    MonitorInfo ms[8];
    const int n = collect_monitors(ms, 8);
    const int cur = window.monitor_index_of_window();
    const bool visible = glfwGetWindowAttrib(window.raw(), GLFW_VISIBLE) &&
                         !glfwGetWindowAttrib(window.raw(), GLFW_ICONIFIED);
    const MonitorInfo* target = pick_target(cfg, ms, n, cur);
    if (window.fullscreen()) {
      // 已全屏：目标屏 = 当前屏 ⇒ 不动作（不闪屏）；目标屏不同 ⇒ 退全屏再迁移
      if (!target || target->idx == cur) {
        FR_LOG_INFO("[CAST] 已全屏且目标屏未变，无动作");
        return;
      }
      window.toggle_fullscreen();
    }
    if (!target) {
      if (!visible) window.show_window();  // 无可用屏：至少把窗口显出来（R3）
      publish_wake();
      return;
    }
    if (!visible || target->idx != cur) {
      if (window.maximized()) window.toggle_maximized();  // 最大化先还原再摆位
      apply_placement(window, *target, mem_for(cfg, target->fp));
    }
    ensure_window_shown(window);  // P3：显窗无条件（R3）；面板不弹（d36 语义保持）
    if (cfg.ui_cast_auto_fullscreen && !window.fullscreen())
      window.enter_fullscreen_on(target->idx);  // P4：已在目标屏全屏 = no-op（不闪屏）
    publish_wake();  // d47：显窗/形态变化必须自行发布+唤醒
    FR_LOG_INFO("[CAST] 目标屏 {}（{}×{}）摆位完成", target->idx, target->w, target->h);
  };
  // d146：显示器拓扑变化自愈 —— 窗口可见但所在屏已被拔/失效 → 按 prefer 链迁移
  //（glfwSetMonitorCallback 在主线程 poll_events 内回调，可安全触碰窗口）。
  window.on_monitors_changed = [&](int) {
    if (!glfwGetWindowAttrib(window.raw(), GLFW_VISIBLE)) return;
    if (window.monitor_index_of_window() >= 0) return;  // 所在屏仍可用
    MonitorInfo ms[8];
    const int n = collect_monitors(ms, 8);
    const MonitorInfo* tgt = pick_target(cfg, ms, n, -1);
    if (!tgt) return;
    if (window.maximized()) window.toggle_maximized();
    apply_placement(window, *tgt, mem_for(cfg, tgt->fp));
    publish_wake();
    FR_LOG_WARN("[APP] 所在屏已失效 → 迁移到屏 {}（{}×{}）", tgt->idx, tgt->w, tgt->h);
  };

  // —— 主循环（消息线程）——
  // d47 按需发布基准：上次发布给渲染线程的输入与快照版本（见主循环步骤 8）
  ViewInput last_pub_{};
  uint64_t last_pub_ver = 0;
  // d52：主循环快照也按版本缓存（d50 渲染侧同款）——每轮 bus.snapshot() 的
  // mutex + 多字符串整份拷贝改为版本不变时复用缓存。
  PlaybackSnapshot snap_cache{};
  uint64_t snap_ver_seen = 0;
  // d146 P5：窗口几何去抖持久化状态（变化后静止 800ms 才落盘，拖动过程不写盘）
  int geo_x = 0, geo_y = 0, geo_w = 0, geo_h = 0;
  bool geo_fs = false, geo_mx = false, geo_valid = false, geo_dirty = false;
  double geo_settle_at = 0;
  // d163：音量/静音去抖持久化（同 P5 口径：变化后静止 800ms 才落盘）
  int vol_last = cfg.player_volume;
  bool mute_last = cfg.player_muted;
  bool vol_dirty = false;
  double vol_settle_at = 0;
  // ★d282：看门狗验收钩子（一次性）——"卡死自动落 dump"这条能力必须能被证伪，
  //   否则只是一段没人跑过的代码。FR_TEST_HANG_MS=8000 启动 ⇒ 主线程在首轮
  //   人工睡 8s ⇒ 期望 logs/hang-*.dmp + [HANG] 日志（Windows 约 5s 才把窗口
  //   标成"未响应"，故该值必须 > 看门狗阈值 5000）。
  int test_hang_ms = 0;
  if (const char* v = getenv("FR_TEST_HANG_MS")) test_hang_ms = atoi(v);
  const double main_t0 = mono_now();  // ★d523：--quit-after 的计时基准
  while (!window.should_close()) {
    const double now = mono_now();
    crash_dump::beat();  // ★d282：主线程心跳（卡死看门狗的唯一判据源；一次原子写）
    if (quit_after_sec > 0 && now - main_t0 >= quit_after_sec) {  // ★d523 调试开关
      quit_after_sec = 0;  // 只触发一次
      if (window.on_quit_request) window.on_quit_request();
    }
    if (test_hang_ms > 0) {
      const int ms = test_hang_ms;
      test_hang_ms = 0;
      FR_LOG_WARN("[APP] d282 测试钩子：主线程人工卡死 {}ms（验收看门狗）", ms);
      std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }
    in.now = now;  // 无输入也推进（idle 淡出用）
    double dt = now - prev_now;
    prev_now = now;
    if (dt < 0 || dt > 0.1) dt = 0.1;
    in.dt = (float)dt;

    // 1) DMR 命令 → 状态机（先命令后泵，保证 SetURI 当帧生效）
    //    d36：DMR 命令（含投屏进入）**不再唤醒面板** —— 面板唯一唤醒 = 鼠标移动。
    //    旧逻辑刷 last_input 会让手机一投屏/一控制就弹两栏，违背沉浸设计；
    //    用户感知反馈由 OSD 承担（手机调音量有音量 OSD）。
    for (auto& c : bus.drain_commands()) {
      player.on_command(c);
    }
    // ★d432：挂起解码档已随本次 SetUri 的 loadfile 生效 → 补一次「已生效」OSD。
    if (const int m = player.take_hwdec_applied_notice(); m >= 0)
      show_osd(3, decode_osd_id(m));
    // 2) 状态机泵（后端事件 → 转移 + 快照发布）
    // ★d281：先把「舞台宽高比」交给播放器（镜像自适应填充判据）。舞台 = 窗口逻辑尺寸
    //   − 顶栏（顶栏只在非全屏时占位，与 render_loop.cpp 的 stage_top 同一规则）。
    //   只读窗口属性、只写播放器一个 double，无锁无分配；窗口缩放/全屏切换即时生效。
    {
      const double sw = (double)window.logical_width();
      const double sh = (double)window.logical_height() -
                        (window.fullscreen() ? 0.0 : (double)theme.layout.topBarH);
      player.set_stage_aspect(sh > 1.0 ? sw / sh : 0.0);
    }
    player.tick(now);
    // 3) DMR 差量 NOTIFY
    dmr.tick();
#ifdef FR_AIRPLAY
    // 3.5) AirPlay 心跳看门狗 + 事件面（d269 M0：事件只打日志，UI 徽章随 M2 接线）
    airplay.tick();
    for (const auto& ev : bus.drain_airplay()) {
      switch (ev.kind) {
        case AirplayEvent::Kind::Pin:
          FR_LOG_INFO("[APP] AirPlay 配对码 {}", ev.pin);
          break;
        case AirplayEvent::Kind::ClientConnected:
          FR_LOG_INFO("[APP] AirPlay 客户端已连接");
          break;
        case AirplayEvent::Kind::ClientDisconnected:
          FR_LOG_INFO("[APP] AirPlay 客户端已断开");
          break;
        case AirplayEvent::Kind::MirrorStarted:
          FR_LOG_INFO("[APP] AirPlay 镜像开始");
          // 抢占仲裁：AirPlay 与 DLNA 共用同一条播放后端（media_sink 契约）。
          // 镜像开始时若还挂着上一场投屏会话，先把它按 Stop 收尾（固化进度 + 发最终
          // NOTIFY），避免两路同时往一条管线里灌：真机症状是旧 VOD 管线吃掉 AirPlay
          // 首帧 IDR，随后 live 建链却永远等不到关键帧（帧在进、0 出画、窗口透明）。
          // ★d671：快照里已是 AirPlay 会话时**不能** Stop —— 那就是本场镜像自己
          //   （本事件滞后于自己的 SetUri，主线程稍有卡顿就会同批到达）。真机 22:23
          //   实测：Stop 把刚建好的会话打成 Stopped，AirPlay 侧随即「整栈重启」踢掉
          //   手机，用户看到的就是投了一次屏、始终没有画面。
          if (bus.snapshot().has_session && bus.snapshot().source != CastSource::AirPlay) {
            DmrCommand stop;
            stop.type = DmrCommand::Type::Stop;
            stop.source = CastSource::AirPlay;
            bus.publish_dmr(stop);
            FR_LOG_INFO("[APP] 抢占：上一场投屏会话先收尾（AirPlay 镜像接管画面）");
          }
          break;
        case AirplayEvent::Kind::MirrorStopped:
          FR_LOG_INFO("[APP] AirPlay 镜像结束");
          break;
      }
    }
#endif
    // 3.7) 网络自愈（★d510）：变化置脏 → 2s 防抖合并 → 快照对比 → 变了才动。
    //      60s 轮询兜底与系统事件共用同一盏脏灯；防抖窗内后续事件免费并入。
    if (platform::net_watch_consume() || now >= net_poll_at) {
      if (now >= net_poll_at) net_poll_at = now + 60.0;
      if (!net_dirty) {
        net_dirty = true;
        net_dirty_at = now;
      }
    }
    if (net_dirty && now - net_dirty_at >= 2.0) {
      net_dirty = false;
      const std::string fp = net_fingerprint();
      if (fp != net_fp) {
        FR_LOG_INFO("[APP] 网络接口快照变化：{} → {}", net_fp, fp);
        net_fp = fp;
        if (bus.snapshot().has_session) {
          // 投屏会话中不拆栈（GENA 订阅/SSDP 在场会被整栈重建打断）；
          // 会话结束（含网络断导致的自然停止）下一帧自动补做。
          net_pending = true;
          FR_LOG_INFO("[APP] 投屏会话进行中，协议栈重建暂缓到会话结束");
        } else {
          net_rebuild();
        }
      }
    }
    if (net_pending && !bus.snapshot().has_session) {
      net_pending = false;
      FR_LOG_INFO("[APP] 会话已结束，执行暂缓的协议栈重建");
      net_rebuild();
    }
    // 4) 窗口事件（模态循环会在此阻塞，但渲染线程不受影响）
    window.poll_events();
    tray::poll();  // d81：Linux 托盘图标窗口 X 事件（Win 空操作）

    // 5) 渲染线程投来的用户意图
    for (auto& it : channel.drain_intents()) exec_intent(it);

    // 5.5) d146：投屏呈现管线（P1–P4；P5 写回在 7.5 几何去抖段 + 退出兜底）
    for (const auto& ce : bus.drain_casts()) run_cast_pipeline(ce);

    // 6) 画中画：单击（原地快速弹起）恢复窗口的判定在 on_mouse_btn（经意图队列回来）；
    //    这里只做两件事：按住 200ms 未弹起 → 判定拖动；出现过画面后又消失也退回大窗。
    //    d47：快照本轮只取一次（tick 之后），pip 判定 / 忙碌判定 / 等待时长共用。
    pip_hold_check();
    // 6.5) d74 剪贴板：探测结果入池 → 提示条；无事件平台 1s 轮询兜底
    if (cfg.clipboard_play) {
      if (!clip_event_mode && now - clip_poll_at > 1.0) {
        clip_poll_at = now;
        clip_on_text(clipboard::get_text(window.raw()));
      }
      std::vector<UrlProbe::Result> probe_out;
      url_probe.drain_results(probe_out);
      for (const auto& r : probe_out) {
        if (!r.playable) {
          FR_LOG_INFO("[CLIP] 探测不可播（分享页/死链/无轨道）{}", r.url);
          continue;
        }
        clip_last_ok = r.url;
        std::snprintf(in.clip_url, sizeof(in.clip_url), "%s", r.url.c_str());
        in.clip_url[sizeof(in.clip_url) - 1] = '\0';
        in.clip_visible = true;
        in.clip_at = now;   // 重新计时（新链接替换旧提示条）
        publish_wake();
        FR_LOG_INFO("[CLIP] 可播链接 → 提示条 {}", r.url);
      }
    }
    // d52：版本不变复用缓存（版本由 publish_player 唯一写点推进，版本同 = 内容同）
    PlaybackSnapshot snap_new;
    {
      const uint64_t ver = bus.snapshot_version();
      if (ver != snap_ver_seen) {
        snap_new = bus.snapshot();
        snap_cache = snap_new;
        snap_ver_seen = ver;
      }
    }
    // d562：版本未变直接引用缓存（主循环活跃期 ~125 次/秒，旧写法每轮整份拷贝 6 个字符串）
    const PlaybackSnapshot& snap = snap_cache;
    // 6.7) v0.6.4 d460：更新快照 → 弹窗（O(1) 复制；网络/哈希/写盘全在工作线程）
    {
      upd_snap = updater.snapshot();
      const bool cast_active = snap.has_session;
      // 手动检查收口：check_seq 每完成一次检查 +1（成功/失败都算）；服务预算 45s，
      // 这里再留 5s 余量兜底（防手动请求被 30s 去重合并后无人推进）。
      const bool manual_done = upd_manual_wait && upd_snap.check_seq != upd_manual_seq;
      const bool manual_timeout = upd_manual_wait && now - upd_manual_at > 50.0;
      if (manual_done || manual_timeout) {
        upd_manual_wait = false;
        if ((upd_snap.state == fr::update::UpdateState::UpToDate ||
             upd_snap.state == fr::update::UpdateState::Skipped) &&
            update_ui.prompt)
          upd_result_at = now;  // 手动「已是最新/已跳过」结果卡 5s 后自动收
        if (manual_timeout && upd_snap.state == fr::update::UpdateState::Checking) {
          upd_sticky_error = true;
          update_ui.stage = UpdateStage::Failed;
          update_ui.can_retry = true;
          upd_copy(update_ui.error, sizeof(update_ui.error),
                   upd_error_text(fr::update::UpdateError::Network).c_str());
          update_sync_input();
          publish_wake();
        }
      }
      if (!upd_sticky_error) {
        update_apply(upd_snap, cast_active);
        update_sync_input();  // 只写主线程缓冲；发布交给步骤 8 的按需闸门
      }
      // v0.6.4 d464：自动检查/下载全程静默，Ready 不再自动弹窗 —— 就绪只由顶栏
      // 更新按钮提示（窗口隐藏/全屏时用户从托盘「安装更新 vX」主动打开弹窗）。
      if (update_ui.prompt && upd_result_at >= 0 && now - upd_result_at >= 5.0)
        update_close_dialog();
    }
    // v0.6.1 d350：会话边沿 → 画面缩放/平移重置（mpv 侧 load_uri 已重置属性，
    // 这里同步 main 侧状态）。会话从无到有、或会话内 URI 变化（新投屏接管/
    // 下一集）都算新会话；暂停/恢复/进度更新不触发。
    {
      static bool prev_session = false;
      static std::string prev_uri;
      if ((snap.has_session != prev_session ||
           (snap.has_session && snap.uri != prev_uri)) &&
          (video_zoom_pct != 100 || video_pan_x != 0.0 || video_pan_y != 0.0)) {
        video_zoom_pct = 100;
        video_pan_x = video_pan_y = 0.0;
        render.set_video_zoom_pct(100);  // 右键菜单勾选镜像同步（否则残留旧档勾选）
        FR_LOG_INFO("[APP] 会话变化 → 画面缩放重置 100%");
      }
      prev_session = snap.has_session;
      prev_uri = snap.uri;
    }
    // d368（用户拍板）：画中画不再随「画面消失」（播放结束/停止）自动退回
    // 窗口模式 —— 与 d366 重投屏原地续播同构：小窗空态（EmptyWaiting 待机
    // 画面）持续等待下一轮投屏；退出画中画只走手动单击小窗。
    // 原 pip_had_picture 自动退出逻辑随之移除（变量已删）。

    // 7) 面板醒睡推进 + 光标显隐（d36）
    //    转睡：idle 超过显示+淡出时长后进入睡眠，防抖基准点重置为当前位置。
    //    光标隐藏前提（用户定值，两条件叠加）：全屏 && 鼠标在窗口客户区内；
    //    且面板已 idle、不在底栏热区带、无按住交互。窗口态永不藏光标。
    if (chrome_awake && now - in.last_input >= theme.layout.idleHideSec + theme.layout.fadeSec) {
      chrome_awake = false;
      wake_ax = in.mx;
      wake_ay = in.my;
    }
    {
      const auto& L = theme.layout;
      const bool over_bar = in.my >= (float)window.logical_height() - 2.f * L.botBarH;
      const bool busy = in.down || pip_pressed;
      const bool want_hide = window.fullscreen() && mouse_inside &&
                             now - in.last_input >= L.idleHideSec &&
                             !over_bar && !busy;
      if (want_hide != cursor_hidden) {
        cursor_hidden = want_hide;
        window.set_cursor_visible(!want_hide);
      }
    }

    // 7.5) d146 P5：几何变化检测 + 去抖落盘（画中画小窗不记，避免污染按屏记忆；
    //      变化帧只刷新基准与结算时刻，静止 800ms 后的下一轮才真正写盘）
    // d439：全屏/最大化也不落盘 —— pos_size 给的是系统最大化矩形（非用户还原矩形），
    // 写进按屏记忆会把下次启动的普通窗口撑满屏幕。退出后恢复正常跟踪。
    if (!pip_mode && !window.fullscreen() && !window.maximized()) {
      int wx, wy, ww, wh;
      window.pos_size(&wx, &wy, &ww, &wh);
      const bool fs = window.fullscreen(), mx = window.maximized();
      if (!geo_valid || wx != geo_x || wy != geo_y || ww != geo_w || wh != geo_h ||
          fs != geo_fs || mx != geo_mx) {
        geo_x = wx;
        geo_y = wy;
        geo_w = ww;
        geo_h = wh;
        geo_fs = fs;
        geo_mx = mx;
        geo_valid = true;
        geo_dirty = true;
        geo_settle_at = now + 0.8;
      } else if (geo_dirty && now >= geo_settle_at &&
                 window.monitor_index_of_window() >= 0) {
        geo_dirty = false;
        save_window_geometry(cfg, window, paths::config_file());
      }
    }

    // 7.6) d163：音量/静音变化检测 + 去抖落盘（音量条拖动每秒几十个 SetVolume，
    //      静止 800ms 写一次；Config::patch 键不变不写盘）
    if (snap.volume != vol_last || snap.muted != mute_last) {
      vol_last = snap.volume;
      mute_last = snap.muted;
      vol_dirty = true;
      vol_settle_at = now + 0.8;
    } else if (vol_dirty && now >= vol_settle_at) {
      vol_dirty = false;
      cfg.player_volume = vol_last;
      cfg.player_muted = mute_last;
      Config::patch(paths::config_file(),
                    {{"player", "volume", std::to_string(vol_last)},
                     {"player", "muted", mute_last ? "true" : "false"}});
      FR_LOG_INFO("[APP] 音量 = {}{}（已落盘）", vol_last, mute_last ? " 静音" : "");
    }

    // 8) 发布输入给渲染线程 —— d47 改按需：渲染线程每帧自算 in.now/dt/fullscreen/
    //    maximized/win_radius/窗口尺寸，主线程循环里唯一会变的是 `in`（所有改动点
    //    已各自 publish_wake）与播放快照（tick 推进，版本号检测）。静默期零发布
    //    零唤醒 —— 这就是原"每 8ms 无条件 publish+wake"双线程空转的主消减点。
    //    last_pub_ = 上次发布时的主线程输入；input_changed 与渲染线程脏判定共用
    //    字段表，另补 down_right（主线程→渲染线程的唯一携带者，菜单边沿依赖）。
    {
      const uint64_t ver = bus.snapshot_version();
      if (ver != last_pub_ver || input_changed(in, last_pub_) ||
          in.down_right != last_pub_.down_right) {
        channel.publish();
        render.wake();
        last_pub_ver = ver;
        last_pub_ = in;
      }
    }

    // 9) 等事件（不 busy loop）。d47 改自适应：输入/窗口事件与 publish_wake 的
    //    post 都会即时打断等待，放宽的只是"主线程巡检"粒度（命令处理/状态机泵/
    //    防抖判定）。播放/转场中保持 8ms（手机控制的反馈延迟不变）；
    //    面板睡眠且无播放的静默期 50ms（命令/位置感知延迟 ≤50ms，无感）。
    const bool main_busy =
        chrome_awake || pip_mode || snap.state == TransportState::Playing ||
        snap.state == TransportState::Transitioning;
    // ★d671：单轮耗时留证 —— 主线程一旦被某一步阻塞，DMR/AirPlay 命令全部压到阻塞
    //   结束后才处理（真机 22:23 实测压了 10.7s：镜像首帧已到，SetUri 却晚了 10s 才
    //   生效，期间手机端还以为投屏没成功）。看门狗抓不到这类"短暂但致命"的阻塞
    //   （窗口仍在泵消息 → IsHungAppWindow 为假），只能靠这行耗时记录定位。
    const double work_ms = (mono_now() - now) * 1000.0;
    if (work_ms > 1000.0)
      FR_LOG_WARN("[APP] 主循环单轮耗时 {:.0f}ms（命令/状态机/窗口事件被整体推迟）",
                  work_ms);
    glfwWaitEventsTimeout(main_busy ? 0.008 : 0.05);
  }

  // —— 收尾 ——
  // ★d282：先停心跳看门狗 —— 收尾阶段本就会长时间停心跳（拆 GL/驱动、等 join），
  //   若不先停，它会把"正常的慢退出"当成卡死抓一堆 dump（d150 那种真僵尸另有
  //   window_is_hung 的"窗口已销毁 ⇒ 视为卡死"判据兜着，不靠误报）。
  crash_dump::stop_hang_watchdog();
  // d68 §5：Alt+F4 / 系统关机等不经 Close 意图的关闭路径同样先隐窗（幂等；
  // Close 意图路径在 exec_intent 里已隐），网络收尾照旧在后台执行。
  window.hide_window();
  tray::remove();        // d81：撤托盘图标（真退出的唯一路径已到，隐托盘态同达此处）
  url_probe.shutdown();  // d74：探测 worker + 后端句柄（在 player.shutdown 前后皆可，无共享状态）
  // d146 P5：退出兜底 —— 几何再落盘一次（去抖可能还没到点）
  // d439：画中画 / 全屏 / 最大化态下当前矩形不是用户认可的普通窗口矩形，不落盘。
  if (geo_valid && !pip_mode && !window.fullscreen() && !window.maximized() &&
      window.monitor_index_of_window() >= 0)
    save_window_geometry(cfg, window, paths::config_file());
  // d163：音量/静音兜底再落盘一次（去抖可能还没到点）
  if (vol_dirty) {
    Config::patch(paths::config_file(),
                  {{"player", "volume", std::to_string(vol_last)},
                   {"player", "muted", mute_last ? "true" : "false"}});
  }
  // 顺序关键：先停渲染线程（释放 GL 资源、交还上下文），再动窗口/播放器。
  // ★d523：渲染线程可能僵死在 Wayland/EGL 交换里（合成器停发帧回调 →
  // eglSwapBuffers 永不返回，真机实锤）—— join 限时 5s，超时放弃等待，收尾
  // 段尾部走 std::_Exit 强制退出（GL/GStreamer 终结会与卡死线程互踩，全部跳过）。
  const bool render_joined = render.stop();
  thumb.shutdown();  // 渲染线程已停（或已放弃等待），不再读结果槽；先停 worker 再销毁 mpv

#ifdef FR_AIRPLAY
  // d269：先拆 AirPlay（raop_destroy 含 httpd 停止 + mDNS goodbye 发 farewell），
  // 再收尾播放后端/DMR —— 断连事件先于播放侧停止，避免 lib 回调线程撞上 shutdown。
  airplay.stop();
#endif

  // 任何形式的窗口关闭都推送"投屏结束"：
  // Stop（R5 进度快照固化）→ STOPPED → dmr.tick 冲出最终 NOTIFY → BYEBYE
  fake_live_run.store(false, std::memory_order_release);
  if (fake_live_thr.joinable()) fake_live_thr.join();
  {
    DmrCommand stop_cmd;
    stop_cmd.type = DmrCommand::Type::Stop;
    player.on_command(stop_cmd);
    player.tick(mono_now());
    dmr.tick();
  }
  keep_awake::set(false);
  dmr.stop();
  if (render_joined) {
    // ★d523：渲染线程僵死时跳过 —— 后端销毁需等渲染线程让出
    // render context（卡死的线程永远等不到）；音频由 _Exit 随进程终止。
    player.shutdown();
  }
  // d459：先取消更新网络/下载并 join（.part 保留），再关日志。
  updater.stop();
  platform::net_watch_stop();  // ★d510：回收网络监听线程/句柄
  if (!render_joined) {
    FR_LOG_WARN("[APP] 渲染线程僵死，强制退出（音频随进程终止；GL/窗口不清理）");
    spdlog::default_logger()->flush();
    std::_Exit(0);  // 不走 window.destroy()/glfwTerminate —— 与卡死线程互踩
  }
  window.destroy();
  FR_LOG_INFO("[APP] 退出");
  shutdown_logger();
  return 0;
}
