#pragma once
// 运行配置：settings.json（扁平分组 JSON，DMR_SOAP_SPEC §8）。
// 缺失 / 坏值一律回默认，绝不让配置文件把程序搞挂。
#include <string>
#include <vector>

namespace fr {

// R4（d146）：按屏记忆条目（settings.json: ui.window.monitors[]，≤4 条，
// 超出淘汰 last_used 最旧）。两块分辨率不同的屏各记各的摆位，来回切换互不覆盖。
struct MonitorMemory {
  std::string fp;              // 屏指纹（pos+videomode+workarea；名字不可靠，指纹当身份）
  int x = 0, y = 0, w = 0, h = 0;
  bool maximized = false;
  bool fullscreen = false;
  long long last_used = 0;     // 单调秒
};

// v0.6.4 d448：自动更新代理候选项（settings.json: update.proxies[]）。
// prefix / url_template 二选一；直连与所有 enabled 代理同轮赛跑，无优先位（d452）。
struct UpdateProxy {
  std::string name;
  std::string prefix;        // 拼在完整 GitHub URL 前，如 https://gh-proxy.com/
  std::string url_template;  // 含 {url} 占位，如 https://moeyy.cn/gh-proxy/?url={url}
  bool enabled = true;
};

struct UpdateProbe {
  int timeout_ms = 4000;   // 单端点完整响应体下载超时
  int concurrency = 4;     // 同时探测端点数（上限 8）
  int cache_sec = 600;     // 自动检查复用测速结果的时长；手动检查强制重测
};

// v0.6.4：自动更新配置（update 组）。检查节奏 = 启动后一次 + 每
// check_interval_hours 小时一次（d454）；网络/哈希/写盘全部在独立工作线程。
struct UpdateConfig {
  bool enabled = true;
  bool auto_check = true;
  int check_interval_hours = 4;
  int startup_delay_sec = 30;
  bool auto_download = true;
  std::string skipped_version;
  long long last_check_at = 0;
  long long next_retry_at = 0;
  int fail_count = 0;
  bool direct_enabled = true;
  std::string api_base;  // 空 = 官方 api.github.com；高级选项，自建镜像
  UpdateProbe probe;
  std::vector<UpdateProxy> proxies;
};

struct Config {
  // log
  std::string log_level = "info";
  bool log_trace_http_body = false;
  bool log_http_entry = false;  // d22：全量 HTTP 入口日志（pupnp fr_http_trace），默认关
  bool log_soap_inbox = false;  // d144：请求原文收件箱；d145 起默认关（取证完即关）
  // dlna
  int dlna_port = 49152;                       // TCP 监听端口（0=系统自动分配）
  bool dlna_auto_play_on_set_uri = true;       // R1：默认自动开播
  int dlna_progress_retention_sec = 60;        // R5：退出投屏进度保持期
  std::string friendly_name = "FlashRec 投屏接收";
  std::string skin = "ubuntu-orange";          // 默认皮肤：暗灰橙（JSON 驱动）
  bool clipboard_play = true;                  // d74：剪贴板链接探测 → 提示条（clipboard.play）
  bool ui_show_fps = false;                    // d44：UI 渲染帧率常驻（诊断；老配置键保留，决策点 7）
  bool ui_show_video_fps = false;              // d44：视频播放帧率常驻（老配置键保留，决策点 7）
  bool ui_show_info = false;                   // d45→d146：完整媒体信息徽章总开关（右键菜单唯一勾选项）
  bool ui_cast_auto_fullscreen = false;        // R2：投屏自动全屏（默认关 = 静默投屏，决策点 4）
  bool ui_always_on_top = false;               // v0.6.1 d342：窗口置顶（独立于画中画；右键/托盘勾选，落盘）
  std::string ui_language = "auto";            // v0.6.2 d362：UI 语言（auto|zh-CN|en-US；auto=跟随系统）
  std::string ui_window_prefer = "last";       // R4：目标屏优先序 last/cursor/primary
  std::vector<MonitorMemory> ui_window_monitors;  // R4：按屏记忆（解析自 ui.window.monitors[]）
  std::vector<std::string> protocol_info;      // 空 = 用默认 Sink 串（不硬编码在 dmr/）
  // live
  int live_reconnect_max = 3;                  // R6：断流重连次数上限
  // player（d163：音量/静音持久化 —— 上次调好的音量跨重启保留）
  int player_volume = 100;
  bool player_muted = false;
  double player_speed = 1.0;  // d169：倍速持久化（player.speed，夹到 0.25..4.0）
  // d425：画面填充模式（player.fit_mode，FIT_MODE_PLAN.md）——0 自动 / 1 铺满 /
  // 2 完整画面 / 3 拉伸。与协议、皮肤无关的持久偏好，不随会话重置；坏值回 0 自动。
  int player_fit_mode = 0;
  // d610：音频波纹类型（player.visualizer）——0 关 / 1 环形脉冲 / 2 频谱柱 / 3 呼吸圆 /
  // 4 点阵律动 / 5 网格涟漪 / 6 舞台光晕。默认 2 = 频谱柱（d612；d609：没有画面时默认要有反馈，
  // 默认值不是"关"；"未设置"与用户显式选"关"是两种状态）。
  int player_visualizer = 2;

  // v0.6.4 d448–d454：自动更新（update 组）
  UpdateConfig update;

  // —— airplay（v0.6.0 d267；AIRPLAY_EMBED_PLAN.md §9 共 12+1 键；FR_AIRPLAY=OFF 时读取无效）——
  bool airplay_enabled = true;        // airplay.enabled（编译开关关闭时无效）
  std::string airplay_friendly_name;  // airplay.friendly_name（空=回退 dlna.friendly_name）
  int airplay_rtsp_port = 0;          // airplay.rtsp_port（0=动态）
  int airplay_mirror_port = 0;        // airplay.mirror_port（0=动态）
  int airplay_udp_timing_port = 0;    // airplay.udp_timing_port（0=动态）
  int airplay_udp_control_port = 0;   // airplay.udp_control_port（0=动态）
  int airplay_udp_data_port = 0;      // airplay.udp_data_port（0=动态）
  bool airplay_h265 = false;          // airplay.h265（features bit42，4K 镜像）
  bool airplay_hls = false;           // airplay.hls（视频 URL 投送，M3 开）
  bool airplay_pin_auth = false;      // airplay.pin_auth（PIN 配对开关）
  std::string airplay_password;       // airplay.password（空 / 固定口令 / "pin"=随机 PIN）
  int airplay_feedback_timeout_sec = 15;  // airplay.feedback_timeout_sec（心跳看门狗）
  bool log_airplay_inbox = false;     // log.airplay_inbox（收件箱诊断，出厂关）

  static Config load(const std::string& path);
  // GetProtocolInfo 的 Sink 串（每行带 DLNA.ORG_OP=01;DLNA.ORG_CI=0）
  std::string sink_protocol_info() const;
  static const std::vector<std::string>& default_protocol_info();

  // —— R1（d146）：文本级修补 settings.json，不引 JSON 库 ——
  struct PatchKV {
    std::string group;    // 组路径，"log" / "ui" / "ui.window"（'.' 分段下钻，缺失逐层追加）
    std::string key;      // 组内键（缺失则追加到组尾）
    std::string raw_value;  // JSON 字面量：true / 123 / "text"（调用方负责引号与转义）
  };
  // 键值不变则不写盘。原子写（.tmp → 替换）；失败记 warn 返回 false，绝不影响运行。
  static bool patch(const std::string& path, const std::vector<PatchKV>& kvs);
  // R4：monitors[] 数组整体写回（调用方先按 fp 去重合并、限 4 条）
  static bool patch_monitors(const std::string& path,
                             const std::vector<MonitorMemory>& mons);
};

}  // namespace fr
