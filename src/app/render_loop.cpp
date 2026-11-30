#include "app/render_loop.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// ★包含顺序铁律：log.h（→ spdlog → os-inl.h → windows.h）必须先于 glfw3.h——
// glfw3.h 把 APIENTRY 定义为 __stdcall 且不撤销，后到的 minwindef.h 重定义成
// WINAPI 会产生 C4005 宏重定义警告；windows.h 先到则 glfw3.h 检测已定义直接跳过。
#include "app/log.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glad/gl.h>
#include <nanovg.h>

#include "app/event_bus.h"
#include "app/i18n.h"  // v0.6.2 d362：界面文案多语言
#include "platform/gl_lock.h"
#include "platform/gst_gl_context.h"
#include "platform/interaction.h"
#include "platform/seh_guard.h"
#include "platform/window_glfw.h"
#include "player/fit_math.h"
#include "player/player_controller.h"
#include "player/thumb_preview.h"
#include "ui/theme.h"
#include "ui/views/chrome.h"
#include "ui/views/empty_state.h"
#include "ui/views/player_view.h"
#include "ui/views/update_dialog.h"
#include "ui/widgets.h"
#include "app/time_util.h"

namespace fr {

namespace {

// —— GL 上下文租约（GStreamer 时代必需）——
// GstGL 在解码线程上要创建与自己共享的上下文，wglShareLists 要求共享源（我们的
// HGLRC）**不在任何线程 current**；而渲染线程如果长期占着上下文，就会稳定拿到
// ERROR_BUSY(0xaa) → glupload not-linked → 全黑。
// 规则：只在真正要画的那几毫秒持有，画完立刻让出（M1a §7 铁律 3）。
struct GlLease {
  GlLease() { platform::gl_acquire_current(); }
  ~GlLease() { platform::gl_release_current(); }
  GlLease(const GlLease&) = delete;
  GlLease& operator=(const GlLease&) = delete;
};

// —— d43 按需渲染：变化判定 ——
// d59 起渲染侧的"是否变化"判定整体并入 frame() 的**归因表**（矩形集即判定）：
// 快照/输入的逐字段比较按"影响哪块画面"拆进各归因条目，不再有整份布尔。
// memcmp 有 struct padding 陷阱（两份拷贝 padding 字节可能不同 → 恒判脏），
// 归因条目一律显式字段比较 —— 新增会改变画面的字段必须同步加归因条目。

}  // namespace

// d47：input_changed 从匿名命名空间提升为 fr 自由函数——主循环的按需发布
// 复用同一份字段表（见 render_loop.h 声明处的注释）。
bool input_changed(const ViewInput& a, const ViewInput& b) {
  return a.mx != b.mx || a.my != b.my || a.last_input != b.last_input ||
         a.down != b.down || a.down_middle != b.down_middle ||
         a.kb_progress != b.kb_progress || a.kb_progress_value != b.kb_progress_value ||
         a.kb_preview_until != b.kb_preview_until || a.fullscreen != b.fullscreen ||
         a.maximized != b.maximized || a.win_radius != b.win_radius ||
         a.osd_kind != b.osd_kind || a.osd_value != b.osd_value || a.osd_at != b.osd_at ||
         a.osd_dir != b.osd_dir ||
         a.clip_visible != b.clip_visible || a.clip_at != b.clip_at ||  // d74 提示条
         a.update.stage != b.update.stage || a.update.prompt != b.update.prompt ||
         a.update.asset != b.update.asset || a.update.can_retry != b.update.can_retry ||
         a.update.download_available != b.update.download_available ||
         a.update.cast_active != b.update.cast_active ||
         a.update.confirm_install != b.update.confirm_install ||
         a.update.progress != b.update.progress ||
         std::strcmp(a.update.current, b.update.current) != 0 ||
         std::strcmp(a.update.version, b.update.version) != 0 ||
         std::strcmp(a.update.size, b.update.size) != 0 ||
         std::strcmp(a.update.error, b.update.error) != 0 ||
         std::strcmp(a.update.notes_zh, b.update.notes_zh) != 0 ||  // v0.6.4 更新弹窗
         std::strcmp(a.update.notes_en, b.update.notes_en) != 0 ||  // d519 双语说明
         a.popup_l != b.popup_l || a.popup_t != b.popup_t ||            // d438 菜单可用区
         a.popup_r != b.popup_r || a.popup_b != b.popup_b;
}

namespace {

// d51：悬停语义脏判定 —— 鼠标坐标 → 悬停目标位掩码。
// 坐标变化不再直接当重绘理由（4K 下空白处移动 = 画面零变化却整窗 20fps 重绘），
// 升级为「悬停目标变化」：跨控件才出帧。凡是悬停会改变画面的目标各占一位：
//   bit0-2 顶栏三键（全屏不渲染顶栏 → 无热区）  bit3-5 播放/上一集/下一集
//   bit6 进度条  bit7 时间文字  bit8 静音键  bit9 音量条  bit10 画中画
//   bit11 全屏键  bit12 中央大播放键（暂停态）
// *follow 出参 = 「坐标每动一步都要出帧」的白名单：悬停/拖拽进度条时缩略图
// 浮层锚点逐帧跟坐标走。位掩码与绘制几何同源（bar_hit / center_play_hit），
// 禁止两处各算。vg 的文本测量是纯 fontstash 操作（无 GL），跳帧路径调用安全。
// （d59：位 → 矩形的映射在归因表 add_hover_rects，几何取 UiRegions。）
uint32_t hover_key_of(NVGcontext* vg, const Theme& t, float w, float h,
                      const PlaybackSnapshot& snap, const ViewInput& in, bool media,
                      bool pip, bool fullscreen, bool has_picture, bool kb_preview_now,
                      bool* follow) {
  *follow = false;
  if (pip) return 0;  // 画中画小窗没有 chrome，悬停无任何视觉差异
  const auto& L = t.layout;
  uint32_t key = 0;
  if (!fullscreen) {
    for (int i = 0; i < 3; i++) {
      const float bx = w - (float)(3 - i) * L.winBtnW;
      if (in.mx >= bx && in.mx < bx + L.winBtnW && in.my >= 0.f && in.my < L.topBarH)
        key |= 1u << i;
    }
    // d182：顶栏皮肤按钮悬停（bit 17）
    const SkinBtnGeom sb = skin_button_geom(t, w);
    if (in.mx >= sb.x && in.mx < sb.x + sb.w && in.my >= 0.f && in.my < sb.h) key |= 1u << 17;
    // v0.6.4 d464：顶栏更新按钮（bit 18；就绪才出现，展开态整条 pill 可悬停）
    if (in.update.stage == UpdateStage::Ready) {
      const UpdateBtnGeom ub = update_button_geom(vg, t, w);
      const bool expanded = in.btns.hover[kBtnUpdateTop] > 0.01f;
      const float ux = expanded ? ub.x : ub.right - ub.base_w;
      const float uw = expanded ? ub.w : ub.base_w;
      if (in.mx >= ux && in.mx < ux + uw && in.my >= 0.f && in.my < ub.h) key |= 1u << 18;
    }
    // v0.6.4 d471：顶栏帮助按钮（bit 19；位置随更新按钮可见性/悬停联动）
    {
      const bool upd_vis = in.update.stage == UpdateStage::Ready;
      const UpdateBtnGeom hb =
          help_button_geom(vg, t, w, upd_vis, in.btns.hover[kBtnUpdateTop]);
      const bool hexp = in.btns.hover[kBtnHelpTop] > 0.01f;
      const float hx = hexp ? hb.x : hb.right - hb.base_w;
      const float hw = hexp ? hb.w : hb.base_w;
      if (in.mx >= hx && in.mx < hx + hw && in.my >= 0.f && in.my < hb.h) key |= 1u << 19;
    }
  }
  const BarHit bh = bar_hit(vg, t, w, h, snap, in, media);
  if (bh.play) key |= 1u << 3;
  if (bh.prev) key |= 1u << 4;
  if (bh.next) key |= 1u << 5;
  if (bh.track) key |= 1u << 6;
  if (bh.time) key |= 1u << 7;
  if (bh.mute) key |= 1u << 8;
  if (bh.vol) key |= 1u << 9;
  if (bh.speed) key |= 1u << 16;  // d169：倍速键悬停
  if (bh.pip) key |= 1u << 10;
  if (bh.fs) key |= 1u << 11;
  if (bh.stop) key |= 1u << 15;  // d158：停止键（与 prev/next 位 4/5 互斥，位 13/14 已被提示条占用）
  if (snap.state == TransportState::PausedPlayback &&
      center_play_hit(t, w, h, in.mx, in.my))
    key |= 1u << 12;
  // d74：剪贴板提示条按钮悬停（几何与 regions 同源 prompt_layout_of；
  // 悬停/按压动画需要逐帧出帧 → 必须进悬停位掩码）
  if (!pip && in.clip_url[0]) {
    const PromptLayout pl =
        prompt_layout_of(vg, t, w, h, fullscreen, in.now, in.clip_at, in.clip_url,
                         in.clip_visible);
    if (pl.visible) {
      const float mx = in.mx, my = in.my;
      if (mx >= pl.btn_play_x && mx < pl.btn_play_x + pl.btn_w && my >= pl.btn_y &&
          my < pl.btn_y + pl.btn_h)
        key |= 1u << 13;
      if (mx >= pl.btn_ignore_x && mx < pl.btn_ignore_x + pl.btn_w && my >= pl.btn_y &&
          my < pl.btn_y + pl.btn_h)
        key |= 1u << 14;
    }
  }
  if (has_picture && snap.duration > 0 &&
      (bh.track || in.drag_progress || kb_preview_now))
    *follow = true;
  return key;
}

// d74：提示条动作按钮（横幅内小圆角钮；悬停/按压用 ButtonFx 缓动值着色）。
// alpha 缓动只能「乘」不能「覆盖」：忽略钮底色 badgeBg 是 9% 白的徽章水洗色，
// 首版用 0.55 地板强抬 alpha → 实心灰药丸 + 灰字直接不可读（用户截图定罪）。
void draw_prompt_btn(NVGcontext* vg, const Theme& t, float x, float y, float w, float h,
                     const char* label, const BtnState& s, bool primary) {
  NVGcolor bg = primary ? t.played : t.badgeBg;
  bg.a = std::min(1.f, bg.a * (1.f + 1.2f * s.hover));
  if (s.press > 0.01f) {
    bg.a *= 1.f - 0.3f * s.press;
  }
  rounded_rect(vg, x, y, w, h, t.layout.promptBtnRadius, bg);
  const NVGcolor tc = primary ? t.topBarBg : t.badgeText;
  text(vg, t, x + w * 0.5f, y + h * 0.5f, t.layout.promptFont, tc, label,
       NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
}

}  // namespace

RenderLoop::RenderLoop(WindowGLFW& window, EventBus& bus, PlayerController& player,
                       ViewStateChannel& channel, const Theme& theme)
    : window_(window),
      bus_(bus),
      player_(player),
      channel_(channel),
      theme_(theme),
      dbg_damage_(getenv("FR_DBG_DAMAGE") ? atoi(getenv("FR_DBG_DAMAGE")) : 0),
      dbg_video_map_(getenv("FR_DBG_VIDEO_MAP") != nullptr) {}

// d182：运行时换肤交接（主线程调）。渲染线程帧首应用，切换后整窗重绘。
void RenderLoop::set_theme(const Theme& t) {
  {
    std::lock_guard<std::mutex> lk(theme_mu_);
    theme_pending_ = t;
    theme_pending_valid_ = true;
  }
  force_dirty_.store(true, std::memory_order_release);
  wake();
}

void RenderLoop::set_skin_list(std::vector<std::string> ids, std::vector<std::string> names,
                               int current) {
  {
    std::lock_guard<std::mutex> lk(theme_mu_);
    skin_ids_pending_ = std::move(ids);
    skin_names_pending_ = std::move(names);
    skin_cur_pending_ = current;
    skin_pending_valid_ = true;
  }
  force_dirty_.store(true, std::memory_order_release);
  wake();
}

RenderLoop::~RenderLoop() { stop(); }

bool RenderLoop::init_gl_resources() {
  // GL 上下文已在本线程 current（run() 开头 make_current 过）
  if (!gladLoadGL((GLADloadfunc)glfwGetProcAddress)) {
    FR_LOG_ERROR("[UI] glad 初始化失败（渲染线程）");
    return false;
  }
  if (!nvg_.init()) {
    FR_LOG_ERROR("[UI] nanovg 初始化失败（渲染线程）");
    return false;
  }
  // GStreamer：把产品自绘 UI 的 WGL 上下文包给 GstGL（共享纹理），
  // 必须在渲染线程 current 的上下文里做 —— GstGL 需要真实的 GL 上下文句柄。
  if (player_.attach_gl()) {
      FR_LOG_INFO("[UI] GStreamer GL 上下文挂接就绪（渲染线程）");
  } else {
    FR_LOG_WARN("[UI] GStreamer GL 上下文挂接失败（继续运行，投屏不出画面）");
  }
  return true;
}

bool RenderLoop::start() {
  if (thread_.joinable()) return false;
  thread_ = std::thread([this] { run(); });
  return true;
}

// d94：唤醒 = 条件变量通知（不做任何窗口系统调用）。
// 旧实现是 glfwPostEmptyEvent，它在 Wayland 下等于 wl_display_sync + flush ——
// 又一次从渲染线程触碰主线程正在使用的 wl_display（见 header 的 wait_wake 注释）。
void RenderLoop::wake() {
  {
    std::lock_guard<std::mutex> lk(wake_m_);
    ++wake_seq_;
  }
  wake_cv_.notify_all();
}

// d94：渲染线程的等待 —— 等唤醒或超时，全程不碰 GLFW/Wayland。
void RenderLoop::wait_wake(double seconds) {
  std::unique_lock<std::mutex> lk(wake_m_);
  const uint64_t seen = wake_seq_;
  wake_cv_.wait_for(lk, std::chrono::duration<double>(seconds), [this, seen] {
    return quit_.load(std::memory_order_acquire) || wake_seq_ != seen;
  });
}

// v0.4.0 d56：on_refresh 绑定（main.cpp）。系统要求重绘 = 表面可能已失效，
// 必须整窗补画：force_dirty_ 在归因表里对应 damage.add_all（整窗），见 frame()。
void RenderLoop::request_full_repaint() {
  force_dirty_.store(true, std::memory_order_release);
  wake();
}

bool RenderLoop::stop(unsigned timeout_ms) {
  if (!thread_.joinable()) return true;
  quit_.store(true, std::memory_order_release);
  wake();  // 立即唤醒，避免等超时（d94：条件变量通知，原为 post_empty_event）
  // ★d523：限时 join —— 渲染线程可能僵死在 Wayland/EGL 交换里（合成器停发帧
  // 回调 → eglSwapBuffers 永不返回；无限 join = 僵尸进程占单实例锁）。
  const auto t0 = std::chrono::steady_clock::now();
  while (!quit_done_.load(std::memory_order_acquire)) {
    if (std::chrono::steady_clock::now() - t0 >
        std::chrono::milliseconds(timeout_ms)) {
      FR_LOG_ERROR("[UI] 渲染线程 {}ms 未退出（疑卡在 EGL/Wayland 交换），放弃 join",
                   timeout_ms);
      thread_.detach();
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  thread_.join();
  return true;
}

void RenderLoop::run() {
  // —— 接管 GL 上下文（GLFW 要求：已在主线程 make null，此处 make current）——
  window_.make_current();
  if (!init_gl_resources()) {
    quit_.store(true, std::memory_order_release);
    quit_done_.store(true, std::memory_order_release);
    return;
  }
  prev_now_ = mono_now();
  // 初始化完成即让出上下文：留在 current 会挡住 GstGL 的 wglShareLists。
  platform::gl_release_current();

  while (!quit_.load(std::memory_order_acquire)) {
    // 空闲等唤醒。d47 改自适应：一切改动点（输入回调 / DMR 驱动的发布 / 意图
    // 执行 / ESC 关菜单请求）都会 wake() 即时唤醒，超时只是兜底 ——
    // 出帧后 8ms（动画/播放逐帧推进），跳帧后 60ms（缩略图就绪这类无事件变化
    // 的感知粒度）。此前固定 8ms + 主循环每 8ms post 一次 = 双线程 125Hz 空转
    //（静默 CPU ~7% 的主因）。
    // d94：等待改走自有条件变量 —— 原 glfwWaitEventsTimeout 会让渲染线程驱动
    // Wayland 默认事件队列，与主线程的 wl_display_roundtrip 互抢回包而至死锁
    //（header 的 wait_wake 注释有真机栈证据）。
    wait_wake(next_wait_);
    if (quit_.load(std::memory_order_acquire)) break;
    // d547：直播建链窗口 —— 推流线程唤醒 GstGL 时若本线程正持有上下文，
    // wglShareLists 必返回 ERROR_BUSY(0xaa)，整条 GL 管线 not-linked（0 帧）。
    // 闸门期间停绘并保持「上下文不 current」，让 GstGL 完成共享。
    // d556：闸门必须有上限。真机 AirPlay 镜像「帧在进但不出画」时闸门一直不清，
    // 渲染线程无限停绘 → 窗口停在最后一次 alpha=0 的透明帧上（整窗透桌面）。
    // 2s 内 GstGL 还没出帧就强制恢复绘制：宁可先画背景/标题，也不留透明洞。
    if (platform::gl_yield_active()) {
      if (yield_since_ <= 0.0) yield_since_ = mono_now();
      if (mono_now() - yield_since_ > 2.0) {
        platform::gl_yield_for_gst(false);
        yield_since_ = 0.0;
        FR_LOG_WARN("[UI] 让出闸门超时 2s（GstGL 未出帧）→ 强制恢复绘制");
      }
      platform::gl_release_current();
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      continue;
    }
    yield_since_ = 0.0;
    frame(mono_now());
  }

  // —— 收尾：GL 资源必须在本线程销毁 ——
  platform::gl_acquire_current();
  for (PicSlot& s : pic_slots_) {
    if (s.img != 0) nvg_.delete_image(s.img);
    s = PicSlot{};
  }
  pic_img_ = 0;
  if (thumb_img_ != 0) {
    nvg_.delete_image(thumb_img_);
    thumb_img_ = 0;
  }
  nvg_.shutdown();
  window_.release_context();
  quit_done_.store(true, std::memory_order_release);  // ★d523：stop() 限时 join 的完成信号
}

namespace {
// —— v0.4.0 d62 → d146 R5：徽章内容量化与列包络（归因条目与绘制段共用，禁单改一处）——
// 量化粒度与绘制段 snprintf 格式严格对应（文本从量化值派生，杜绝"文字在闪但
// 量化没动"的漏判）。UI 帧率 ≥10 取整（×10+1 标记整数档，避免与一位小数档
// 撞值）、<10 一位小数；视频帧率一位小数；三合一徽章各字段定点/指纹见 BadgeQ。
int media_str_q(const std::string& s) {  // FNV-1a 32bit（空串 = -1 无数据）
  if (s.empty()) return -1;
  uint32_t h = 2166136261u;
  for (const char c : s) {
    h ^= (uint8_t)c;
    h *= 16777619u;
  }
  return (int)(h & 0x7fffffff);
}
BadgeQ badge_quant(bool show_fps, double fps_ema, bool show_vfps, double vfps,
                   bool show_info, const BadgeMedia& m) {
  BadgeQ q;
  if (show_info) {
    q.tio = true;
    q.lines = 1;  // 行1（fps）恒在
    if (vfps > 0) q.vfps_q = (int)std::llround(vfps * 10.0);
    if (m.w > 0) {
      q.lines++;
      q.wh = (m.w << 16) | (m.h & 0xFFFF);
      q.vcodec_q = media_str_q(m.vcodec);
      q.vbr_q = m.vbr > 0 ? (int)std::llround((double)m.vbr / 1e5) : -1;
      q.hw_q = m.hwname.empty() ? 0
                                : (m.hwname == "no"
                                       ? 1
                                       : 2 + (media_str_q(m.hwname) & 0x3fffffff));
    }
    const bool audio =
        !m.acodec.empty() || m.asr > 0 || m.ach > 0 || m.abr > 0;
    if (m.w > 0 && audio) {
      q.lines++;
      q.acodec_q = media_str_q(m.acodec);
      q.asr_q = m.asr > 0 ? (int)std::llround((double)m.asr / 100.0) : -1;
      q.ach_q = m.ach > 0 ? m.ach : -1;
      q.abr_q = m.abr > 0 ? (int)std::llround((double)m.abr / 1000.0) : -1;
    }
  } else {
    if (show_vfps) {
      q.lines++;
      q.vfps_q = vfps > 0 ? (int)std::llround(vfps * 10.0) : -1;
    }
    if (show_fps) {
      q.lines++;
      q.fps_q = fps_ema >= 10.0 ? (int)std::llround(fps_ema) * 10 + 1
                                : (int)std::llround(fps_ema * 10.0);
    }
  }
  return q;
}
// 徽章列包络矩形（起点公式与绘制段同式；行数/形态由 badge_quant 给出——同源禁两算）。
// w = 窗宽。d149 起两种模式同为「每行一条」纵向堆叠：高 = n*(font+2*padY+6) - 6。
DmgRect badge_column_rect(bool fullscreen, float top_bar_h, int win_w, int lines,
                          float badge_font, float badge_pady) {
  if (lines <= 0) return DmgRect{0, 0, 0, 0};
  const float by0 = fullscreen ? 12.f : top_bar_h + 10.f;
  const float bhh = lines * (badge_font + badge_pady * 2 + 6) - 6;
  return DmgRect{0, (int)by0, win_w, (int)bhh + 12};
}
}  // namespace

// d569：媒体信息徽章 r2/r3 文本重建（原在绘制段每帧构造，≈10 次分配/帧）。
// 触发：2Hz 媒体轮询后 / 徽章刚打开 / i18n 语言切换（绘制段兜底）。
void RenderLoop::rebuild_info_rows() {
  const BadgeMedia& m = media_;
  info_rows_cached_ = 0;
  info_r2_[0] = '\0';
  info_r3_[0] = '\0';
  info_lang_cached_ = static_cast<int>(i18n::lang());
  if (m.w <= 0) return;  // 与原逻辑一致：无分辨率不画媒体行

  auto f1 = [](double x) {
    char t[32];
    snprintf(t, sizeof(t), "%.1f", x);
    return std::string(t);
  };
  std::string s =
      tr(i18n::StrId::InfoResolution) + std::to_string(m.w) + "×" + std::to_string(m.h);
  s += tr(i18n::StrId::InfoVideoCodec);
  s += m.vcodec.empty() ? "-" : m.vcodec;
  if (m.vbr > 0)
    s += tr(i18n::StrId::InfoBitrate) + f1((double)m.vbr / 1e6) + "Mbps";
  else
    s += tr(i18n::StrId::InfoBitrateNone);
  if (!m.hwname.empty()) {
    if (m.hwname == "no")
      s += tr(i18n::StrId::InfoSwDecode);
    else
      s += tr(i18n::StrId::InfoHwDecode) + m.hwname;
  }
  snprintf(info_r2_, sizeof(info_r2_), "%s", s.c_str());
  info_rows_cached_ = 2;

  if (!m.acodec.empty() || m.asr > 0 || m.ach > 0 || m.abr > 0) {
    std::string a = tr(i18n::StrId::InfoAudio);
    a += m.acodec.empty() ? "-" : m.acodec;
    a += tr(i18n::StrId::InfoSampleRate);
    if (m.asr > 0) {
      char t[32];
      snprintf(t, sizeof(t), "%gkHz", m.asr / 1000.0);
      a += t;
    } else {
      a += "-";
    }
    a += tr(i18n::StrId::InfoChannels);
    a += m.ach > 0 ? std::to_string(m.ach) : std::string("-");
    a += tr(i18n::StrId::InfoBitrate);
    if (m.abr > 0) {  // 文本从量化值派生（kbps 整数；原始码率会抖）
      char t[32];
      snprintf(t, sizeof(t), "%lldkbps", std::llround((double)m.abr / 1000.0));
      a += t;
    } else {
      a += "-";
    }
    snprintf(info_r3_, sizeof(info_r3_), "%s", a.c_str());
    info_rows_cached_ = 3;
  }
}

void RenderLoop::frame(double now) {
  // 每帧租用 GL 上下文：GstGL 需要它「大部分时间不在 current」才能共享上下文。
  GlLease gl_lease;
  // GL 临界区：macOS 需要与 Cocoa 主线程的 drawable 访问互斥（Win/Linux 空实现）
  FR_GL_GUARD();

  // d210：绘制坐标 = **逻辑尺寸**（DIP，glfwGetWindowSize）；FBO/GL 视口/scissor 用
  // **物理 framebuffer**；nanovg 按 pixel_ratio 把逻辑坐标放大到设备像素 —— 高 DPI
  // （4K@150/200%）下标题栏/字号/圆角随之等比放大，与 Chrome 同构。
  const int w = window_.logical_width();
  const int h = window_.logical_height();
  const int fb_w = window_.width();
  const int fb_h = window_.height();
  const float px_ratio = window_.pixel_ratio();
  if (w <= 0 || h <= 0 || fb_w <= 0 || fb_h <= 0) return;

  // d182：帧首应用主线程交接的皮肤/列表（渲染线程独占 theme_，无锁竞争）
  {
    std::lock_guard<std::mutex> lk(theme_mu_);
    if (theme_pending_valid_) {
      theme_ = theme_pending_;
      theme_pending_valid_ = false;
    }
    if (skin_pending_valid_) {
      skin_ids_ = std::move(skin_ids_pending_);
      skin_names_ = std::move(skin_names_pending_);
      skin_cur_ = skin_cur_pending_;
      skin_pending_valid_ = false;
    }
  }

  // d63：prev_now_ 的推进移到**出帧路径**（闸门放行后）——跳帧（限帧/静默）
  // 不吞时间：跳过的间隔累进到下一出帧帧的 dt，approach 类动画（按钮缓动等）
  // 的时长不被限帧拉长、不变形。
  double dt = now - prev_now_;
  if (dt < 0 || dt > 0.1) dt = 0.1;

  // d440：先取复位请求再读快照。主线程顺序 = request_input_reset → 复位 in → publish；
  // 若本帧在 publish 之前就看到请求（快照仍是旧值），下面的复位块会把 down_prev_
  // 对齐旧值并清空指针状态 —— 下一帧看到抬起时状态机已是 Idle，不会合成点击。
  const bool input_reset = input_reset_.exchange(false, std::memory_order_acq_rel);
  ViewInput in = channel_.input_snapshot();
  // 渲染线程独占槽里的跨帧状态必须逐帧续接（快照里的同名字段恒为默认值）：
  //   - btns：ButtonFx 时钟状态，漏了 → press_id 每帧归零、clicked 边沿判不出，
  //     控制栏所有按钮点了没反应（d19 修）。
  //   - drag_progress / drag_volume / drag_value：滑条拖拽，漏了 → 拖拽状态每帧清零，
  //     光标一离开细条命中区拖动即中断、单击进度条不落位（d24 修）。
  {
    const ViewInput& rs = channel_.render_state();
    in.btns = rs.btns;
    in.drag_progress = rs.drag_progress;
    in.drag_volume = rs.drag_volume;
    in.drag_value = rs.drag_value;
  }
  in.now = now;
  in.dt = (float)dt;
  in.click_consumed = false;
  in.fullscreen = window_.fullscreen();
  in.maximized = window_.maximized();
  // d439：最大化态进画中画时 OS 的 maximized 标记仍为真（见 main Pip 意图），
  // 但小窗是自管矩形、有工具窗圆角 —— 圆角只看「全屏」或「非画中画的最大化」。
  in.win_radius =
      (in.fullscreen || (in.maximized && !pip_mode_)) ? 0.f : theme_.shape.windowRadius;

  // d440：跨线程镜像 / 帧首命令。帮助开关由渲染线程独占持有，主线程只登记意图；
  // set_help 的互斥收起也在这里落地（原实现主线程直写渲染线程状态）。
  {
    const int hp = help_pending_.exchange(-1, std::memory_order_acq_rel);
    if (hp >= 0) {
      help_open_ = hp != 0;
      if (help_open_) {
        ctx_open_ = false;
        close_ctx_sub();
        speed_open_ = false;
        skin_open_ = false;
      }
      force_dirty_.store(true, std::memory_order_release);
    }
  }

  // d440：焦点丢失复位 —— 原地清状态，绝不合成「弹起」：down_prev_ 对齐当前
  // 快照（主线程已把按键复位并发布），菜单按压锁与双击链一并失效。
  if (input_reset) {
    ptr_state_ = PtrState::Idle;
    ptr_region_ = PtrRegion::None;
    down_prev_ = in.down;
    in_dbl_ = false;
    up1_at_ = 0;
    pend_single_ = false;
    mid_prev_ = in.down_middle;
    right_prev_ = in.down_right;
    ctx_press_ = -1;
    ctx_lprev_ = in.down;
    speed_press_ = -1;
    speed_lprev_ = in.down;
    skin_press_ = -1;
    skin_lprev_ = in.down;
    ctx_sub_press_ = -1;
    ctx_sub_lprev_ = in.down;
    help_lprev_ = in.down;
    // 按钮/滑条的跨帧状态在渲染线程槽里：不清会合成一次按钮 click，或在下一帧
    // 以「!down = 松手」把拖拽值提交成 seek / 音量（chrome 的提交条件）。
    in.btns.press_id = -1;
    in.btns.was_down = false;
    in.drag_progress = false;
    in.drag_volume = false;
    in.drag_value = 0.f;
    // 复位请求可能早于新快照可见（快照里右键仍按下）：随后那次抬起只用于清抑制
    // 标记，不得弹出菜单。
    if (in.down_right) ctx_right_suppress_ = true;
    force_dirty_.store(true, std::memory_order_release);
  }

  // —— d45：右键菜单状态机（必须跑在跳帧判定**之前**：按下/弹起边沿一帧都不能漏，
  //     否则"按下记位、弹起开菜单"的配对会错乱。状态切换时置 force_dirty 保证
  //     开/关的那一帧一定被画出来）——
  // 进画中画 / 更新弹窗弹出：右键菜单 / 倍速弹层 / 皮肤弹层 / 帮助面板连带关闭
  //（模态弹窗要求独占输入与浮层栈顶，面板留在下面既画不到也点不到）
  if ((pip_mode_ || in.update.prompt) &&
      (ctx_open_ || speed_open_ || skin_open_ || help_open_)) {
    ctx_open_ = false;
    close_ctx_sub();  // v0.6.1 d347：子菜单连带
    speed_open_ = false;
    skin_open_ = false;
    help_open_ = false;
  }
  if (menu_dismiss_.exchange(false, std::memory_order_acq_rel)) {  // 主线程 ESC 请求
    if (skin_open_) {                                              // d182：先收皮肤弹层
      skin_open_ = false;
      force_dirty_.store(true, std::memory_order_release);
    } else if (speed_open_) {                                      // d169：再收倍速弹层
      speed_open_ = false;
      force_dirty_.store(true, std::memory_order_release);
    } else if (ctx_sub_open_) {                    // d347：子菜单开着先收子菜单
      close_ctx_sub();
    } else if (ctx_open_) {
      ctx_open_ = false;
      force_dirty_.store(true, std::memory_order_release);
    } else {
      channel_.post_intent({UiIntent::Kind::Close});  // 菜单没开 = 保持 ESC 原关窗行为
    }
  }
  if (!pip_mode_ && !in.update.prompt) {
    if (in.down_right && !right_prev_) {              // 右键按下边沿
      if (ctx_open_) {                                // 菜单开着再按右键 = 关闭
        ctx_open_ = false;
        close_ctx_sub();  // v0.6.1 d347：子菜单连带
        ctx_right_suppress_ = true;                   // 本次弹起不得重开
        force_dirty_.store(true, std::memory_order_release);
      }
      right_x_ = in.mx;
      right_y_ = in.my;
    } else if (!in.down_right && right_prev_) {       // 右键弹起边沿
      if (!ctx_right_suppress_ && !ctx_open_ && !help_open_) {
        const float dx = in.mx - right_x_, dy = in.my - right_y_;
        if (dx * dx + dy * dy <= 36.f) {              // 原地弹起（6px 防抖，d25 同口径）
          ctx_open_ = true;
          close_ctx_sub();                             // d347：重开菜单子菜单不残留
          speed_open_ = false;                         // d169：右键菜单与倍速弹层互斥
          ctx_anchor_x_ = right_x_;
          ctx_anchor_y_ = right_y_;
          ctx_press_ = -1;
          force_dirty_.store(true, std::memory_order_release);
        }
      }
      ctx_right_suppress_ = false;
    }
    right_prev_ = in.down_right;
  } else if (in.update.prompt) {
    // v0.6.4 模态弹窗：右键不产生菜单边沿，关闭后也不补发
    right_prev_ = in.down_right;
  }

  // d50：快照按版本号读取 —— 版本没变时复用上次内容，跳过 mutex + 3 个字符串
  // 的整份拷贝（事件洪流期每个 wake 都全量拷一遍是 CPU 空转的另一来源）。
  // EventBus 快照唯一写点 publish_player 每次必推版本号，版本不变 = 内容必同。
  PlaybackSnapshot snap_new;
  {
    const uint64_t sver = bus_.snapshot_version();
    if (sver != snap_ver_seen_) {
      snap_new = bus_.snapshot();
      snap_cache_ = snap_new;
      snap_ver_seen_ = sver;
    }
  }
  // d562：版本未变时直接引用缓存 —— 此前每帧 `snap = snap_cache_` 是整份拷贝
  //（PlaybackSnapshot 含 6 个 std::string），播放中 25fps 就是每秒 150 次字符串分配。
  const PlaybackSnapshot& snap = snap_cache_;
  // ★d432：解码档位真值同步（active = 最近一次实际下发；pending = AirPlay 会话
  //   挂起档）。必须在菜单构造之前读取，菜单打开当帧即能显示「下次生效」。
  hwdec_mode_ = player_.active_hwdec_mode();
  pending_hwdec_ = player_.pending_hwdec_mode();
  if (media_.hwname == "no") hwdec_mode_ = 0;  // 硬解不可用回落软解的真值

  const bool has_picture = snap.picture_ready && !snap.uri.empty();

  // —— d53：视频帧旗标 peek（每 wake 恰好一次，skip/限流路径也不丢）——
  // 播放中出帧率尊重视频帧率：appsink 来新帧才出帧（视频 25fps = 25 次出帧），
  // UI 动画帧（OSD/淡出/悬停）独立按 20fps 插入。取代 d48 的「播放不限 60fps」
  // ——用户实测 720p25 投屏恒 60fps 出帧 GPU 16%+，其中大半是白跑的呈现+合成。
  if (has_picture) {
    // GStreamer 后端自己产帧；这里只取"有没有新帧"作为重绘理由。
    // 出帧节奏由 appsink(max-buffers=2, drop=true) 控制，不再有旧内核的 update 旗标。
    frame_pending_ = player_.frame_pending();  // 仅探测（样本留给下面的 take_frame）
    // d124 时代的 GPU 兜底已退场：GstGL 取不到纹理时走系统内存 RGBA 分支（后端内部），
    // 对渲染线程而言仍是一张普通纹理，不再有"软件渲染"的第二条合成链。
    in.sw_video = false;
  }
  // d310：标题栏硬/软解徽章数据源 —— media_ 是 2Hz 轮询缓存（与三合一徽章同源，
  // 空串=取不到不画不猜；"no"=软解；其余=硬解后端名）。同 sw_video：渲染线程
  // 本地真值，不入 input_changed 同步（ViewInput 整块 memcpy 跨线程）。
  snprintf(in.hwdec, sizeof(in.hwdec), "%s", media_.hwname.c_str());

  // —— 缩略图预览：取最新结果，seq 变化时经 nvgCreateImageMem 上传（渲染线程独占 GL）——
  bool thumb_new = false;  // d43：新预览帧到达 = 一次重绘理由
  int thumb_img = 0;
  if (thumb_ != nullptr && thumb_->ready()) {
    // d52：seq 廉价前查（原子读）——结果没变就不做 mutex + jpg 全量深拷贝。
    // 前查与 latest() 之间 worker 若又发了更新的代数（tf.seq > tseq），本帧跳过、
    // 下一 wake 用新代数再取 —— seq 单调递增，不会丢帧。
    if (const uint64_t tseq = thumb_->latest_seq(); tseq != 0 && tseq != thumb_seq_) {
      const ThumbFrame tf = thumb_->latest();
      if (tf.seq == tseq && !tf.bytes.empty()) {
        int img = nvg_.create_image_mem(
            const_cast<unsigned char*>(tf.bytes.data()), (int)tf.bytes.size());
        if (img > 0) {
          if (thumb_img_ != 0) nvg_.delete_image(thumb_img_);
          thumb_img_ = img;
          thumb_seq_ = tf.seq;
          thumb_new = true;
        }
      }
    }
    if (!pip_mode_) thumb_img = thumb_img_;
  }

  // —— d43 按需渲染（脏帧）：静默期完全不出帧 ——
  // 背景：主线程每 8ms publish+wake 一次；此前渲染线程醒来就整条 GL 链全跑
  // （视频重渲 + nanovg 全场景 + swap + DWM 合成），静默待机恒 ~120fps ——
  // 用户任务管理器实锤核显白吃 15%+ GPU。现在画面与上一帧完全一致就跳过：
  // 不 begin_frame、不 swap，已呈现画面由合成器保持。
  // "活动"判定三路：① 内容变化（输入/快照/窗口尺寸/新缩略图/强制置位）；
  // ② 计划中的动画窗口（都有可计算的静止边界，不能漏 —— 漏一个 = UI 冻结）；
  // ③ 2s 兜底心跳（表面被系统丢弃等异常的自愈重绘）。
  const auto& Lay = theme_.layout;
  // FR_DBG_DAMAGE 级别（1=脏矩形描边+坐标日志，3=额外限频原因日志）
  // d562：构造期读一次（环境变量不支持热改），不再每帧 getenv ×2
  const int dbg_lvl_ = dbg_damage_;
  const bool forced = force_dirty_.exchange(false, std::memory_order_acq_rel);
  // d46：视频播放中必须恒出帧——快照 position 只 1s 节流（GENA 位置类），不补这条
  // 投屏画面会变 1fps 幻灯片（诊断旁路掩盖了它：d44 时代徽章开着恒 60fps 从未触发）。
  // 暂停/待机/无画面仍走跳帧。d53 起播放中的出帧驱动由 playing_video 旗标条款
  // 升级为 frame_pending_（见上）——不只是"恒出帧"，而是"视频帧率出帧"。
  const bool playing_video = has_picture && snap.state == TransportState::Playing;
  // d51：悬停语义脏判定的前置量。d59 起出帧判定整体并入下方归因表（矩形集即判定）：
  // 旧的 scheduled/hover_dirty/input_dirty 布尔被逐条矩形归因取代 —— 布尔说"变了"
  // 而矩形算得出"变在哪里"，后者才是区域重绘要的答案。
  const bool kb_preview_now = in.kb_progress || in.now < in.kb_preview_until;
  bool hover_follow = false;
  // v0.6.4：更新弹窗是模态层 —— 底层 UI 悬停归零（弹窗按钮用独立 kBtnUpdate* 槽），
  // 否则指针划过底层按钮会在遮罩下产生无效重绘与悬停缓存状态。
  const uint32_t hover_key =
      in.update.prompt
          ? 0u
          : hover_key_of(nvg_.ctx(), theme_, (float)w, (float)h, snap, in, snap.has_session,
                         pip_mode_, in.fullscreen, has_picture, kb_preview_now, &hover_follow);

  // —— v0.4.0 d68：统一指针三态机 + 四事件三段式单/双击（UI_INTERACTION_PLAN §2/§3）——
  // 位置铁律：必须跑在跳帧闸门**之前** —— 按下/弹起/移动一帧都不能漏，否则拖动
  // 防抖与双击窗口的判定错乱（同 d45 右键菜单状态机的前置理由；跳帧路径提前
  // return，不含绘制段）。区域判定用 hover_key 位掩码 + 顶栏纯几何，不依赖
  // bar_hit（其结果只在绘制段可算，且顶栏几何禁两处各算）。
  // 阈值口径：UI 坐标 = 逻辑(DIP)（d210）。系统阈值按主线程 DPI 缩放折算会引入
  // 渲染线程读 GLFW 的线程问题；实测 scale=1 的系统像素阈值在本机（150%）双击/拖动
  // 判定正常，故保持 1（后续若要精调，改为主线程算好传入，勿在渲染线程调 GLFW）。
  {
    const InteractionThresholds thr = interaction_thresholds(1.f);
    if (pip_mode_ || ctx_open_ || ctx_sub_open_ || speed_open_ || skin_open_ ||
        pan_drag_ || help_open_ || in.update.prompt) {
      // 画中画/右键菜单/子菜单/倍速弹层/皮肤弹层/画面平移拖拽/帮助面板/更新弹窗
      // 接管期间：打断进行中的按压（见 d25/d45/d169/d182/d347/d350/d460）
      if (ptr_state_ != PtrState::Idle) {
        ptr_state_ = PtrState::Idle;
        in_dbl_ = false;
      }
      pend_single_ = false;  // 接管态不补发挂起单击（语义已移交 d25/d45）
      up1_at_ = 0;
    } else {
      // d78：播放/全屏态的舞台单击挂起到期检查（先于边沿处理：挂起窗一到
      // 即消费挂起并武装清零，边界帧不会再被判成 DOWN2）。
      if (pend_single_ && up1_at_ > 0 && now - up1_at_ >= thr.stage_dbl_pending_sec) {
        pend_single_ = false;
        up1_at_ = 0;  // 消费即清：同刻落下的第二击按新单击记账
        channel_.post_intent({UiIntent::Kind::PlayPause});
      }
      const bool down_edge = in.down && !down_prev_;
      const bool up_edge = !in.down && down_prev_;
      if (down_edge) {
        // 按下归类（弹起沿用）：顶栏空白（纯几何）→ Widget（任一悬停位）→ Stage。
        // 顶栏三键落在 hover bit0-2 → Widget；全屏态无顶栏（chrome 不渲染）。
        const SkinBtnGeom sb = skin_button_geom(theme_, (float)w);
        const bool on_skin_btn = in.mx >= sb.x && in.mx < sb.x + sb.w && in.my < sb.h;
        const UpdateBtnGeom ub = update_button_geom(nvg_.ctx(), theme_, (float)w);
        const bool upd_expanded = in.btns.hover[kBtnUpdateTop] > 0.01f;
        const float upd_x = upd_expanded ? ub.x : ub.right - ub.base_w;
        const float upd_w = upd_expanded ? ub.w : ub.base_w;
        const bool on_update_btn =
            in.update.stage == UpdateStage::Ready && in.mx >= upd_x &&
            in.mx < upd_x + upd_w && in.my < ub.h;
        // v0.6.4 d471：帮助按钮（右侧簇最左位；口径与悬停位一致）
        const bool upd_vis_p = in.update.stage == UpdateStage::Ready;
        const UpdateBtnGeom hb =
            help_button_geom(nvg_.ctx(), theme_, (float)w, upd_vis_p,
                             in.btns.hover[kBtnUpdateTop]);
        const bool hexp_p = in.btns.hover[kBtnHelpTop] > 0.01f;
        const float hbx = hexp_p ? hb.x : hb.right - hb.base_w;
        const float hbw = hexp_p ? hb.w : hb.base_w;
        const bool on_help_btn = in.mx >= hbx && in.mx < hbx + hbw && in.my < hb.h;
        const bool top_bar = !in.fullscreen && in.my < Lay.topBarH &&
                             in.mx < (float)w - 3.f * Lay.winBtnW && !on_skin_btn &&
                             !on_update_btn && !on_help_btn;
        ptr_region_ = top_bar ? PtrRegion::TopBar
                              : (hover_key != 0 ? PtrRegion::Widget : PtrRegion::Stage);
        ptr_state_ = PtrState::Pressed;
        in_dbl_ = false;
        press_x_ = in.gx;  // d222：按下锚点用**全局屏幕坐标**（不受窗口移动/最大化影响）
        press_y_ = in.gy;
        // 三段式②：本按下若落在双击窗口内（UP1→DOWN2 ≤ 窗口 且 ≤ dblRect）→
        // 双击在 DOWN2 立即成立（Windows 口径 WM_LBUTTONDBLCLK 在第二击按下发出）。
        // 双击时长分区域：视频空白 150ms 用户定值，其余读系统 GetDoubleClickTime；
        // 播放/全屏态放宽（d80 用户定值 200ms，首版 300ms 手感偏钝——看片双击
        // 节奏偏慢，150ms 容易
        // 被拆成两次单击 = 连续 PlayPause「干扰」）。
        if (ptr_region_ != PtrRegion::Widget && up1_at_ > 0) {
          const double win_sec =
              ptr_region_ == PtrRegion::Stage
                  ? (in.fullscreen || snap.state == TransportState::Playing
                         ? thr.stage_dbl_pending_sec
                         : thr.stage_dbl_time_sec)
                  : thr.dbl_time_sec;
          const double dt = now - up1_at_;
          const double dx = std::fabs(in.gx - up1_x_), dy = std::fabs(in.gy - up1_y_);
          if (dt <= win_sec && dx <= thr.dbl_rect_px && dy <= thr.dbl_rect_px) {
            in_dbl_ = true;
            up1_at_ = 0;  // 三击不连判：双击成立后下一轮从头计（测试矩阵 §9）
            pend_single_ = false;  // 双击成立 = 取消挂起单击（否则全屏夹带暂停）
            if (ptr_region_ == PtrRegion::Stage)
              channel_.post_intent({UiIntent::Kind::ToggleFullscreen});
            else
              channel_.post_intent({UiIntent::Kind::ToggleMaximize});
          }
        }
      } else if (ptr_state_ != PtrState::Idle) {
        // PRESSED 推进：|Δ|>kDragPx 一次性转 DRAGGED（防抖，§2）。
        // 拖动指令恒产生、消费与否由主线程按区域决定（需求 #3「指令必须被识别」）。
        // d222：Δ 用**全局屏幕坐标**（in.gx/gy）——双击时全局位置不变、拖动才变，
        // 且不受窗口几何跳变（最大化/还原/全屏改客户区尺寸）影响。故无需再特判几何跳变。
        if (ptr_state_ == PtrState::Pressed &&
            (std::fabs(in.gx - press_x_) > thr.drag_px ||
             std::fabs(in.gy - press_y_) > thr.drag_px)) {
          ptr_state_ = PtrState::Dragged;
          const UiIntent::DragRegion rg = ptr_region_ == PtrRegion::TopBar
                                              ? UiIntent::DragRegion::TopBar
                                              : ptr_region_ == PtrRegion::Widget
                                                    ? UiIntent::DragRegion::Widget
                                                    : UiIntent::DragRegion::Stage;
          channel_.post_intent({UiIntent::Kind::DragMove, 0, false, rg});
          if (ptr_region_ == PtrRegion::Widget) {
            // 按钮拖出 = 取消按压归属：按压视觉淡出、抬起不再可能误触
            //（关闭键按下→反悔拖出→拖回→弹起 = 不再误关，需求 #3）。
            // 直接写渲染线程独占槽：本帧即使被跳帧也不丢（跳帧路径不存回铁律）。
            channel_.render_state().btns.press_id = -1;
            in.btns.press_id = -1;
          }
        }
        if (up_edge) {
          if (ptr_state_ == PtrState::Pressed && !in_dbl_) {
            if (ptr_region_ == PtrRegion::Stage) {
              // 三段式①：单击触发点 = UP1。窗口态立即触发（d69：废除全局
              // 延迟确认）；播放/全屏态挂起待消歧（d78，窗宽 d80 定 200ms）——立即发会
              // 在双击成立时夹带一次 PlayPause（全屏切换必然伴随暂停=干扰）。
              if (in.fullscreen || snap.state == TransportState::Playing) {
                pend_single_ = true;  // up1_at_ 下方记账即挂起截止基准
              } else {
                channel_.post_intent({UiIntent::Kind::PlayPause});
              }
            }
            // 三段式②记账（Widget 区不记：按钮无双击语义，§4 Windows 惯例）
            up1_at_ = now;
            up1_x_ = in.gx;  // d222：全局坐标
            up1_y_ = in.gy;
          }
          ptr_state_ = PtrState::Idle;
          in_dbl_ = false;
        }
      }
    }
    down_prev_ = in.down;
  }

  // —— v0.4.0 d59：完整归因表（P1+P2，区域重绘真正生效）——
  // 两类条目（REGION_REDRAW_PLAN.md §6）：
  //   持续动画：窗口活动期间每帧 invalidate 对应区域（fade 窗口 / OSD 生命周期 /
  //     缩略图浮层 / 按钮缓动槽位 / 诊断徽章列）；
  //   瞬时事件：旧∪新矩形（悬停差集 / state 切换 / OSD 与浮层出现·消失 / 按下边沿）。
  // 几何唯一来源 = UiRegions：本帧 R 与上帧 last_regions_ 逐字段差集归因。
  // 不可区域化的条目保持整窗：视频整窗底层（视频帧）/ 窗口形态 / 媒体信息类快照 /
  // on_refresh 与 set_pip（forced）/ 首帧 / 2s 心跳自愈（勿动）。
  // 安全阀：并集 bbox > 60% 窗口面积升整窗（免碎片矩形，绘制成本近似整窗）。
  // ⚠️ 新增会改变画面的状态/字段必须在此表加归因条目（延续 d43/d51 铁律）；
  //    漏归因 = 残影，由 2s 心跳自愈 + FR_DBG_DAMAGE=2 差分校验器兜底。
  // d569：底栏几何本帧只算一次（原 compute_regions / bar_hit / draw_bottom_bar 各自算，
  // 每帧 6 次 geom_of；Geom 只依赖 w/h/snap/media，与冻结前后输入无关，可安全共用）。
  const Geom geom_now =
      geom_of(nvg_.ctx(), theme_, (float)w, (float)h, snap, snap.has_session);
  const float fade_now =
      pip_mode_ ? 1.f : chrome_fade(nvg_.ctx(), theme_, (float)w, (float)h, snap, in,
                                    snap.has_session);
  UiRegions R = compute_regions(nvg_.ctx(), theme_, (float)w, (float)h, snap, in,
                                snap.has_session, pip_mode_, fade_now, thumb_ != nullptr,
                                &geom_now);
  // —— v0.6.4：更新弹窗布局（绘制/hit-test/归因唯一来源）——
  // 模态卡片几何随窗口尺寸自适应，每帧出帧路径重算；跳帧路径不需要。
  UpdateDialogLayout update_lay;
  if (R.update_visible) {
    update_lay = update_dialog_layout(nvg_.ctx(), theme_, (float)w, (float)h, in.update);
    R.update_dialog = DmgRect{(int)update_lay.x, (int)update_lay.y, (int)update_lay.w,
                              (int)update_lay.h};
  }
  uint32_t dmg_reasons = 0;
  Damage dmg;
  // 脏区加入：外扩 2px（反锯齿/圆角溢出，§11）+ 窗口内钳制（Damage.add 不裁越界）
  auto dmg_add = [&](const DmgRect& r) {
    if (r.w <= 0 || r.h <= 0) return;
    const int x0 = r.x - 2 < 0 ? 0 : r.x - 2;
    const int y0 = r.y - 2 < 0 ? 0 : r.y - 2;
    const int x1 = r.x + r.w + 2 > w ? w : r.x + r.w + 2;
    const int y1 = r.y + r.h + 2 > h ? h : r.y + r.h + 2;
    if (x1 > x0 && y1 > y0) dmg.add(x0, y0, x1 - x0, y1 - y0);
  };
  auto dmg_all = [&](uint32_t bit) {
    dmg.add_all(w, h);
    dmg_reasons |= bit;
  };
  // 悬停位 → 控件矩形（与 hover_key_of 位定义一一对应，几何取自 UiRegions）
  auto add_hover_rects = [&](uint32_t key, const UiRegions& Rg, bool center_vis) {
    for (int b = 0; b <= 18; b++) {
      if (!(key & (1u << b))) continue;
      switch (b) {
        case 0: case 1: case 2: dmg_add(Rg.win_btn[b]); break;
        case 3: dmg_add(Rg.bar_btn[kBtnPlay]); break;
        case 4: dmg_add(Rg.bar_btn[kBtnPrev]); break;
        case 5: dmg_add(Rg.bar_btn[kBtnNext]); break;
        case 15: dmg_add(Rg.bar_btn[kBtnStop]); break;  // d158：停止键悬停
        case 6: dmg_add(Rg.track); break;
        case 7: dmg_add(Rg.time_cur); dmg_add(Rg.time_left); break;
        case 8: dmg_add(Rg.bar_btn[kBtnMute]); break;
        case 9: dmg_add(Rg.volume); break;
        case 10: dmg_add(Rg.bar_btn[kBtnPip]); break;
        case 11: dmg_add(Rg.bar_btn[kBtnFullscreen]); break;
        case 12: if (center_vis) dmg_add(Rg.center_play); break;
        case 13: case 14: dmg_add(Rg.prompt_bar); break;  // d74 提示条两按钮
        case 16: dmg_add(Rg.bar_btn[kBtnSpeed]); break;   // d169 倍速键
        case 17: dmg_add(Rg.skin_btn); break;             // d182 皮肤按钮
        case 18: dmg_add(Rg.update_btn); break;           // v0.6.4 d464 更新按钮
        case 19: dmg_add(Rg.help_btn); break;             // v0.6.4 d471 帮助按钮
        default: break;
      }
    }
  };

  // —— 整窗条目 ——
  if (!ever_drawn_) dmg_all(1u << 0);                  // 首帧
  if (thumb_new && R.thumb_visible) {                  // 新缩略图帧（浮层内容更新）
    dmg_add(R.thumb_card);
    dmg_reasons |= 1u << 1;
  }
  if (forced) dmg_all(1u << 2);                        // set_pip/名字/on_refresh/菜单开关
  if (w != last_w_ || h != last_h_) dmg_all(1u << 3);  // 尺寸
  if (frame_pending_) dmg_all(1u << 7);            // 视频新帧（整窗底层，不可区域化）
  if (now - last_keepalive_ >= 2.0) dmg_all(1u << 9);  // 2s 心跳（自愈通道，勿动）

  // —— 瞬时：窗口形态（全屏/最大化/圆角）——
  if (in.fullscreen != last_in_key_.fullscreen || in.maximized != last_in_key_.maximized ||
      in.win_radius != last_in_key_.win_radius)
    dmg_all(1u << 4);
  // —— 瞬时：媒体信息类快照（模式切换级，低频、保守整窗）——
  if (snap.uri != last_snap_.uri || snap.metadata != last_snap_.metadata ||
      snap.title != last_snap_.title || snap.next_uri != last_snap_.next_uri ||
      snap.next_metadata != last_snap_.next_metadata ||
      snap.source != last_snap_.source ||  // d310：来源切换（DLNA↔AirPlay）必须重绘标题栏徽章
      snap.has_session != last_snap_.has_session ||
      snap.picture_ready != last_snap_.picture_ready ||
      snap.stopped_at != last_snap_.stopped_at ||
      snap.is_live != last_snap_.is_live || snap.seekable != last_snap_.seekable)
    dmg_all(1u << 5);

  // —— 瞬时：悬停差集（旧∪新悬停目标的控件矩形）——
  if (hover_key != last_hover_key_) {
    add_hover_rects(last_hover_key_, last_regions_, last_regions_.center_visible);
    add_hover_rects(hover_key, R, R.center_visible);
    dmg_reasons |= 1u << 4;
  }
  // —— 瞬时：按下/抬起边沿（按压视觉：底色加深/图标缩小/音量滑块放大）——
  if (in.down != last_in_key_.down) {
    add_hover_rects(hover_key, R, R.center_visible);
    dmg_reasons |= 1u << 4;
  }
  // —— 瞬时：拖拽开始/结束边沿（knob 与条样式切换、seek 提交后条回真实位置）——
  if (in.drag_progress != last_in_key_.drag_progress) {
    dmg_add(R.track); dmg_add(R.time_cur); dmg_add(R.time_left); dmg_add(R.mini_line);
    dmg_reasons |= 1u << 4;
  }
  if (in.drag_volume != last_in_key_.drag_volume) {
    dmg_add(R.volume);
    dmg_reasons |= 1u << 4;
  }
  // —— 持续：拖拽/键盘预览进行中（每帧 invalidate 跟随区域）——
  if (in.drag_progress || in.drag_volume || kb_preview_now) {
    if (in.drag_progress || kb_preview_now) {
      dmg_add(R.track); dmg_add(R.time_cur); dmg_add(R.time_left); dmg_add(R.mini_line);
    }
    if (in.drag_volume) { dmg_add(R.volume); dmg_add(R.bar_btn[kBtnMute]); }
    dmg_reasons |= 1u << 4;
  }
  // —— 瞬时：快照过程字段（播放进度/音量/播放态——高频路径的精确化主力）——
  if (snap.state != last_snap_.state) {
    dmg_add(last_regions_.center_play);  // 中央键出现/消失：旧∪新
    dmg_add(R.center_play);
    dmg_add(R.bar_btn[kBtnPlay]);        // 播放键图标 播放↔暂停
    dmg_reasons |= 1u << 5;
  }
  if (snap.position != last_snap_.position || snap.duration != last_snap_.duration) {
    dmg_add(R.track); dmg_add(R.time_cur); dmg_add(R.time_left); dmg_add(R.mini_line);
    dmg_reasons |= 1u << 5;
  }
  if (snap.volume != last_snap_.volume || snap.muted != last_snap_.muted) {
    dmg_add(R.volume); dmg_add(R.bar_btn[kBtnMute]);
    dmg_reasons |= 1u << 5;
  }
  if (snap.speed != last_snap_.speed) {  // d169：按钮标签变化（弹层打勾开着的帧由持续条目覆盖）
    dmg_add(R.bar_btn[kBtnSpeed]);
    dmg_reasons |= 1u << 5;
  }
  // —— 持续：面板淡入淡出窗口（底栏带 + 迷你线带；顶栏常显/中央键常显不参与）——
  // d202：待机态（无画面）同样要淡出 → 去掉 has_picture 限制。
  // d203：鼠标在操作栏区域时隐藏延迟更长 → 窗口按对应阈值取。
  const double hide_after =
      (in.my >= (float)h - Lay.botBarH) ? Lay.barHoverHideSec : Lay.idleHideSec;
  if (!pip_mode_ && now - in.last_input < hide_after + Lay.fadeSec + 0.15) {
    dmg_add(R.bottom_bar);
    dmg_add(R.mini_line);
    dmg_reasons |= 1u << 6;
  }
  // —— 持续：OSD 生命周期（出现→保持→淡出，纯时间推算）——
  if (R.osd_visible && now - in.osd_at < Lay.osdFadeIn + Lay.osdHold + Lay.osdFadeOut + 0.05) {
    dmg_add(R.osd);
    dmg_reasons |= 1u << 6;
  }
  // —— 瞬时：OSD 出现/消失（kind 归零帧生命周期条目已失效，靠可见性差集兜住）——
  if (R.osd_visible != last_regions_.osd_visible) {
    dmg_add(last_regions_.osd);
    dmg_add(R.osd);
    dmg_reasons |= 1u << 6;
  }
  // —— d74 提示条：出现/消失（旧∪新横幅矩形）+ 淡入淡出窗口（静止边界可算，
  //     与 OSD 同理；停留中段只有按钮缓动 → bit8，无整条持续开销）——
  if (R.prompt_visible != last_regions_.prompt_visible) {
    dmg_add(last_regions_.prompt_bar);
    dmg_add(R.prompt_bar);
    dmg_reasons |= 1u << 11;
  }
  if (R.prompt_visible) {
    const double age = now - in.clip_at;
    if (age < Lay.promptFadeSec || age >= Lay.promptHoldSec) {
      dmg_add(R.prompt_bar);
      dmg_reasons |= 1u << 11;
    }
  }
  // —— 持续：键盘预览保留期（迷你线 kb 值回真实位置的窗口）——
  if (!pip_mode_ && now < in.kb_preview_until + 0.05) {
    dmg_add(R.mini_line);
    dmg_reasons |= 1u << 6;
  }
  // —— 缩略图浮层：可见性/位置差集（跟随移动 = y 每帧不同 → 自动持续 invalidate）——
  if (R.thumb_visible != last_regions_.thumb_visible ||
      R.thumb_card.y != last_regions_.thumb_card.y) {
    dmg_add(last_regions_.thumb_card);
    dmg_add(R.thumb_card);
    dmg_reasons |= 1u << 1;
  }
  // —— 持续：按钮缓动（busy 槽 → 控件矩形；pip 不跑 button_hit，已门控）——
  // d54 语义保持：hover/press 处于中间态就出帧，动画驱动到收敛才静默。
  const uint32_t busy_mask = pip_mode_ ? 0u : buttons_busy_mask(in.btns);
  if (busy_mask) {
    for (int b = 0; b < ButtonFx::kMax; b++) {
      if (!(busy_mask & (1u << b))) continue;
      if (b <= kBtnFullscreen) dmg_add(R.bar_btn[b]);
      else if (b <= kBtnWinClose) dmg_add(R.win_btn[b - kBtnWinMin]);
      else if (b == kBtnCenterPlay) dmg_add(R.center_play);
      else if (b == kBtnSkin) dmg_add(R.skin_btn);  // d182：顶栏皮肤按钮缓动
      else if (b == kBtnUpdateTop) {  // v0.6.4 d464（更新缓动时帮助位随动左移）
        dmg_add(R.update_btn);
        dmg_add(R.help_btn);
      } else if (b == kBtnHelpTop) dmg_add(R.help_btn);  // v0.6.4 d471
      else if (b >= kBtnUpdate0 && b <= kBtnUpdate2) dmg_add(R.update_dialog);  // v0.6.4
      else dmg_add(R.prompt_bar);  // d74：kBtnClipPlay/kBtnClipIgnore（横幅内两按钮）
    }
    dmg_reasons |= 1u << 8;
  }
  // —— 持续：右键菜单开着（hover 高亮/按下反馈都在面板内；几何固定，用上帧存档）——
  if (ctx_open_) {
    dmg_add(last_regions_.ctx_menu);
    dmg_reasons |= 1u << 4;
  }
  // —— d347：二级子菜单开着（同主菜单口径；hover 高亮/勾选随动）——
  if (ctx_sub_open_) {
    dmg_add(last_regions_.ctx_sub_menu);
    dmg_reasons |= 1u << 4;
  }
  // —— v0.6.1 d350：帮助面板开着（全屏遮罩 + 卡片；开关帧由 set_help 置
  // force_dirty，开着期间恒全屏失效——低频面板，不做精确差集）——
  if (help_open_) {
    dmg_all(1u << 4);
    dmg_reasons |= 1u << 4;
  }
  // —— v0.6.4 d464：顶栏更新按钮出现/消失（Ready 边沿；旧∪新包络）——
  // 帮助按钮位置随更新可见性联动，边沿帧一并补画旧∪新帮助包络。
  if (R.update_btn_visible != last_regions_.update_btn_visible) {
    dmg_add(last_regions_.update_btn);
    dmg_add(R.update_btn);
    dmg_add(last_regions_.help_btn);
    dmg_add(R.help_btn);
    dmg_reasons |= 1u << 4;
  }
  // —— v0.6.4 d471：顶栏帮助按钮出现/消失（全屏边沿；包络随宽度变化）——
  if (R.help_btn_visible != last_regions_.help_btn_visible) {
    dmg_add(last_regions_.help_btn);
    dmg_add(R.help_btn);
    dmg_reasons |= 1u << 4;
  }
  // —— v0.6.4：更新弹窗（模态，全屏遮罩 + 卡片）——
  // 打开/关闭帧整窗重画（半透明遮罩不幂等，且关闭要把遮罩下的画面补回来）；
  // 开着期间整窗失效（进度文字 4Hz 更新 + 卡片内容随 stage 变化，低频场景）。
  if (in.update.prompt != last_in_key_.update.prompt) dmg_all(1u << 4);
  if (in.update.prompt) dmg_all(1u << 4);
  // —— d169：倍速弹层开着（hover 高亮/按下反馈；几何固定，用上帧存档）——
  if (speed_open_) {
    dmg_add(last_regions_.speed_menu);
    dmg_reasons |= 1u << 4;
  }
  // —— d182：皮肤弹层开着 ——
  if (skin_open_) {
    dmg_add(last_regions_.skin_menu);
    dmg_reasons |= 1u << 4;
  }
  // —— 瞬时：诊断徽章内容变化（d62 重构）——
  // 原「持续」条目只要徽章开着就每帧 invalidate 徽章列 → 开帧率显示 = 恒
  // 60fps 自举：徽章自己制造自己显示的帧率，静默读数永不回落（用户实测抓到，
  // 也是 d58 决议"最后限帧"前必须先除掉的验证污染源）。改为内容变化驱动：
  // 量化值对「已绘制基准」比较，变了才 invalidate；基准只在出帧路径推进，
  // 且要求徽章列实际被画到（bbox 覆盖）——否则基准动了屏幕没画 = 停更。
  if (!pip_mode_ && (show_info_ || show_fps_ || show_video_fps_)) {
    const BadgeQ q =
        badge_quant(show_fps_, fps_ema_, show_video_fps_, media_.vfps, show_info_, media_);
    if (!q.eq(badge_q_drawn_)) {
      // 新旧包络并集：行数变化（音频行出现/消失、徽章开关）时旧胶囊区域也失效
      dmg_add(badge_column_rect(in.fullscreen, Lay.topBarH, w, badge_q_drawn_.lines,
                                Lay.badgeFont, Lay.badgePadY));
      dmg_add(badge_column_rect(in.fullscreen, Lay.topBarH, w, q.lines,
                                Lay.badgeFont, Lay.badgePadY));
      dmg_reasons |= 1u << 10;
    }
  }
  // —— 安全阀：并集 bbox > 60% 窗口面积 → 升整窗 ——
  if (!dmg.empty() && !dmg.full()) {
    const DmgRect bb = damage_bbox(dmg);
    if ((long long)bb.w * bb.h * 5 >= (long long)w * h * 3) {
      dmg.clear();
      dmg_all(1u << 11);
    }
  }

  if (dmg.empty()) {
    // 跳帧：render_state 槽未推进，无需存回（帧末存回只在出帧路径）。
    // d47：跳帧后放宽下一轮等待（无事件变化靠轮询感知：缩略图就绪等）；
    // 有事件的变化都会 post 即时唤醒，不走这个超时。
    // d53：播放中保持 8ms 短轮询 —— 旗标 peek 的感知粒度就是视频帧的到帧延迟
    //（25fps 帧距 40ms，若放宽到 60ms 下一帧最多晚 20ms，会抖）。
    next_wait_ = playing_video ? 0.008 : 0.06;
    return;
  }
  // —— d63 动画限帧：纯动画归因帧限到 30fps，事件帧永不限流 ——
  // 依据（d58 决议的收尾步）：按钮悬停期 GPU ~10% 的根源不是绘制面积（0.7%
  // 窗口），而是「每帧固定税（blit + swap + DWM 合成）× 帧率」。动画类帧的
  // 内容由时间连续推进，60Hz 采样是浪费；事件类（悬停/按下/拖拽边沿、快照
  // 字段、视频帧、缩略图、尺寸、强制、心跳、首帧、徽章内容变化）响应零延迟
  // 永不限流；混合归因（动画+事件同帧）按事件帧放行。
  // 跳帧不存回任何基准：动画源连续，下轮归因会重新触发同条目，跳过的间隔由
  // 下一出帧帧的大 dt 一次补齐（prev_now_ 只在本闸门放行后推进）——动画时长
  // 不变形。d62 的徽章内容变化（bit10）按事件对待：EMA 衰减的读数刷新不被限流。
  static constexpr uint32_t kAnimBits = (1u << 6) | (1u << 8);  // sched + btns
  if ((dmg_reasons & ~kAnimBits) == 0) {
    if (now - last_anim_draw_ < 1.0 / 30.0) {
      next_wait_ = 1.0 / 30.0 - (now - last_anim_draw_);
      if (next_wait_ < 0.008) next_wait_ = 0.008;
      return;
    }
    last_anim_draw_ = now;
  }
  // —— 出帧闸门放行：从这里起本帧一定画，时间基准在此推进 ——
  prev_now_ = now;
  frame_t0_ = now;  // ★d320：渲染泵帧成本计时起点
  // d54：放开 20fps 上限（用户裁决：d48 时代 60fps 的顾虑是「触发点多、占用高
  // 且持续」，根因已被 d51 悬停语义 + d53 旗标驱动消解 —— 出帧已全部按需，
  // 动画期占用高点只是事件响应）。min_gap/rate_ok 门控整体移除：动画帧由
  // vsync 自然限到 60Hz，静态期（面板可见但画面不变的 scheduled 段）出相同帧
  // 的代价用户已知情接受。
  // 出帧路径：播放中 8ms 短轮询（等下一个视频帧旗标，帧距感知 ≤8ms）；
  // 非播放 16ms —— scheduled/OSD/按钮缓动窗口内的动画采样密度（vsync 兜底）。
  next_wait_ = playing_video ? 0.008 : 0.016;

  // FR_DBG_DAMAGE=3：出帧原因（位标记）+ 出帧间隔，限频 1s（§10 度量项）。
  // 用途：定位"谁在触发渲染"——forced 高频=refresh 洪流、input=鼠标/悬停、
  // snap=DMR 事件洪流、sched=动画窗口。正常静默期此日志应几乎不出现。
  if (dbg_lvl_ >= 3 && now - last_dmg_log_ >= 1.0) {
    static constexpr const char* kNames[12] = {"first",  "thumb", "forced",   "size",
                                               "input",  "snap",  "sched",    "mpv",
                                               "btns",   "keepalive", "badges", "safety"};
    std::string rs;
    for (int i = 0; i < 12; i++)
      if (dmg_reasons & (1u << i)) (rs += kNames[i]) += ' ';
    FR_LOG_INFO("[DMG3] reasons=[{}] dt={:.3f}s", rs, now - last_draw_at_);
    if (dmg_reasons & (1u << 8)) {
      // 按钮级细查：打出每个非收敛槽的 id 与值（d57 修复定位）
      static constexpr const char* kBtn[ButtonFx::kMax] = {
          "play", "prev", "next", "stop", "speed", "mute", "pip", "fs",
          "winMin", "winMax", "winClose", "center", "clipPlay", "clipIgnore", "b14", "b15"};
      for (int i = 0; i < ButtonFx::kMax; i++) {
        const float h = in.btns.hover[i];
        const float p = in.btns.press[i];
        if (h != 0.f && h != 0.5f && h != 1.f)
          FR_LOG_INFO("[DMG3] busy btn={} hover={:.4f}", kBtn[i], h);
        if (p != 0.f && p != 1.f)
          FR_LOG_INFO("[DMG3] busy btn={} press={:.4f}", kBtn[i], p);
      }
    }
    last_dmg_log_ = now;
  }

  // 是否处于"用户拖拽调整大小"中。d63 曾整链冻结（FBO 重建 + 视频重渲全停，
  // 画面 = 旧帧拉伸）防「每帧 glTexImage2D + 全视频管线」拖拽卡顿；
  // d161 改为**降帧续渲**：FBO 重建与视频重渲共用 30fps 时钟（kLiveResizeVideoSec，
  // 与 d63 动画限帧同先例），未到点的帧沿用旧容量 FBO 的有效内容拉伸顶上，
  // 到点先按新尺寸重建再全渲染 —— 拖拽中视频持续更新且长宽比始终正确。
  // 重建放行的依据：app_fbo_ 在 live_resize 中本就每帧精确重建实测无感
  //（d60 注释：分配走驱动内存池），视频 FBO 同价；大头是视频全管线，已限到 30fps。
  const bool live_resize = window_.interactive_resize();
  static constexpr double kLiveResizeVideoSec = 1.0 / 30.0;  // d161：拖拽中视频降帧间隔

  // d214：**视频 stage 区域** —— 标题栏（顶栏）可见时**不计入**渲染区，视频从其下缘开始；
  // 标题栏隐藏（全屏 / 画中画）时才允许占满整窗。规则由用户定：标题栏常显为窗口模式，
  // 但它是 chrome、不属于"画面应该覆盖"的区域；操作栏是自动隐藏的悬浮层，不抠。
  // FBO 按 stage 的**物理**尺寸分配（高 DPI 下保持清晰），fit_math 依此比例做 cover/contain。
  const bool topbar_shown = !in.fullscreen && !pip_mode_;
  const float stage_top = topbar_shown ? theme_.layout.topBarH : 0.f;
  const int stage_h = (int)std::lround((float)h - stage_top);
  if (stage_h <= 0) return;
  // ★d623：波纹绘制抽成局部函数 —— 普通窗口画在整窗舞台；画中画模式画在小窗内。
  //   之前画中画无效的根因：PiP 分支在"没有视频纹理"时用 draw_standby_mini 覆盖整窗，
  //   而纯音频会话恰好永远没有视频纹理，波纹刚画上去就被待机小窗盖掉。
  auto draw_viz = [&]() {
    const int vt = visualizer_.load(std::memory_order_acquire);
    viz_.set_type(static_cast<ui::VisualizerType>(vt < 0 || vt > 6 ? 2 : vt));
    if (vt <= 0) return;
    const AudioSpectrum sp = player_.audio_spectrum();
    ui::VisualizerFrame vf;
    vf.valid = sp.valid;
    vf.peak = sp.peak;
    vf.rms = sp.rms;
    for (int i = 0; i < 16; ++i) vf.band[i] = sp.band[i];
    viz_.draw(nvg_.ctx(), theme_, 0.0f, 0.0f, (float)w, (float)h, vf, dt);
    // 波纹是持续动画 —— 每帧整窗失效，否则只画到"事件触发的那一帧"，
    //   交叉淡入/相位推进都停在旧帧上（实测：切换后画面停在上一型的首帧）。
    if (snap.state == TransportState::Playing) {
      force_dirty_.store(true, std::memory_order_release);
    }
  };
  // —— ① 视频层：GStreamer 出帧（GLMemory 零拷贝纹理）→ 几何交给 fit_math ——
  // 旧 mpv 路径整体退场（mpv→fbo_→nanovg 句柄 + SEH + 软件上传）：
  //   · 纹理由 GstGL 在解码线程产出，与 UI 共享同一 GL 上下文，这里只取纹理名注册；
  //   · 缩放/填充/平移不再让后端重渲，合成期按 VideoGeometry 算目标矩形（规格 §5.3）。
  dec_t0_ = mono_now();  // ★d320 计时字段沿用（现为「出帧 + 注册 + 几何」段）
  bool have_src = false;
  if (has_picture) {
    VideoFrame f;
    if (player_.take_frame(&f) && f.texture != 0) {
      if (frame_in_use_) {  // 上一帧还没画完就再来一帧：先还再取，绝不持双帧
        player_.release_frame();
        frame_in_use_ = false;
      }
      cur_frame_ = f;
      frame_in_use_ = true;
    }
    if (cur_frame_.texture != 0) {
      // 纹理 → 图像句柄：按 (纹理名, 尺寸) 命中缓存（GstGL 纹理池会轮转多张）。
      int img = 0;
      for (const PicSlot& s : pic_slots_) {
        if (s.img != 0 && s.tex == cur_frame_.texture && s.w == cur_frame_.width &&
            s.h == cur_frame_.height) {
          img = s.img;
          break;
        }
      }
      if (img == 0) {
        img = nvg_.create_image_from_handle(cur_frame_.texture, cur_frame_.width,
                                            cur_frame_.height, 0);
        PicSlot& slot = pic_slots_[pic_next_];
        pic_next_ = (pic_next_ + 1) % kPicSlots;
        if (slot.img != 0) nvg_.delete_image(slot.img);
        slot.img = img;
        slot.tex = cur_frame_.texture;
        slot.w = cur_frame_.width;
        slot.h = cur_frame_.height;
        if (img == 0)
          FR_LOG_ERROR("[GST] 视频纹理注册失败 tex={} {}x{}", cur_frame_.texture,
                       cur_frame_.width, cur_frame_.height);
        else
          FR_LOG_INFO("[GST] 视频纹理就绪 tex={} {}x{}", cur_frame_.texture,
                      cur_frame_.width, cur_frame_.height);
        // ★d557：GstGL 出来的纹理 WRAP 是 GL 默认的 GL_REPEAT。nvg 的 image pattern
        // 一旦把 UV 采到 [0,1] 之外（cover/zoom/尺寸切换的瞬时帧），就会平铺出重复
        // 画面（真机：AirPlay 1080p 镜像画面上下各糊一条彩色带）。压成 CLAMP_TO_EDGE：
        // GstGL 自己只用 [0,1] 采样，不受影响；越界只会取边缘像素，不会再糊一条画面。
        glBindTexture(GL_TEXTURE_2D, cur_frame_.texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        // FR_DBG_TEX：纹理契约核对。整屏纯色（尤其暗红=R8 luma 当 RGBA 采样）时，
        // 用实际 GL 对象的尺寸/内部格式/首像素判断是"共享上下文没共享到"还是
        // "采样了单通道平面"。只在新纹理名首次注册时打，不拖帧率。
        if (std::getenv("FR_DBG_TEX") != nullptr) {
          GLint tw = 0, th = 0, ifmt = 0;
          glBindTexture(GL_TEXTURE_2D, cur_frame_.texture);
          glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &tw);
          glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &th);
          glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &ifmt);
          FR_LOG_INFO("[TEX] id={} 是纹理={} 实际={}x{} 内部格式=0x{:04x}",
                      cur_frame_.texture, glIsTexture(cur_frame_.texture) ? 1 : 0, tw, th,
                      ifmt);
        }
      }
      pic_img_ = img;
      pic_tex_ = cur_frame_.texture;
      pic_w_ = cur_frame_.width;
      pic_h_ = cur_frame_.height;
      // 几何：舞台（逻辑像素，已扣顶栏）→ 目标矩形。纯函数，可离线对拍。
      const VideoGeometry g = player_.geometry();
      FitInput fin;
      fin.stage_w = w;
      fin.stage_h = stage_h;
      fin.video_w = cur_frame_.width;
      fin.video_h = cur_frame_.height;
      fin.mode = g.fit_mode;
      fin.zoom = g.zoom;
      fin.pan_x = g.pan_x;
      fin.pan_y = g.pan_y;
      const FitRect r = fit_rect(fin);
      video_x_ = r.x;
      video_y_ = r.y;
      video_w_ = r.w;
      video_h_ = r.h;
      have_src = pic_img_ != 0;
    }
  } else {
    // 停播 / 清空 URI：纹理由管线销毁，句柄缓存必须同步作废，否则下一段媒体
    // 若复用同名纹理会拿到过期包装（nvg 只存句柄号，无法自检）。
    bool any = false;
    for (PicSlot& s : pic_slots_) {
      if (s.img != 0) {
        nvg_.delete_image(s.img);
        s = PicSlot{};
        any = true;
      }
    }
    if (any || pic_img_ != 0) {
      pic_img_ = 0;
      pic_tex_ = 0;
      pic_w_ = pic_h_ = 0;
      cur_frame_ = VideoFrame{};
    }
  }

  // —— ② UI 路径：合成到 app_fbo_（d60：窗口内容唯一真值）——
  pump_dec_acc_ += (mono_now() - dec_t0_) * 1000.0;  // ★d320：解码段累计
  if ((mono_now() - dec_t0_) * 1000.0 > pump_dec_max_)
    pump_dec_max_ = (mono_now() - dec_t0_) * 1000.0;
  // v0.4.0 d56：full = 整窗路径（clip=nullptr，行为同 v0.3.1）；
  // partial = 区域路径：脏区并集 bbox（P0/P1 单矩形，见 damage.h damage_bbox）
  // → GL scissor（物理像素）+ nvgScissor（逻辑像素）双裁剪 → **只清脏区**（半透明
  // 栏不幂等，必须先清到透明再重画整栈，规划 §4.2）→ 全图层带 clip 重画。
  // nanovg BeginFrame 的 viewport 与 GL 状态不冲突（其实现从不调 glScissor，已核）。
  // d60：绘制目标从默认帧缓冲换成 app_fbo_ —— 区域帧的非脏区内容自持（FBO 是
  // 我们自己的纹理，内容永远保留），不再依赖 back buffer 残留（GL 规范未定义、
  // 驱动 flip 轮转下残留可能是旧帧 → 实测偶发闪烁）。帧末整体 blit 到默认帧
  // 缓冲再 swap（见帧末提交段）。ensure 无条件调用：live_resize 中也随窗口精确
  // 重建（该帧必为 full，全画覆盖新容量；分配走驱动内存池，代价可忽略）。
  if (!app_fbo_.ensure(fb_w, fb_h)) return;
  glBindFramebuffer(GL_FRAMEBUFFER, app_fbo_.fbo());
  glViewport(0, 0, fb_w, fb_h);
  begin_frame(nvg_.ctx(), w, h, px_ratio);
  DmgRect clip_r{};
  const DmgRect* clip = nullptr;
  if (dmg.full()) {
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
  } else {
    clip_r = damage_bbox(dmg);
    clip = &clip_r;
    dmg_scissor_begin(nvg_.ctx(), clip_r, fb_h, px_ratio, px_ratio);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);  // GL scissor 内 = 只清脏区
  }
  const float frame_rad = in.win_radius;

  // —— 空白处点击语义（单击 = 播放/暂停，双击 = 全屏）+ 中键静音 ——
  // 消歧：单击后等 dblClickSec（token，默认 300ms）；窗口内出现第二击 → 判双击，只切全屏。
  // "空白处"由 chrome 的几何判定（bar_hit / 顶栏三键），此处不重复实现第二份几何。
  // d45：菜单开着 → 底层 UI 冻结交互。给视图层传 down=false 的副本（按钮悬停仍亮、
  // 按压/点击不落——菜单面板叠在哪块按钮上，点菜单就不能误触底下的按钮）。
  // 拖拽进行中的除外：传 false 会让松手瞬间误判"拖完提交"，故保持原值。
  ViewInput vin = in;
  if ((ctx_open_ || ctx_sub_open_ || speed_open_ || skin_open_ || pan_drag_ ||
       help_open_ || in.update.prompt) &&
      !in.drag_progress && !in.drag_volume)
    vin.down = false;

  // —— v0.4.0 d57 修：隐藏按钮的冻结值清理（buttons_busy 恒真 → 60fps 死循环）——
  // d54 的 busy 收敛前提是"每个按钮每帧都被 button_hit 推进"；但**本帧不绘制的
  // 按钮没人推进**：播放/停止态的中央大播放键（只在暂停态绘制）、全屏态的顶栏
  // 三键（顶栏整段不渲染）、画中画的全部按钮。值冻在中间态（如悬停半程 0.37）
  // → buttons_busy 恒真 → 60fps 恒出帧（实测 [btns] dt=0.016 连续不收敛）。
  // 隐藏 = 视觉瞬间消失、无淡出动画可停 → 每帧幂等清零（代价 0）。只清 vin：
  // 帧末存回槽后下一帧 in.btns 即干净，busy 判定一帧自愈。
  if (pip_mode_) {
    vin.btns = ButtonFx{};
  } else {
    if (in.fullscreen) {
      vin.btns.hover[kBtnWinMin] = vin.btns.hover[kBtnWinMax] = vin.btns.hover[kBtnWinClose] = 0.f;
      vin.btns.press[kBtnWinMin] = vin.btns.press[kBtnWinMax] = vin.btns.press[kBtnWinClose] = 0.f;
      vin.btns.hover[kBtnSkin] = vin.btns.press[kBtnSkin] = 0.f;  // d182：全屏无顶栏
      vin.btns.hover[kBtnHelpTop] = vin.btns.press[kBtnHelpTop] = 0.f;  // d471：同上
    }
    // v0.6.4 d464：更新按钮不可见（全屏 / 非 Ready）→ 幂等清零，防 busy 冻结死循环
    if (in.fullscreen || in.update.stage != UpdateStage::Ready) {
      vin.btns.hover[kBtnUpdateTop] = 0.f;
      vin.btns.press[kBtnUpdateTop] = 0.f;
    }
    if (snap.state != TransportState::PausedPlayback) {
      vin.btns.hover[kBtnCenterPlay] = 0.f;
      vin.btns.press[kBtnCenterPlay] = 0.f;
    }
    if (!in.clip_visible) {
      // d74：提示条隐藏 → 两按钮幂等清零（与隐藏按钮同理由：无人推进 = 值冻结）
      vin.btns.hover[kBtnClipPlay] = vin.btns.hover[kBtnClipIgnore] = 0.f;
      vin.btns.press[kBtnClipPlay] = vin.btns.press[kBtnClipIgnore] = 0.f;
    }
  }
  const BarHit bh =
      bar_hit(nvg_.ctx(), theme_, (float)w, (float)h, snap, vin, snap.has_session, &geom_now);
  // —— d45：右键菜单条目表 + 布局（每帧重算；命中与绘制共用同一份几何）——
  // v0.6.1 d346：16 → 24（缩放四档 + 分隔线入菜单后满员 18；与 CtxMenuLayout
  // 的 ys[24]/sep[24] 成对扩容，两处必须同改）。
  // v0.6.1 d347：二级子菜单（「窗口大小」）——子条目表/布局与主菜单同帧重算，
  // 状态成员见 render_loop.h（ctx_sub_*）；关闭点统一走成员 close_ctx_sub()。
  // d501：撤播放控制条目后主菜单满员 14（窗口模式含「退出」+ 尾分隔线），24 余量更宽。
  CtxMenuItem ctx_items[CtxMenuLayout::kMaxItems];
  int ctx_n = 0;
  CtxMenuLayout ctx_lay;
  int ctx_hover = -1;
  CtxMenuItem sub_items[CtxMenuLayout::kMaxItems];
  int sub_n = 0;
  CtxMenuLayout sub_lay;
  bool in_sub = false;
  bool sub_left = false;      // 子面板翻到父面板左侧（箭头翻转）
  int sub_parent_idx = -1;    // 当前展开的父条目下标（-1 = 未展开）
  // d438：弹出可用区 = 窗口（留 ctxEdgePad）∩ 锚点所在显示器工作区。
  // 工作区由主线程在右键按下时算好（视口字段）；无有效信息 → 整窗。
  PopupArea popup_area;
  const float edge = theme_.layout.ctxEdgePad;
  popup_area.l = edge;
  popup_area.t = edge;
  popup_area.r = (float)w - edge;
  popup_area.b = (float)h - edge;
  if (in.popup_r > in.popup_l && in.popup_b > in.popup_t) {
    popup_area.l = std::max(popup_area.l, in.popup_l);
    popup_area.t = std::max(popup_area.t, in.popup_t);
    popup_area.r = std::min(popup_area.r, in.popup_r);
    popup_area.b = std::min(popup_area.b, in.popup_b);
    if (popup_area.r <= popup_area.l || popup_area.b <= popup_area.t)
      popup_area = PopupArea{edge, edge, (float)w - edge, (float)h - edge};
  }
  if (ctx_open_) {
    auto add = [&](const char* label, CtxAction a, bool en, bool chk = false,
                   bool checked = false) { ctx_items[ctx_n++] = {label, a, en, chk, checked}; };
    // ★d501：播放控制条目（播放/暂停、上/下一集、停止）整体撤出右键菜单——播放控制
    // 已有底栏按钮/空格键/媒体键覆盖，菜单只留窗口与画面类项。枚举与文案键照
    // LanguageMenu（d421）先例保留不删。
    // d159：全屏项随状态改标签（全屏中 = "退出全屏"）。
    add(in.fullscreen ? tr(i18n::StrId::CtxExitFullscreen) : tr(i18n::StrId::CtxFullscreen),
        CtxAction::ToggleFullscreen, true);
    add(tr(i18n::StrId::CtxPip), CtxAction::Pip, true);
    add(tr(i18n::StrId::CtxSkin), CtxAction::Skin, true);  // d182：打开皮肤弹层（右键为辅）
    add(nullptr, CtxAction::None, false);
    add(tr(i18n::StrId::CtxMediaInfo), CtxAction::ShowMediaInfo, true, true, show_info_);
    add(tr(i18n::StrId::CtxCastAutoFs), CtxAction::CastAutoFullscreen, true, true,
        cast_auto_fs_);
    // v0.6.1 d342：窗口置顶（独立于画中画；勾选态 = always_on_top_ 镜像）
    add(tr(i18n::StrId::CtxAlwaysTop), CtxAction::AlwaysOnTop, true, true, always_on_top_);
    // v0.6.1 d353：解码选择改二级子菜单（d352 的二值开关不够用——真机证实
    // auto-safe 选中的 d3d11va-copy 花屏，需要可选硬解后端；双显卡机 NVDEC
    // 走 RTX 专用解码器）。父条目手工构造（sub=true 画 ▸）：
    // ★d432：有挂起档时父条目也标「下次生效」，不展开子菜单也能看到。
    const bool decode_pending = pending_hwdec_ >= 0 && pending_hwdec_ != hwdec_mode_;
    const char* decode_parent_label = tr(i18n::StrId::CtxDecode);
    if (decode_pending) {
      ctx_decode_parent_label_ =
          std::string(tr(i18n::StrId::CtxDecode)) + tr(i18n::StrId::CtxDecodeNextCast);
      decode_parent_label = ctx_decode_parent_label_.c_str();
    }
    ctx_items[ctx_n++] = {decode_parent_label, CtxAction::DecodeMenu, true,
                          false, false, true};
    add(nullptr, CtxAction::None, false);
    // v0.6.1 d347：窗口大小改二级子菜单——主菜单只留父条目（sub=true 画 ▸，
    // hover 展开；四档 Zoom50–200 进子面板，勾选 = zoom_pct_ 镜像）。
    // add lambda 无 sub 参数，父条目手工构造：
    ctx_items[ctx_n++] = {tr(i18n::StrId::CtxWindowSize), CtxAction::WindowZoomMenu, true,
                          false, false, true};
    // d421：语言子菜单已从右键菜单移除（d362 引入）——语言切换只保留系统托盘
    // 勾选组（id 20/21，apply_language 共用入口）；CtxLanguage 文案键保留不删。
    // 右键菜单「画面缩放」二级子菜单（父条目同款 ▸；七档 = 画面相对窗口 50–500%，
    // 勾选 = vzoom_pct_ 镜像；激活 post VideoZoom 意图 → 主线程 set_video_zoom 执行）
    ctx_items[ctx_n++] = {tr(i18n::StrId::CtxVideoZoom), CtxAction::VideoZoomMenu, true,
                          false, false, true};
    // d426：画面填充二级子菜单父条目（同款 ▸；四档 = 自动/铺满/完整画面/拉伸，
    // 真值 = player.fit_mode 持久偏好，勾选 = fit_mode_ 镜像）。
    ctx_items[ctx_n++] = {tr(i18n::StrId::CtxFitMode), CtxAction::FitModeMenu, true,
                          false, false, true};
    // d610：音频波纹二级子菜单父条目（关闭 + 六型；真值 = player.visualizer，
    // 勾选 = visualizer_ 镜像；默认 1 环形脉冲）。
    ctx_items[ctx_n++] = {tr(i18n::StrId::CtxVisualizer), CtxAction::VisualizerMenu, true,
                          false, false, true};
    // d501：全屏位原是「停止」（d159），随播放控制条目一并撤出；「退出」（关应用）仍
    // 只在窗口模式给（d159 防误触：全屏看不到标题栏关闭键），全屏下菜单至此结束。
    if (!in.fullscreen) {
      add(nullptr, CtxAction::None, false);
      add(tr(i18n::StrId::CtxExit), CtxAction::Close, true);
    }
    ctx_lay = ctx_menu_layout(nvg_.ctx(), theme_, popup_area, ctx_items, ctx_n,
                              ctx_anchor_x_, ctx_anchor_y_);
    ctx_hover = ctx_lay.item_at(in.mx, in.my);

    // —— d438：二级子菜单构造/布局/展开收起 ——
    // 父条目身份 = CtxAction（ctx_sub_parent_），子条目表按父条目每帧重建。
    // 相对旧实现的三处关键修正：
    //   1. 顶对齐 + 横向翻转：子面板顶 = 父条目顶；右缘放不下翻到左侧
    //      （ctx_submenu_layout，可用区 = 窗口 ∩ 显示器工作区）。
    //   2. 保活走廊：父/子面板之间的间隙与纵向包络（ctx_submenu_bridge_hit）
    //      经过时不收起 —— 2px 间隙/分隔线/内边距不再把子菜单误关。
    //   3. 同帧切换：hover 到另一个父条目立即换内容并重排（旧实现要等下一帧）。
    auto build_sub_items = [&](CtxAction parent) {
      int sn = 0;
      if (parent == CtxAction::DecodeMenu) {
        // d353：解码四档（勾选 = hwdec_mode_ 镜像；与 GstPlayer 的模式表一一对应）
        // ★d432：挂起档 = 未勾选 + 后缀「（下次生效）」；只可能命中一档，
        //   故单个缓冲 ctx_decode_item_label_ 足够（每帧重建、同帧使用）。
        auto decode_label = [&](i18n::StrId id, int mode) -> const char* {
          if (pending_hwdec_ == mode && pending_hwdec_ != hwdec_mode_) {
            ctx_decode_item_label_ =
                std::string(tr(id)) + tr(i18n::StrId::CtxDecodeNextCast);
            return ctx_decode_item_label_.c_str();
          }
          return tr(id);
        };
        sub_items[sn++] = {decode_label(i18n::StrId::CtxDecodeSw, 0),
                           CtxAction::DecodeSw, true, true, hwdec_mode_ == 0};
        sub_items[sn++] = {decode_label(i18n::StrId::CtxDecodeAuto, 1),
                           CtxAction::DecodeAuto, true, true, hwdec_mode_ == 1};
        sub_items[sn++] = {decode_label(i18n::StrId::CtxDecodeNvdec, 2),
                           CtxAction::DecodeNvdec, true, true, hwdec_mode_ == 2};
        sub_items[sn++] = {decode_label(i18n::StrId::CtxDecodeDxva2, 3),
                           CtxAction::DecodeDxva2, true, true, hwdec_mode_ == 3};
      } else if (parent == CtxAction::WindowZoomMenu) {
        sub_items[sn++] = {"50%", CtxAction::Zoom50, true, true, zoom_pct_ == 50};
        sub_items[sn++] = {"100%", CtxAction::Zoom100, true, true, zoom_pct_ == 100};
        sub_items[sn++] = {"150%", CtxAction::Zoom150, true, true, zoom_pct_ == 150};
        sub_items[sn++] = {"200%", CtxAction::Zoom200, true, true, zoom_pct_ == 200};
        // v0.6.1 d354：上限 300% → 500%，新增三档（与数字键 1–7 同步）。
        sub_items[sn++] = {"300%", CtxAction::Zoom300, true, true, zoom_pct_ == 300};
        sub_items[sn++] = {"400%", CtxAction::Zoom400, true, true, zoom_pct_ == 400};
        sub_items[sn++] = {"500%", CtxAction::Zoom500, true, true, zoom_pct_ == 500};
      } else if (parent == CtxAction::VideoZoomMenu) {
        // 右键菜单「画面缩放」七档（勾选 = vzoom_pct_ 镜像；档位表与「窗口大小」
        // 子菜单一致 50/100/150/200/300/400/500，语义 = 画面相对窗口的缩放）。
        sub_items[sn++] = {"50%", CtxAction::VZoom50, true, true, vzoom_pct_ == 50};
        sub_items[sn++] = {"100%", CtxAction::VZoom100, true, true, vzoom_pct_ == 100};
        sub_items[sn++] = {"150%", CtxAction::VZoom150, true, true, vzoom_pct_ == 150};
        sub_items[sn++] = {"200%", CtxAction::VZoom200, true, true, vzoom_pct_ == 200};
        sub_items[sn++] = {"300%", CtxAction::VZoom300, true, true, vzoom_pct_ == 300};
        sub_items[sn++] = {"400%", CtxAction::VZoom400, true, true, vzoom_pct_ == 400};
        sub_items[sn++] = {"500%", CtxAction::VZoom500, true, true, vzoom_pct_ == 500};
      } else if (parent == CtxAction::FitModeMenu) {
        // d426：画面填充四档（勾选 = fit_mode_ 镜像；真值 = player.fit_mode
        // 持久偏好。激活 post FitMode 意图 → 主线程落盘 + 下发播放器）。
        sub_items[sn++] = {tr(i18n::StrId::FitModeAuto), CtxAction::FitModeAuto, true,
                           true, fit_mode_ == 0};
        sub_items[sn++] = {tr(i18n::StrId::FitModeCover), CtxAction::FitModeCover, true,
                           true, fit_mode_ == 1};
        sub_items[sn++] = {tr(i18n::StrId::FitModeContain), CtxAction::FitModeContain,
                           true, true, fit_mode_ == 2};
        sub_items[sn++] = {tr(i18n::StrId::FitModeStretch), CtxAction::FitModeStretch,
                           true, true, fit_mode_ == 3};
      } else if (parent == CtxAction::VisualizerMenu) {
        // d610：音频波纹（关闭 + 六型；勾选 = visualizer_ 镜像，真值 player.visualizer）
        const int vt = visualizer_.load(std::memory_order_acquire);
        sub_items[sn++] = {tr(i18n::StrId::VizOff), CtxAction::VizOff, true, true, vt == 0};
        sub_items[sn++] = {tr(i18n::StrId::VizRings), CtxAction::VizRings, true, true, vt == 1};
        sub_items[sn++] = {tr(i18n::StrId::VizBars), CtxAction::VizBars, true, true, vt == 2};
        sub_items[sn++] = {tr(i18n::StrId::VizPulse), CtxAction::VizPulse, true, true, vt == 3};
        sub_items[sn++] = {tr(i18n::StrId::VizDots), CtxAction::VizDots, true, true, vt == 4};
        sub_items[sn++] = {tr(i18n::StrId::VizRipple), CtxAction::VizRipple, true, true, vt == 5};
        sub_items[sn++] = {tr(i18n::StrId::VizGlow), CtxAction::VizGlow, true, true, vt == 6};
      }
      sub_n = sn;
    };

    ctx_sub_hover_ = -1;
    if (ctx_sub_open_) {
      // 父条目仍存在才维持展开；否则（菜单重建/会话变化）收起
      for (int i = 0; i < ctx_n; ++i)
        if (ctx_items[i].action == ctx_sub_parent_) {
          sub_parent_idx = i;
          break;
        }
      if (sub_parent_idx < 0) close_ctx_sub();
    }
    // hover 到父条目 → 展开；已在别的父条目上 → 同帧切换内容
    if (ctx_hover >= 0 && ctx_items[ctx_hover].enabled &&
        ctx_is_submenu_parent(ctx_items[ctx_hover].action)) {
      const CtxAction act = ctx_items[ctx_hover].action;
      if (!ctx_sub_open_ || ctx_sub_parent_ != act) {
        ctx_sub_open_ = true;
        ctx_sub_parent_ = act;
        ctx_sub_press_ = -1;
        ctx_sub_lprev_ = in.down;  // 触发展开的这次按压不算子条目按压
        force_dirty_.store(true, std::memory_order_release);
      }
      sub_parent_idx = ctx_hover;
    }
    if (ctx_sub_open_ && sub_parent_idx >= 0) {
      build_sub_items(ctx_items[sub_parent_idx].action);
      sub_lay = ctx_submenu_layout(nvg_.ctx(), theme_, popup_area, sub_items, sub_n,
                                   ctx_lay, sub_parent_idx, &sub_left);
      ctx_sub_hover_ = sub_lay.item_at(in.mx, in.my);
      in_sub = sub_lay.contains(in.mx, in.my);
      // 保活：子面板内 / 父子之间的走廊 / 父条目上 / 父面板空白（分隔线、内边距）
      const bool keep = in_sub ||
                        ctx_submenu_bridge_hit(ctx_lay, sub_lay, sub_parent_idx, in.mx,
                                               in.my) ||
                        ctx_hover == sub_parent_idx ||
                        (ctx_hover < 0 && ctx_lay.contains(in.mx, in.my));
      if (!keep) {
        close_ctx_sub();
        sub_parent_idx = -1;
        in_sub = false;
        ctx_sub_hover_ = -1;
      }
    }
    // 子面板是更上层：指针在其内时主菜单不得把命中算到下面那层
    if (ctx_sub_open_ && in_sub) ctx_hover = -1;
  }

  // —— d169：倍速档位弹层几何（开着的帧才需要；命中与绘制共用同一份）——
  if (speed_open_ && !snap.has_session) speed_open_ = false;  // 会话结束即收弹层
  SpeedMenuLayout speed_lay;
  int speed_hover = -1;
  if (speed_open_) {
    const DmgRect& sb = R.bar_btn[kBtnSpeed];
    speed_lay = speed_menu_layout(nvg_.ctx(), theme_, (float)w, (float)h,
                                  (float)sb.x + sb.w * 0.5f, (float)h - theme_.layout.botBarH);
    speed_hover = speed_menu_item_at(speed_lay, in.mx, in.my);
    R.speed_menu = DmgRect{(int)speed_lay.x, (int)speed_lay.y, (int)speed_lay.w,
                           (int)speed_lay.h};
  }

  // —— d182：皮肤弹层几何（开着的帧才需要；命中与绘制共用同一份）——
  if (skin_open_ && skin_names_.empty()) skin_open_ = false;
  SkinMenuLayout skin_lay;
  int skin_hover = -1;
  if (skin_open_) {
    float ax, ay;
    if (skin_at_cursor_) {
      ax = skin_ax_;
      ay = skin_ay_;
    } else {
      const SkinBtnGeom sb = skin_button_geom(theme_, (float)w);
      ax = sb.x;
      ay = sb.h;
    }
    skin_lay = skin_menu_layout(nvg_.ctx(), theme_, (float)w, (float)h, ax, ay, skin_names_);
    skin_hover = skin_menu_item_at(skin_lay, in.mx, in.my);
    R.skin_menu = DmgRect{(int)skin_lay.x, (int)skin_lay.y, (int)skin_lay.w, (int)skin_lay.h};
  }

  // 中键：静音切换（与点音量图标同义）。★v0.6.1 d355 放开到全窗口——原实现只在
  // 音量滑杆热区（bh.vol）生效，底栏淡出时热区不存在，用户实测「中键未实现静音」；
  // F1 帮助写的也是「鼠标中键」无区域限定。弹层/菜单/帮助开着时不抢（让位给
  // 各自的点击语义）；无会话也可用（音量/静音 = 窗口类控件，恒可用）。
  if (in.down_middle && !mid_prev_) {
    const bool popup = ctx_open_ || ctx_sub_open_ || speed_open_ || skin_open_ || help_open_;
    if (!popup) channel_.post_intent({UiIntent::Kind::Mute, 0, !snap.muted});
  }
  mid_prev_ = in.down_middle;

  // （d68）空白处单/双击与拖动判定已上移到 frame() 前段的统一指针三态机
  // （跳帧闸门之前，边沿零丢失）；按钮点击仍由 button_hit 归属锁定式触发。

  // —— d45：菜单内左键交互（标准菜单语义：同条目按下+弹起才激活；
  //     点菜单外/划出条目再松手 = 只关菜单不动作）——
  if (ctx_open_) {
    auto ctx_activate = [&](int idx) {
      // 禁用条目：不动作，只收菜单（标准菜单语义；d501 撤播放控制后当前无禁用项，
      // 语义保留给未来条目）
      if (!ctx_items[idx].enabled) return;
      switch (ctx_items[idx].action) {
        case CtxAction::ToggleFullscreen:
          channel_.post_intent({UiIntent::Kind::ToggleFullscreen});
          break;
        case CtxAction::Pip: channel_.post_intent({UiIntent::Kind::Pip}); break;
        case CtxAction::Skin:  // d182：右键入口打开皮肤弹层（锚在光标）
          skin_open_ = true;
          skin_at_cursor_ = true;
          skin_ax_ = ctx_anchor_x_;
          skin_ay_ = ctx_anchor_y_;
          skin_press_ = -1;
          skin_lprev_ = false;
          force_dirty_.store(true, std::memory_order_release);
          break;
        // d146：勾选在渲染线程即时生效（本帧反馈）；同时回投主线程落盘（R1）。
        // force_dirty_：徽章整列出现/消失 + 包络并集失效兜底，全窗刷新最稳（低频事件）。
        case CtxAction::ShowMediaInfo:
          show_info_ = !show_info_;
          force_dirty_.store(true, std::memory_order_release);
          channel_.post_intent({UiIntent::Kind::UiPrefChanged, 0.0, show_info_,
                                UiIntent::DragRegion::None,
                                (int)UiIntent::UiPref::ShowInfo});
          break;
        case CtxAction::CastAutoFullscreen:
          cast_auto_fs_ = !cast_auto_fs_;
          channel_.post_intent({UiIntent::Kind::UiPrefChanged, 0.0, cast_auto_fs_,
                                UiIntent::DragRegion::None,
                                (int)UiIntent::UiPref::CastAutoFullscreen});
          break;
        // v0.6.1 d342：窗口置顶 —— 照 CastAutoFullscreen 模式：渲染线程即时翻转
        // 勾选（本帧反馈），主线程 UiPrefChanged 分支执行 set_floating + 落盘 +
        // set_always_on_top 回推（托盘/快捷键入口不经此处，只回推真值）。
        case CtxAction::AlwaysOnTop:
          always_on_top_ = !always_on_top_;
          channel_.post_intent({UiIntent::Kind::UiPrefChanged, 0.0, always_on_top_,
                                UiIntent::DragRegion::None,
                                (int)UiIntent::UiPref::AlwaysOnTop});
          break;
        // v0.6.1 d353：解码选择移入二级子菜单（原 d352 二值 DecodeToggle 分支
        // 废弃；DecodeSw/Auto/Nvdec/Dxva2 在子菜单交互块分发）。
        // v0.6.1 d346：窗口缩放四档 —— 勾选态不在渲染线程翻转（档位真值在主线程
        // zoom_pct，守卫可能拒绝应用），post 意图由主线程执行并经 set_zoom 回推。
        // d347：Zoom50–200 四档收进子菜单，激活逻辑移至下方子菜单交互块（主菜单
        // 已无这四条，此处不再分发）。
        case CtxAction::Close: channel_.post_intent({UiIntent::Kind::Close}); break;
        default: break;  // d347：WindowZoomMenu（父条目无动作，展开走 hover）/ Zoom* 在子菜单块
      }
    };
    if (in.down && !ctx_lprev_) {
      ctx_press_ = ctx_hover;                       // 按下：锁定条目（菜单外 -1）
    } else if (!in.down && ctx_lprev_) {
      // d349：同条目按下+弹起且该条目是子菜单父条目 → 保持菜单与子菜单展开
      //（Windows 惯例：点击父级不关闭、不动作，展开由 hover 逻辑管理）。
      // 其余情况照旧：激活命中条目并收菜单；弹起在子面板内豁免收主菜单。
      const bool on_sub_parent =
          ctx_press_ >= 0 && ctx_press_ == ctx_hover && ctx_press_ < ctx_n &&
          ctx_is_submenu_parent(ctx_items[ctx_press_].action);
      if (on_sub_parent) {
        // 仅确保子菜单展开（hover 已展开过；此处兜底直点场景）
        force_dirty_.store(true, std::memory_order_release);
      } else {
        if (ctx_press_ >= 0 && ctx_hover == ctx_press_) ctx_activate(ctx_press_);
        // d347：弹起点在子面板内时不收主菜单——这次弹起属于子菜单交互
        //（子菜单自己的按下/弹起逻辑处理）；否则照旧收主菜单（连带子菜单）。
        if (!in_sub) {
          ctx_open_ = false;                        // 任何左键弹起都收菜单
          close_ctx_sub();
        }
        force_dirty_.store(true, std::memory_order_release);
      }
    }
    ctx_lprev_ = in.down;
  }

  // —— v0.6.1 d347：子菜单左键交互（标准菜单语义：同条目按下+弹起才激活；
  //     点子面板外 = 只收子菜单）。必须排在主菜单交互之后：激活路径会收掉
  //     ctx_open_，主菜单 if(ctx_open_) 块本帧已执行完毕互不影响。 ——
  if (ctx_sub_open_) {
    if (in.down && !ctx_sub_lprev_) {
      ctx_sub_press_ = ctx_sub_hover_;              // 按下：锁定子条目
    } else if (!in.down && ctx_sub_lprev_) {
      if (ctx_sub_press_ >= 0 && ctx_sub_hover_ == ctx_sub_press_ &&
          sub_items[ctx_sub_press_].enabled) {
        // 激活子条目（Zoom50–200 → post 意图，主线程 set_zoom 执行；
        // d353 Decode* → post DecodeMode 意图，主线程 set_hwdec_mode 执行）
        // + 收全部菜单
        switch (sub_items[ctx_sub_press_].action) {
          case CtxAction::Zoom50:
            channel_.post_intent({UiIntent::Kind::WindowZoom, 50.0});
            break;
          case CtxAction::Zoom100:
            channel_.post_intent({UiIntent::Kind::WindowZoom, 100.0});
            break;
          case CtxAction::Zoom150:
            channel_.post_intent({UiIntent::Kind::WindowZoom, 150.0});
            break;
          case CtxAction::Zoom200:
            channel_.post_intent({UiIntent::Kind::WindowZoom, 200.0});
            break;
          // v0.6.1 d354：500% 扩展三档
          case CtxAction::Zoom300:
            channel_.post_intent({UiIntent::Kind::WindowZoom, 300.0});
            break;
          case CtxAction::Zoom400:
            channel_.post_intent({UiIntent::Kind::WindowZoom, 400.0});
            break;
          case CtxAction::Zoom500:
            channel_.post_intent({UiIntent::Kind::WindowZoom, 500.0});
            break;
          // 右键菜单「画面缩放」七档：post VideoZoom 意图（value = 百分比），
          // 主线程 set_video_zoom 执行（clamp 50–500 → 后端 zoom → OSD kind6），
          // 勾选经 set_video_zoom → render.set_video_zoom_pct 回推后自然对齐。
          case CtxAction::VZoom50:
            channel_.post_intent({UiIntent::Kind::VideoZoom, 50.0});
            break;
          case CtxAction::VZoom100:
            channel_.post_intent({UiIntent::Kind::VideoZoom, 100.0});
            break;
          case CtxAction::VZoom150:
            channel_.post_intent({UiIntent::Kind::VideoZoom, 150.0});
            break;
          case CtxAction::VZoom200:
            channel_.post_intent({UiIntent::Kind::VideoZoom, 200.0});
            break;
          case CtxAction::VZoom300:
            channel_.post_intent({UiIntent::Kind::VideoZoom, 300.0});
            break;
          case CtxAction::VZoom400:
            channel_.post_intent({UiIntent::Kind::VideoZoom, 400.0});
            break;
          case CtxAction::VZoom500:
            channel_.post_intent({UiIntent::Kind::VideoZoom, 500.0});
            break;
          // ★d432：只投意图，不本地翻转勾选 —— 勾选真值由播放器回读（AirPlay
          //   会话中可能只挂起、当前档不变；主线程的 OSD 也会据此分流）。
          case CtxAction::DecodeSw:
            channel_.post_intent({UiIntent::Kind::DecodeMode, 0.0});
            break;
          case CtxAction::DecodeAuto:
            channel_.post_intent({UiIntent::Kind::DecodeMode, 1.0});
            break;
          case CtxAction::DecodeNvdec:
            channel_.post_intent({UiIntent::Kind::DecodeMode, 2.0});
            break;
          case CtxAction::DecodeDxva2:
            channel_.post_intent({UiIntent::Kind::DecodeMode, 3.0});
            break;
          // d426：画面填充四档 —— 渲染线程本地翻转勾选镜像（本帧反馈）+ post
          // FitMode 意图（value = 模式号），主线程落盘 player.fit_mode + 下发
          // 播放器 + OSD kind7，再经 set_fit_mode 回推（幂等对齐）。
          case CtxAction::FitModeAuto:
            fit_mode_ = 0;
            channel_.post_intent({UiIntent::Kind::FitMode, 0.0});
            break;
          case CtxAction::FitModeCover:
            fit_mode_ = 1;
            channel_.post_intent({UiIntent::Kind::FitMode, 1.0});
            break;
          case CtxAction::FitModeContain:
            fit_mode_ = 2;
            channel_.post_intent({UiIntent::Kind::FitMode, 2.0});
            break;
          case CtxAction::FitModeStretch:
            fit_mode_ = 3;
            channel_.post_intent({UiIntent::Kind::FitMode, 3.0});
            break;
          // d610：音频波纹（本帧翻转勾选镜像 + post Visualizer 意图；主线程落盘）
          case CtxAction::VizOff:
            visualizer_ = 0;
            channel_.post_intent({UiIntent::Kind::Visualizer, 0.0});
            break;
          case CtxAction::VizRings:
            visualizer_ = 1;
            channel_.post_intent({UiIntent::Kind::Visualizer, 1.0});
            break;
          case CtxAction::VizBars:
            visualizer_ = 2;
            channel_.post_intent({UiIntent::Kind::Visualizer, 2.0});
            break;
          case CtxAction::VizPulse:
            visualizer_ = 3;
            channel_.post_intent({UiIntent::Kind::Visualizer, 3.0});
            break;
          case CtxAction::VizDots:
            visualizer_ = 4;
            channel_.post_intent({UiIntent::Kind::Visualizer, 4.0});
            break;
          case CtxAction::VizRipple:
            visualizer_ = 5;
            channel_.post_intent({UiIntent::Kind::Visualizer, 5.0});
            break;
          case CtxAction::VizGlow:
            visualizer_ = 6;
            channel_.post_intent({UiIntent::Kind::Visualizer, 6.0});
            break;
          // d421：LanguageZh/En 激活分支已随右键语言子菜单撤除——语言切换只走
          // 系统托盘勾选组（main 侧 on_menu_action id 20/21 → apply_language）。
          default: break;
        }
        ctx_open_ = false;
        close_ctx_sub();
      } else {
        // d438：点父条目保持展开（hover 已展开；按住父条目再松开不得误收）；
        // 其余（含子面板空白）= 只收子菜单，主菜单保留。
        const bool parent_click = sub_parent_idx >= 0 && ctx_hover == sub_parent_idx;
        if (!parent_click) close_ctx_sub();
      }
      force_dirty_.store(true, std::memory_order_release);
    }
    ctx_sub_lprev_ = in.down;
  }

  // —— v0.6.1 d350：F1 帮助面板 —— 点击面板任意处关闭（经 ToggleHelp 意图回
  // 主线程统一翻转镜像，避免双真值）。开着时底层已被冻结（vin.down=false），
  // 这里只拦「弹起」事件；F1/ESC 关闭在主线程各自链路处理。 ——
  if (help_open_) {
    if (!in.down && help_lprev_) {
      channel_.post_intent({UiIntent::Kind::ToggleHelp});
      force_dirty_.store(true, std::memory_order_release);
    }
    help_lprev_ = in.down;
  }

  // —— v0.6.4：更新弹窗按钮（模态：底层 vin.down 已冻结，这里吃真实 in.down）——
  // 按钮状态用独立 kBtnUpdate0..2 槽；按钮语义 → UiIntent，全部由主线程执行
  //（下载/安装/跳过/打开发布页都不允许在渲染线程做 I/O）。点卡片外无动作。
  if (in.update.prompt && update_lay.btn_count > 0) {
    const UpdateButtons ub = update_dialog_buttons(in.update);
    const int upd_hit = update_dialog_button_at(update_lay, in.mx, in.my);
    for (int i = 0; i < 3; ++i) {
      const bool inside = i < ub.count && upd_hit == i;
      const BtnState st =
          button_hit(vin.btns, kBtnUpdate0 + i, inside, true, in.down, in.dt, theme_);
      if (!st.clicked) continue;
      switch (ub.kinds[i]) {
        case UpdateButtonKind::Install:
        case UpdateButtonKind::InstallRestart:
          channel_.post_intent({UiIntent::Kind::UpdateInstall});
          break;
        case UpdateButtonKind::Download:
          channel_.post_intent({UiIntent::Kind::UpdateDownload});
          break;
        case UpdateButtonKind::Later:
        case UpdateButtonKind::Close:
          channel_.post_intent({UiIntent::Kind::UpdateLater});
          break;
        case UpdateButtonKind::Skip:
          channel_.post_intent({UiIntent::Kind::UpdateSkip});
          break;
        case UpdateButtonKind::Retry:
          channel_.post_intent({UiIntent::Kind::UpdateRetry});
          break;
        case UpdateButtonKind::OpenFolder:
        case UpdateButtonKind::OpenFolderDeb:
          channel_.post_intent({UiIntent::Kind::UpdateOpenFolder});
          break;
        case UpdateButtonKind::OpenPage:
          channel_.post_intent({UiIntent::Kind::UpdateOpenPage});
          break;
        case UpdateButtonKind::None: break;
      }
    }
  }

  // —— d169：倍速弹层左键交互（标准菜单语义：同条目按下+弹起才激活；点面板外=只关）——
  if (speed_open_) {
    if (in.down && !speed_lprev_) {
      speed_press_ = speed_hover;  // 按下：锁定条目（弹层外 -1）
    } else if (!in.down && speed_lprev_) {
      if (speed_press_ >= 0 && speed_hover == speed_press_) {
        const double spd = speed_preset(speed_press_);
        channel_.post_intent({UiIntent::Kind::Speed, spd, false});
      }
      speed_open_ = false;  // 任何左键弹起都收弹层
      force_dirty_.store(true, std::memory_order_release);
    }
    speed_lprev_ = in.down;
  }

  // —— d182：皮肤弹层左键交互（同条目按下+弹起才激活；点面板外=只关）——
  if (skin_open_) {
    if (in.down && !skin_lprev_) {
      skin_press_ = skin_hover;
    } else if (!in.down && skin_lprev_) {
      if (skin_press_ >= 0 && skin_hover == skin_press_)
        channel_.post_intent({UiIntent::Kind::SkinChanged, (double)skin_press_, false});
      skin_open_ = false;
      force_dirty_.store(true, std::memory_order_release);
    }
    skin_lprev_ = in.down;
  }

  // —— 画面贴图（圆角内落地，四角保持透明）——
  // nvgImagePattern 的 w/h = "采样纹理的哪个区域"，这里给**视频矩形**（fit_math 输出）。
  //
  // ⚠️ 这里**不翻**。M1b 换 GstGL 后曾按「GL 纹理自下而上」假设写成
  // `nvgImagePattern(cy=ry+rh, h=-rh)`，2026-11-29 用带 "TOP-LEFT" 文字的定向素材
  // 实测为**上下镜像**（文字跑到画面底部）；改回默认正高度后与参考帧逐像素同向。
  // 结论：gstgl 产出的 GLMemory 纹理在 nanovg 的 v 轴约定下已是正向，任何翻转都是错的。
  // 历史教训（mpv 时代的 d18 记录同样适用）：NVG_IMAGE_FLIPY、负高度、负 cy 三种写法
  // 都会静默镜像，且很难从画面上看出（对称内容/黑边会骗人）。护栏：定向素材
  // media/marker2.mp4（左上角 "TOP-LEFT"）+ tools/gst_probe 参考帧对拍。
  // ★d581：**播放态必须始终有不透明舞台底色**，与"有没有视频帧"无关。
  // 视频分支内部本来就会铺同一层 stageBg（见下，d128）；但那条路径的门是
  // `have_src`（拿到纹理）。声音投送（AirPlay 纯音频 ct=2 / 只有音频轨的会话）里
  // picture_ready 已经是真、会话在播，却**永远没有视频帧** ⇒ 舞台区域一个像素都没画。
  // 本应用是每像素 alpha 的半透明自绘窗（帧首 glClearColor(0,0,0,0)），
  // 未绘制的像素 alpha=0 ⇒ 渲染区直接"消失"、透出桌面（真机 11:58 纯音频会话实测）。
  // 这里只补"没有纹理"那条路径，避免与视频分支重复铺一层。
  if (has_picture && !(have_src && pic_w_ > 0 && pic_h_ > 0)) {
    nvgBeginPath(nvg_.ctx());
    if (frame_rad > 0.5f)
      nvgRoundedRect(nvg_.ctx(), 0, 0, (float)w, (float)h, frame_rad);
    else
      nvgRect(nvg_.ctx(), 0, 0, (float)w, (float)h);
    nvgFillColor(nvg_.ctx(), theme_.stageBg);
    nvgFill(nvg_.ctx());

    // d610：纯音频会话（有画面但永远没有视频纹理）→ 在舞台层画音频波纹。
    // 有视频纹理的会话走下面的视频分支，不会经过这里；类型 0 = 用户显式关闭。
    // ★d623：画中画（pip_mode_）由 2161 的 PiP 分支负责（那里会盖掉整窗内容），
    //   此处跳过，避免同一帧画两遍。
    if (!pip_mode_) draw_viz();
  }

  if (have_src && pic_w_ > 0 && pic_h_ > 0) {
    // d128：先铺一层**不透明舞台底色**，再叠视频纹理。
    // 为什么必须有这层：纹理是"整窗铺开一张图"，而旧内核只填**视频矩形** ——
    // letterbox 的竖边/黑边按定义不画 ⇒ 那些像素 alpha=0；本应用是半透明自绘窗，
    // 不铺底就直接透出桌面（真机实测：窗口左右两条露出壁纸）。
    // 待机态本来就有这层（empty_state.cpp 用 stageBg 铺满整窗），有画面时漏了。
    // 用 stageBg 而非纯黑：舞台底色就是"此处本应是画面"的那块面，与空态保持一致。
    // 也顺带兜住 SW 上传失败/尺寸不匹配：留透明会透桌面，留底色至少是块干净的面。
    nvgBeginPath(nvg_.ctx());
    if (frame_rad > 0.5f)
      nvgRoundedRect(nvg_.ctx(), 0, 0, (float)w, (float)h, frame_rad);
    else
      nvgRect(nvg_.ctx(), 0, 0, (float)w, (float)h);
    nvgFillColor(nvg_.ctx(), theme_.stageBg);
    nvgFill(nvg_.ctx());

    // d193：纸白等皮肤的视频区是"内嵌浮卡"——画面收进内缩一圈的圆角卡（stageInset），
    // 卡外露 stageBg 底色 + stageBorder 描边；inset=0 时行为与旧版一致（画面铺满整窗）。
    // d209：视频区**不再做四边内缩**。`stageInset`（内嵌浮卡）会在四个方向都留出舞台底色，
    // 违反"至少两个方向满屏"的硬性要求（用户实测全屏时四边皆不满）。这里强制 inset=0：
    //   · cover ⇒ 四边满；contain ⇒ letterbox 只占一条轴，另一条轴满 —— 恒 ≥2 边满。
    // 留边底色由 skin stageBg（d197）负责，视觉上仍是"电影条"。
    const float inset = 0.0f;
    (void)theme_.layout.stageInset;  // 保留 token（未来若做"按轴内缩"再启用）
    const bool inset_stage = inset > 0.5f;
    const float vx = inset_stage ? inset : 0.0f;
    const float vy = inset_stage ? inset : stage_top;  // d214：跳过标题栏区域
    const float vw = (float)w - 2.0f * vx;
    const float vh = (float)stage_h - 2.0f * (vy - stage_top);
    const float vrad = inset_stage ? (theme_.layout.stageRadius > 0.5f
                                          ? theme_.layout.stageRadius
                                          : frame_rad)
                                   : frame_rad;

    nvgBeginPath(nvg_.ctx());
    // 标题栏可见时，视频顶边是直线（与顶栏相接），只圆下面两角；隐藏时才四角全圆。
    if (vrad > 0.5f)
      nvgRoundedRectVarying(nvg_.ctx(), vx, vy, vw, vh, topbar_shown ? 0.f : vrad, topbar_shown ? 0.f : vrad,
                            vrad, vrad);
    else
      nvgRect(nvg_.ctx(), vx, vy, vw, vh);
    // 采样矩形 = fit_math 算出的目标矩形（可能超出舞台：cover 的超出部分由路径裁掉）。
    // 正高度（默认 pattern）：gstgl 纹理已是 nanovg 所需朝向（2026-11-29 定向素材实测）。
    const float rx = video_x_;
    const float ry = stage_top + video_y_;
    const float rw = video_w_;
    const float rh = video_h_;
    if (rw > 0.5f && rh > 0.5f) {
      if (dbg_video_map_) {
        static float lw = -1, lh = -1, lrw = -1, lrh = -1;
        static int lfw = -1, lfh = -1, lvw = -1, lvh = -1;
        if (lw != w || lh != stage_h || lrw != rw || lrh != rh || lfw != fb_w || lfh != fb_h ||
            lvw != pic_w_ || lvh != pic_h_) {
          lw = (float)w; lh = (float)stage_h; lrw = rw; lrh = rh;
          lfw = fb_w; lfh = fb_h; lvw = pic_w_; lvh = pic_h_;
          FR_LOG_INFO("[GST] 贴图映射 logical={}x{} stage_h={} fb={}x{} px_ratio={:.2f} tex={} rect=({:.1f},{:.1f},{:.1f},{:.1f})",
                      w, h, stage_h, fb_w, fb_h, px_ratio, pic_tex_, rx, ry, rw, rh);
        }
      }
      // ★d557：只画「视频矩形 ∩ 舞台」这块。cover/zoom 时视频矩形会超出舞台，
      // 而 GstGL 纹理的 WRAP 是 GL 默认的 GL_REPEAT —— 超出 [0,1] 的 UV 会把纹理
      // 再糊一遍，真机表现就是「画面外的上下/左右条带依旧有颜色」（AirPlay 1080p
      // 镜像实测：顶条、底条各糊出一条压缩过的画面）。贴图案坐标系锚在视频矩形，
      // 采样范围由 scissor 与舞台路径同时约束。
      const float ix0 = std::max(vx, rx);
      const float iy0 = std::max(vy, ry);
      const float ix1 = std::min(vx + vw, rx + rw);
      const float iy1 = std::min(vy + vh, ry + rh);
      if (ix1 > ix0 + 0.5f && iy1 > iy0 + 0.5f) {
        nvgSave(nvg_.ctx());
        nvgIntersectScissor(nvg_.ctx(), ix0, iy0, ix1 - ix0, iy1 - iy0);
        nvgFillPaint(nvg_.ctx(), nvgImagePattern(nvg_.ctx(), rx, ry, rw, rh, 0, pic_img_, 1.0f));
        nvgFill(nvg_.ctx());
        nvgRestore(nvg_.ctx());
      }
    }

    if (inset_stage && theme_.stageBorder.a > 0.003f && theme_.layout.borderWidth > 0.01f) {
      nvgBeginPath(nvg_.ctx());
      if (vrad > 0.5f)
        nvgRoundedRect(nvg_.ctx(), vx, vy, vw, vh, vrad);
      else
        nvgRect(nvg_.ctx(), vx, vy, vw, vh);
      nvgStrokeColor(nvg_.ctx(), theme_.stageBorder);
      nvgStrokeWidth(nvg_.ctx(), theme_.layout.borderWidth);  // d198：宽度统一走 token
      nvgStroke(nvg_.ctx());
    }
  }

  // 本帧视频层画完 → 归还样本，GstGL 的 buffer pool 立刻可复用
  // （不还就会卡住上游，appsrc/解码线程在 frame_in_use_ 上等 40ms 后丢帧）。
  if (frame_in_use_) {
    player_.release_frame();
    frame_in_use_ = false;
  }

  // —— UI 叠加 ——
  ViewCallbacks cb = make_intent_callbacks(channel_);
  // d169：倍速按钮点击 → 切换档位弹层（纯渲染线程本地状态，不绕主线程；与右键菜单互斥）
  cb.on_speed = [this] {
    speed_open_ = !speed_open_;
    if (speed_open_) {
      ctx_open_ = false;
      close_ctx_sub();  // d347：互斥连带
    }
    speed_press_ = -1;
    speed_lprev_ = false;
    force_dirty_.store(true, std::memory_order_release);
    wake();
  };
  // d182：顶栏皮肤按钮点击 → 切换皮肤弹层（锚在按钮下方）
  cb.on_skin = [this] {
    skin_open_ = !skin_open_;
    if (skin_open_) {
      ctx_open_ = false;
      close_ctx_sub();  // d347：互斥连带
      speed_open_ = false;
      skin_at_cursor_ = false;
    }
    skin_press_ = -1;
    skin_lprev_ = false;
    force_dirty_.store(true, std::memory_order_release);
    wake();
  };
  // ★d625：音频/视频判定 == 是否该显示波纹（用户定则：同一条件，不另立真值）。
  //   没有视频纹理但会话在播 ⇒ 纯音频（画波纹、徽章「AirPlay 音频」）；
  //   有视频纹理 ⇒ 视频（不画波纹、徽章「AirPlay 视频」）。
  const bool audio_only_now = has_picture && !(have_src && pic_w_ > 0 && pic_h_ > 0);
  in.audio_only = audio_only_now;
  vin.audio_only = audio_only_now;  // vin 是 in 的副本（1414），绘制用 vin

  if (pip_mode_) {
    // 画中画：有画面时只有画面；待机态给小窗专用缩小版内容（底色 + 设备名 + 等待投屏）
    // ★d623：纯音频会话（has_picture 但无视频纹理）改画波纹 —— 待机小窗会盖掉它。
    if (!have_src) {
      if (has_picture)
        draw_viz();
      else
        draw_standby_mini(nvg_.ctx(), theme_, (float)w, (float)h, friendly_name_.c_str(), clip);
    }
  } else if (has_picture) {
    draw_player_view(nvg_.ctx(), theme_, (float)w, (float)h, snap, vin, cb, thumb_img, clip,
                     &geom_now);
  } else {
    draw_empty_state(nvg_.ctx(), theme_, (float)w, (float)h, friendly_name_.c_str(), snap, vin,
                     cb, clip);
  }

  // —— 媒体信息整包：2Hz 一次（d310 提出门控：标题栏硬/软解徽章无开关，有会话即查；
  // 三合一与旧视频帧率徽章共用同一次查询，d45）——
  if (!pip_mode_ && (show_info_ || show_video_fps_ || snap.has_session) &&
      now - media_at_ > 0.5) {
    media_at_ = now;
    const VideoStats st = player_.video_stats();
    media_.vfps = st.fps;
    media_.w = st.w;
    media_.h = st.h;
    media_.vbr = st.video_br > 0 ? st.video_br : st.bitrate;  // 视频码率优先退总码率
    media_.abr = st.audio_br;
    media_.asr = st.audio_sr;
    media_.ach = st.audio_ch;
    media_.vcodec = st.video_codec;
    media_.acodec = st.audio_codec;
    media_.hwname = st.hwdec_name;
    // ★d432：解码勾选真值改由帧顶部 active_hwdec_mode + hwdec-current("no")
    // 回读，此处只更新徽章数据源（原「非 no 无法区分后端」的猜测已废弃）。
    // d569：数据刷新后同步重建徽章文本（2Hz，绘制段不再每帧拼字符串）。
    if (show_info_) rebuild_info_rows();
  }

  // —— d44/d45 → d146 R5 常驻徽章（叠在视频/舞台左上角，画中画小窗不画）——
  // 三合一（show_info_）：每行一条独立胶囊纵向堆叠（d149 用户改稿），fps 条恒在
  // 最前（video|ui 英文标签）、视频条（分辨率/编码/码率/硬解软解）、音频条
  //（无音频流整条隐藏）。
  // 旧诊断路径（show_fps_/show_video_fps_，settings.json 直开、无菜单项）保留。
  if (!pip_mode_ && (show_info_ || show_fps_ || show_video_fps_)) {
    const auto& L = theme_.layout;
    // UI 帧率：相邻两次**出帧**的间隔 EMA（d46 起跳帧与徽章共存，此值即真实出帧率）。
    // d47：平滑权重按**时间常数**而非帧数 —— 原固定 α=0.1 在按需渲染下失真：
    // 静默期出帧只剩 2s 心跳，每帧只挪 10%，60fps 读数要 80 秒才降到真实值
    //（用户实测「为什么UI帧率下降的这么慢」）。改为 w=1-e^(-span/τ)：
    // 高频帧（span 16ms）≈0.05 与原手感一致，低频帧（span 2s）≈0.999 一步到位，
    // 收敛速度恒定 ~τ 秒，与出帧率无关。
    // d62：徽章自身触发的帧（唯一归因 = 徽章内容变化）不喂 EMA、不推进分母
    // —— 展示成本不得污染被展示的指标。否则徽章帧自己制造自己的样本：
    // 每次读数变化 → 出帧 → 出帧又制造新样本 → 读数被钉死在展示帧率上。
    if (dmg_reasons != (1u << 10)) {
      if (fps_last_draw_ > 0) {
        const double span = now - fps_last_draw_;
        if (span > 0.0005) {
          const double fps = 1.0 / span;
          constexpr double kTau = 0.3;  // 平滑时间常数（秒）：读数稳定 vs 跟随速度的折中
          const double wgt = 1.0 - std::exp(-span / kTau);
          fps_ema_ = fps_ema_ > 0 ? fps_ema_ * (1.0 - wgt) + fps * wgt : fps;
        }
      }
      fps_last_draw_ = now;
    }
    // 媒体信息整包查询已提出门控（d310：见上方独立段，标题栏徽章共用 media_）
    const float px = L.badgeOriginX;
    const float py = in.fullscreen ? L.badgeOriginYFs : L.topBarH + L.badgeOriginYWin;
    float yy = py;
    auto badge = [&](const char* s) {
      const float bw = text_width_cached(nvg_.ctx(), L.badgeFont, s) + L.badgePadX * 2;
      const float bh = L.badgeFont + L.badgePadY * 2;
      rounded_rect(nvg_.ctx(), px, yy, bw, bh, L.badgeRadius, theme_.badgeBg);
      text(nvg_.ctx(), theme_, px + L.badgePadX, yy + bh * 0.5f, L.badgeFont,
           theme_.badgeText, s);
      yy += bh + L.badgeRowGap;
    };
    if (show_info_) {
      // d569：r2/r3 走 2Hz 缓存（重建见 rebuild_info_rows），只有 r1 含实时 UI fps、
      // 必须每帧重建 —— 仍是栈缓冲，零堆分配。
      if (info_rows_cached_ == 0 || info_lang_cached_ != static_cast<int>(i18n::lang()))
        rebuild_info_rows();
      char r1[64];
      const char* rows[3] = {r1, info_r2_, info_r3_};
      int rows_n = 1;
      char v[24] = "--";
      if (media_.vfps > 0) snprintf(v, sizeof(v), "%.1f", media_.vfps);
      char u[24] = "--";
      if (fps_ema_ >= 10.f)
        snprintf(u, sizeof(u), "%.0f", fps_ema_);
      else if (fps_ema_ > 0)
        snprintf(u, sizeof(u), "%.1f", fps_ema_);
      snprintf(r1, sizeof(r1), "video %s|ui %s", v, u);
      if (info_rows_cached_ >= 2) rows_n = 2;
      if (info_rows_cached_ >= 3) rows_n = 3;
      for (int i = 0; i < rows_n; ++i) badge(rows[i]);
    } else {
      // 旧诊断路径：逐条胶囊（视频帧率 / UI 帧率），格式与 v0.4.0 一致
      char buf[48];
      if (show_video_fps_) {
        if (media_.vfps > 0) {
          char nb[32];
          snprintf(nb, sizeof(nb), "%.1f", media_.vfps);
          badge(i18n::trf(i18n::StrId::BadgeVideoFpsFmt, {nb}).c_str());  // d362
        } else {
          badge(tr(i18n::StrId::BadgeVideoFpsNone));  // d362
        }
      }
      if (show_fps_) {
        // d47：按需渲染下静默期真实出帧 ~0.5fps（2s 心跳），整数格式会显示成
        // "0 fps" 像坏了 —— 读数 <10 时用一位小数，如实呈现。
        if (fps_ema_ >= 10.f)
          snprintf(buf, sizeof(buf), "UI %.0f fps", fps_ema_);
        else
          snprintf(buf, sizeof(buf), "UI %.1f fps", fps_ema_ > 0 ? fps_ema_ : 0.0);
        badge(buf);
      }
    }
    // d62：徽章「已绘制内容」基准推进 —— 仅当徽章列实际被本帧画到（整窗或
    // bbox 覆盖包络；绘制侧按 bbox 单矩形裁剪，bbox 相交 = 必然画到）。没画到
    // 就不推进：归因条目下轮继续触发，直到真画上为止（基准先动 = 变化被吞）。
    // 跳帧路径根本进不到绘制段，天然满足「跳帧不存回」铁律。
    {
      const BadgeQ bq = badge_quant(show_fps_, fps_ema_, show_video_fps_,
                                    media_.vfps, show_info_, media_);
      const DmgRect env = badge_column_rect(in.fullscreen, L.topBarH, w, bq.lines,
                                            L.badgeFont, L.badgePadY);
      bool painted = dmg.full();
      if (!painted && env.w > 0) painted = rects_overlap(damage_bbox(dmg), env);
      if (painted) badge_q_drawn_ = bq;
    }
  }

  // —— d74 剪贴板链接提示条（层位：徽章之上、右键菜单之下）——
  // 生命周期/几何唯一真值在 prompt_layout_of；淡入淡出 alpha 由 clip_at 推算
  //（归因侧同式，禁两处各算）。按钮走 button_hit 归属锁定 → 拖出取消、
  // 悬停缓动全部复用统一三态机（无需特判）。
  if (!pip_mode_ && R.prompt_visible) {
    const auto& L = theme_.layout;
    const PromptLayout pl =
        prompt_layout_of(nvg_.ctx(), theme_, (float)w, (float)h, in.fullscreen, now,
                         in.clip_at, in.clip_url, in.clip_visible);
    const double age = now - in.clip_at;
    float alpha = 1.f;
    if (age < L.promptFadeSec)
      alpha = (float)(age / L.promptFadeSec);
    else if (age >= L.promptHoldSec)
      alpha = (float)std::max(0.0, (L.promptHoldSec + L.promptFadeSec - age) / L.promptFadeSec);
    nvgGlobalAlpha(nvg_.ctx(), alpha);

    // 横幅底（不透明，与顶栏同色系）+ 1px 细边
    rounded_rect(nvg_.ctx(), pl.x, pl.y, pl.w, pl.h, L.promptBarRadius, theme_.topBarBg);
    nvgBeginPath(nvg_.ctx());
    nvgRoundedRect(nvg_.ctx(), pl.x + 0.5f, pl.y + 0.5f, pl.w - 1.f, pl.h - 1.f,
                   L.promptBarRadius);
    nvgStrokeWidth(nvg_.ctx(), 1.f);
    nvgStrokeColor(nvg_.ctx(), theme_.barBorderTopBar);
    nvgStroke(nvg_.ctx());

    // URL 文本（垂直居中；超宽打省略号）
    text_truncated(nvg_.ctx(), theme_, pl.url_x, pl.y + pl.h * 0.5f, L.promptFont,
                   theme_.subText, in.clip_url, pl.url_max_w);

    // 两按钮（播放 / 忽略）
    const bool inside_play = in.mx >= pl.btn_play_x && in.mx < pl.btn_play_x + pl.btn_w &&
                             in.my >= pl.btn_y && in.my < pl.btn_y + pl.btn_h;
    const bool inside_ign = in.mx >= pl.btn_ignore_x && in.mx < pl.btn_ignore_x + pl.btn_w &&
                            in.my >= pl.btn_y && in.my < pl.btn_y + pl.btn_h;
    const BtnState sp =
        button_hit(vin.btns, kBtnClipPlay, inside_play, true, vin.down, vin.dt, theme_);
    const BtnState si =
        button_hit(vin.btns, kBtnClipIgnore, inside_ign, true, vin.down, vin.dt, theme_);
    draw_prompt_btn(nvg_.ctx(), theme_, pl.btn_play_x, pl.btn_y, pl.btn_w, pl.btn_h,
                    tr(i18n::StrId::OsdPlay), sp, true);  // d362：「播放」与 OSD 同文复用
    draw_prompt_btn(nvg_.ctx(), theme_, pl.btn_ignore_x, pl.btn_y, pl.btn_w, pl.btn_h,
                    tr(i18n::StrId::PromptDismiss), si, false);
    nvgGlobalAlpha(nvg_.ctx(), 1.f);

    if (sp.clicked) {
      channel_.post_intent({UiIntent::Kind::ClipboardPlay});
    } else if (si.clicked) {
      channel_.post_intent({UiIntent::Kind::ClipboardDismiss});
    }
  }

  // —— d169：倍速档位弹层（在剪贴板提示条之上、右键菜单之下）——
  if (!pip_mode_ && speed_open_)
    draw_speed_menu(nvg_.ctx(), theme_, speed_lay, snap.speed, speed_hover, clip);

  // —— d182：皮肤弹层 ——
  if (!pip_mode_ && skin_open_)
    draw_skin_menu(nvg_.ctx(), theme_, skin_lay, skin_names_, skin_cur_, skin_hover, clip);

  // —— d45：右键菜单（全栈最顶层：盖过视图与徽章）——
  // d438：子菜单展开时父条目保持高亮（指针进子面板后 ctx_hover 归 -1）；
  // 子面板翻到左侧时父条目箭头改画 ◂。
  if (!pip_mode_ && ctx_open_)
    draw_ctx_menu(nvg_.ctx(), theme_, ctx_lay, ctx_items, ctx_n,
                  (ctx_sub_open_ && sub_parent_idx >= 0) ? sub_parent_idx : ctx_hover, clip,
                  (ctx_sub_open_ && sub_left) ? sub_parent_idx : -1);
  // —— v0.6.1 d347：二级子菜单（比主菜单更顶层；顶对齐父条目、越界翻左）——
  if (!pip_mode_ && ctx_sub_open_)
    draw_ctx_menu(nvg_.ctx(), theme_, sub_lay, sub_items, sub_n, ctx_sub_hover_, clip);
  // —— v0.6.1 d350：F1 帮助面板（浮层栈顶；全屏遮罩压暗 + 居中快捷键表）——
  if (!pip_mode_ && help_open_) draw_help(nvg_.ctx(), theme_, (float)w, (float)h, clip);
  // —— v0.6.4：更新弹窗（模态，浮层栈顶；全屏遮罩 + 居中卡片；画中画同样可见）——
  if (R.update_visible) {
    BtnState upd_states[3];
    for (int i = 0; i < 3; ++i) {
      upd_states[i].hover = vin.btns.hover[kBtnUpdate0 + i];
      upd_states[i].press = vin.btns.press[kBtnUpdate0 + i];
    }
    draw_update_dialog(nvg_.ctx(), theme_, (float)w, (float)h, in.update, update_lay,
                       upd_states, clip);
  }

  // 按钮交互收尾（必须在每帧末尾推进，画中画等无按钮帧也不例外，
  // 否则"松开"边沿会漏掉、按压归属会一直挂着）。
  // v0.6.4：更新弹窗吃真实 in.down（底层冻结用 vin.down=false），进度跟踪用同一个
  // ButtonFx.was_down —— 这里必须用 in.down，否则弹窗按钮永远看不到松开边沿。
  button_fx_end_frame(vin.btns, in.update.prompt ? in.down : vin.down);

  // —— 缩略图预览请求（渲染线程判定悬停 → 主线程驱动 thumb worker）——
  // 节流：百分比变化超 0.4% 才投递（拖拽/滑动不至于每帧一请求；worker 侧另有
  // latest-wins + 近重复去重兜底）。键盘拖动进度同样出预览（d29）。
  const bool kb_preview = in.kb_progress || in.now < in.kb_preview_until;
  const bool preview_on = !pip_mode_ && !in.update.prompt && has_picture && snap.duration > 0 &&
                          (bh.track || in.drag_progress || kb_preview);
  if (preview_on) {
    const float p = in.drag_progress  ? in.drag_value
                    : kb_preview      ? in.kb_progress_value
                                      : progress_percent_at(in.mx, bh.track_x, bh.track_w);
    if (preview_posted_ < 0 || std::fabs(p - preview_posted_) > 0.004f) {
      preview_posted_ = p;
      channel_.post_intent({UiIntent::Kind::Preview, (double)p, false});
    }
  } else if (preview_posted_ >= 0) {
    preview_posted_ = -1.f;  // 离开条身：复位，下次进入立即投递
  }

  // 把跨帧状态写回渲染线程独占槽（下一帧帧首再装回来，形成跨帧续接）：
  // ButtonFx 动画 + 滑条拖拽（d24：后者此前漏存 → 拖动条全废）。
  // d45：一律取 vin —— 视图层（draw_player_view/draw_bottom_bar）收到的是 vin 副本，
  // 本帧推进发生在 vin.btns / vin.drag_* 上；取 in 会丢掉推进结果（按钮点击失灵）。
  {
    ViewInput& rs = channel_.render_state();
    rs.btns = vin.btns;
    rs.drag_progress = vin.drag_progress;
    rs.drag_volume = vin.drag_volume;
    rs.drag_value = vin.drag_value;
  }

  // —— d43：记录本帧基准（下一帧脏判定用；in 整份存，比较时才清零易变字段）——
  last_in_key_ = in;
  if (last_snap_ver_ != snap_ver_seen_) {  // d562：版本没变就不重复整份拷贝
    last_snap_ = snap;
    last_snap_ver_ = snap_ver_seen_;
  }
  last_hover_key_ = hover_key;  // d51：悬停目标基准（坐标变化的裁决依据）
  // d59：区域存档（下一帧差集归因基准）。ctx_menu 面板矩形在此补填 —— ctx_lay
  // 在出帧路径算出，菜单开着期间几何固定（锚点定死），下一帧归因直接消费。
  if (ctx_open_)
    R.ctx_menu = DmgRect{(int)ctx_lay.x, (int)ctx_lay.y, (int)ctx_lay.w, (int)ctx_lay.h};
  // d347：子菜单面板矩形（同 ctx_lay 口径；差集归因与 hover 重绘基准用）
  if (ctx_sub_open_)
    R.ctx_sub_menu =
        DmgRect{(int)sub_lay.x, (int)sub_lay.y, (int)sub_lay.w, (int)sub_lay.h};
  last_regions_ = R;
  last_w_ = w;
  last_h_ = h;
  last_keepalive_ = now;
  last_draw_at_ = now;  // d56：DMG3 的出帧间隔基准
  ever_drawn_ = true;

  // —— v0.4.0 d56：区域路径收尾 + FR_DBG_DAMAGE 诊断 ——
  // =1：脏矩形描 1px 品红边 + 每次出帧打逻辑/GL 坐标（暴露 y 翻转换算是否写错）。
  // =3：额外限频打出帧原因与间隔（见归因段 DMG3）。
  // d61：描边从合成缓冲挪到**提交之后**（见帧末）—— 描边若画进 app_fbo_ 会
  // 永久残留（合成缓冲内容自持，没人清它），表现为历史框线越积越多。
  const bool dbg_dmg = dbg_lvl_ >= 1;

  // d215：三区块整体描边（窗口外框 / 标题栏四边 / 操作栏四边）已**移除**（用户定：
  // 一律去掉描边线，仅保留「标题栏下框线 + 操作面板上边框线」这两条 —— 它们由 `bar()`
  // 用 barBorderBottomBar / barBorderTopBar 绘制，不在此处）。winBorder/topBarBorder/
  // botBarBorder/borderWidth token 暂留（不再参与渲染），便于日后按需恢复。

  if (clip != nullptr) dmg_scissor_end(nvg_.ctx());

  if (dbg_dmg) {
    if (dmg.full())
      FR_LOG_INFO("[DMG] FULL {}x{}", w, h);
    else
      FR_LOG_INFO("[DMG] rect l=({},{},{},{}) gl_y={}", clip_r.x, clip_r.y, clip_r.w, clip_r.h,
                  gl_scissor_y(h, clip_r));
  }

  end_frame(nvg_.ctx());

  // —— d60 提交：app_fbo_ 全窗 blit 到默认帧缓冲 → swap ——
  // 绘制（区域）与提交（全窗）在此解耦：blit 是纯像素拷贝（无光栅化/混合），
  // back buffer 里是什么内容无所谓 —— 每次呈现的都是 app_fbo_ 的完整一致画面，
  // 根治区域重绘依赖 back 残留导致的偶发闪烁（按钮切换/拖窗实测）。
  // NEAREST：同尺寸 blit 无缩放采样问题；格式 GL_RGBA8 与默认帧缓冲一致。
  glBindFramebuffer(GL_READ_FRAMEBUFFER, app_fbo_.fbo());
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
  glBlitFramebuffer(0, 0, app_fbo_.width(), app_fbo_.height(), 0, 0, fb_w, fb_h,
                    GL_COLOR_BUFFER_BIT, GL_NEAREST);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);

  // —— d61 诊断描边：画在默认帧缓冲上（blit 之后、swap 之前）——
  // 只随本帧上屏、不写进合成缓冲 → 零残留。仅诊断模式多一次 begin/end_frame。
  if (dbg_dmg && clip != nullptr) {
    glViewport(0, 0, fb_w, fb_h);
    begin_frame(nvg_.ctx(), w, h, px_ratio);
    nvgBeginPath(nvg_.ctx());
    nvgRect(nvg_.ctx(), (float)clip_r.x + 0.5f, (float)clip_r.y + 0.5f,
            (float)clip_r.w - 1.f, (float)clip_r.h - 1.f);
    nvgStrokeColor(nvg_.ctx(), nvgRGBf(1.f, 0.f, 1.f));
    nvgStrokeWidth(nvg_.ctx(), 1.f);
    nvgStroke(nvg_.ctx());
    end_frame(nvg_.ctx());
  }
  window_.swap_buffers();
  // 旧内核时代这里要成对 report_swap；GStreamer 后端自行管理 buffer pool，无需回报。

  // ★d320：渲染泵帧成本按秒聚合 —— 卡顿归因 instrumentation。整帧耗时 = 闸门
  //   放行到 swap（视频渲染 + nanovg 全场景 + blit + swap + DWM）；视频段单独
  //   计量。4K 高动态流下 avg/max 超过帧间隔（~40ms@25fps）即为显示泵过载。
  {
    const double now_end = mono_now();
    const double total_ms = (now_end - frame_t0_) * 1000.0;
    pump_total_acc_ += total_ms;
    if (total_ms > pump_total_max_) pump_total_max_ = total_ms;
    pump_n_++;
    if (pump_log_at_ == 0.0) pump_log_at_ = now_end;
    if (now_end - pump_log_at_ >= 1.0) {
      FR_LOG_INFO(
          "[渲染泵] 帧数={} 整帧 avg={:.1f}ms max={:.1f}ms | 解码段 avg={:.1f}ms "
          "max={:.1f}ms（整帧>40ms 追不上实时）",
          pump_n_, pump_total_acc_ / pump_n_, pump_total_max_,
          pump_n_ ? pump_dec_acc_ / pump_n_ : 0.0, pump_dec_max_);
      pump_total_acc_ = pump_total_max_ = pump_dec_acc_ = pump_dec_max_ = 0.0;
      pump_n_ = 0;
      pump_log_at_ = now_end;
    }
  }
}

// 把视图回调包装成"投递意图"（渲染线程 → 主线程）。
// 视图层只表达"用户想做什么"，具体执行（改状态机/调窗口 API）在主线程。
ViewCallbacks make_intent_callbacks(ViewStateChannel& ch) {
  ViewCallbacks cb;
  cb.on_close = [&ch] { ch.post_intent({UiIntent::Kind::Close}); };
  cb.on_minimize = [&ch] { ch.post_intent({UiIntent::Kind::Minimize}); };
  cb.on_maximize = [&ch] { ch.post_intent({UiIntent::Kind::ToggleMaximize}); };
  cb.on_fullscreen = [&ch] { ch.post_intent({UiIntent::Kind::ToggleFullscreen}); };
  cb.on_pip = [&ch] { ch.post_intent({UiIntent::Kind::Pip}); };
  cb.on_play_pause = [&ch] { ch.post_intent({UiIntent::Kind::PlayPause}); };
  cb.on_prev = [&ch] { ch.post_intent({UiIntent::Kind::Prev}); };
  cb.on_next = [&ch] { ch.post_intent({UiIntent::Kind::Next}); };
  cb.on_stop = [&ch] { ch.post_intent({UiIntent::Kind::Stop}); };  // d158：停止键
  cb.on_seek = [&ch](double sec) { ch.post_intent({UiIntent::Kind::Seek, sec, false}); };
  cb.on_volume = [&ch](float v) { ch.post_intent({UiIntent::Kind::Volume, v, false}); };
  cb.on_mute = [&ch](bool m) { ch.post_intent({UiIntent::Kind::Mute, 0, m}); };
  // v0.6.4 d464：顶栏更新按钮 → 主线程统一分流（自安装/投屏确认/便携打开）
  cb.on_update = [&ch] { ch.post_intent({UiIntent::Kind::UpdateInstall}); };
  // v0.6.4 d471：顶栏帮助按钮 → 复用 F1 的 ToggleHelp 意图（主线程持开关镜像）
  cb.on_help = [&ch] { ch.post_intent({UiIntent::Kind::ToggleHelp}); };
  return cb;
}

}  // namespace fr
