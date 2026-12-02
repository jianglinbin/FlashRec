#include "player/player_controller.h"

#include <chrono>
#include <cmath>
#include <cstdlib>  // d285：FR_LIVE_FORMAT（起播取证台）
#include <string>
#include <utility>
#include <vector>

#include "app/config.h"
#include "app/log.h"
#include "app/str_util.h"
#include "cast/cast_contract.h"  // d281：kLiveUriPrefix（回流 URI 判据）
#include "player/fit_math.h"
#include "player/gst/gst_player.h"
#include "app/time_util.h"

namespace fr {

namespace {

const char* hwdec_mode_name(int mode) {
  switch (mode) {
    case 0: return "软解(no)";
    case 2: return "NVDEC(nvdec-copy)";
    case 3: return "DXVA2(dxva2-copy)";
    default: return "自动(auto-safe)";
  }
}
}  // namespace

PlayerController::PlayerController(EventBus& bus, const Config& cfg) : bus_(bus), cfg_(cfg) {}

PlayerController::~PlayerController() { shutdown(); }

bool PlayerController::init() {
  backend_ = std::make_unique<GstPlayer>();
  if (!backend_->init()) return false;
  backend_->set_event_cb([this](const BackendEvent& e) { on_backend_event(e, mono_now()); });
  snap_.volume = 100;
  FR_LOG_INFO("[DMR] 状态机就绪（Idle）");
  return true;
}

void PlayerController::shutdown() {
  if (backend_) backend_->shutdown();
}

// ---------------- 主循环入口 ----------------

void PlayerController::tick(double now) {
  now_ = now;
  if (!backend_) return;
  backend_->pump();  // 后端事件 → on_backend_event → 转移（不变量 4：全程主线程）

  // ★d279 端到端延迟探针（只对回环实时流）；★d283 改由 tick 驱动 —— 旧实现挂在
  //   time-pos 属性事件上，而该事件要等 mpv 开播才发，于是「起播 7.5s」整段落在观测
  //   盲区里，且把「mpv 就绪耗时」与「开播排队耗时」折成一个数。现在 TRANSITIONING
  //   期间按 250ms 采样（time-pos 未到打 no-pos），起播后回落到 1s。
  //   接收端积压 =（当前墙钟 − 这次 loadfile 墙钟）− time-pos；time-pos 的 0 点 = TS
  //   首帧 PTS，故该值只含接收端侧（生产队列 + TCP + mpv demuxer + 解码显示），不含
  //   客户端编码与网络。判断依据：
  //     积压 ≈ 起播缺口且不再涨 → 起播一次性损失（追帧/提前起播可解）
  //     积压随流长度持续爬升     → 接收端某处真积压（配合 cache-dur 细分）
  // 端到端延迟探针（只对回环实时流）：接收端积压 =（墙钟 − 本次 load 墙钟）− position。
  // GStreamer 下三个量都能直接读：position=GstQueryPosition、缓存=queue 累计 level、
  // apts=音频 sink 的 pad probe；不再需要 mpv 的 16 项属性拼图。
  if (live_start_wall_ > 0.0 && now >= live_probe_next_) {
    const bool transitional = snap_.state == TransportState::Transitioning;
    live_probe_next_ = now + (transitional ? 0.25 : 1.0);
    const double elapsed = now - live_start_wall_;
    const Telemetry t = backend_->telemetry();
    const double pos = snap_.position;
    const bool frozen = live_probe_last_apts_ >= 0.0 && t.audio_pts >= 0.0 &&
                        std::fabs(t.audio_pts - live_probe_last_apts_) <= 0.001;
    // 用户暂停/缓冲中 apts 冻结是合法状态，不计入断流（d492/d479 教训沿用）。
    live_probe_stall_ = (frozen && !t.pause && !t.buffering) ? live_probe_stall_ + 1 : 0;
    live_probe_last_apts_ = t.audio_pts;
    const bool stream_dead = live_probe_stall_ >= 3 && !t.eof && !t.buffering;
    if (stream_dead) {
      FR_LOG_INFO("[GST] 延迟探针: 已断流（apts 连续 {}s 未推进，eof未到）—— 停止累计积压",
                  live_probe_stall_);
      live_start_wall_ = 0.0;
      return;
    }
    const double demux_pos = t.has_demux ? t.demux_cache_time : -1.0;
    const double data_side = (demux_pos > 0.0 && pos >= 0.0) ? demux_pos - pos : -1.0;
    const double wall_gap = (demux_pos > 0.0) ? elapsed - demux_pos : -1.0;
    if (data_side >= 0.0) {
      live_data_side_ = data_side > live_data_side_ ? data_side : live_data_side_ * 0.98;
    }
    FR_LOG_INFO("[GST] 延迟探针: 流经过={:.3f}s time-pos={:.3f} 接收端积压={:.3f}s "
                "cache={:.3f}s cache-dur={:.3f}s buffering={} pause={} vfps={:.2f} "
                "vpts={:.3f} apts={:.3f} avsync={:.3f} eof={} hwdec={} 显示丢帧={} "
                "| ★延迟分解 数据侧={}s 墙钟侧={}s 峰值={}s",
                elapsed, pos, pos >= 0.0 ? elapsed - pos : elapsed,
                t.demux_cache_time, t.demux_cache_duration, t.buffering, t.pause,
                video_stats().fps, t.video_pts, t.audio_pts, t.avsync, t.eof,
                t.hwdec.empty() ? "n/a" : t.hwdec, t.dropped_frames,
                data_side >= 0.0 ? std::to_string(data_side).c_str() : "n/a",
                wall_gap >= 0.0 ? std::to_string(wall_gap).c_str() : "n/a",
                live_data_side_ > 0.0 ? std::to_string(live_data_side_).c_str() : "n/a");
  }


  // ★d514：DLNA 直播复判（仅语义）—— 初始片单极短被首判成 VOD 后，任何「边缘
  //   仍在推进」的证据（不可 seek / 时长增长 / 播放越过初始时长 / 缓冲越过初始
  //   片单）即翻直播：is_live=true + duration=0（R6 语义）⇒ 进度条转直播形态、
  //   handle_seek 回 710。只翻标志，不碰缓冲/倍速（d511 撤除的接管不复活）。
  if (live_recheck_at_ > 0.0 && now >= live_recheck_at_ &&
      snap_.state == TransportState::Playing && snap_.source == CastSource::Dlna &&
      !snap_.is_live) {
    live_recheck_at_ = -1.0;  // 只判一次
    const double dur = backend_->duration();
    const bool seekable = backend_->seekable();
    const double cache_dur = backend_->telemetry().demux_cache_duration;
    const bool grew = dur > live_recheck_dur0_ + 1.0;              // 时长仍在长
    const bool past = snap_.position > live_recheck_dur0_ + 0.5;   // 播过初始时长
    const bool bufover = cache_dur > live_recheck_dur0_ + 1.0;     // 缓冲越过片单
    if (!seekable || grew || past || bufover) {
      snap_.is_live = true;
      snap_.duration = 0.0;  // R6：TrackDuration 恒 0
      publish_media();
      publish_state("live-recheck");
      FR_LOG_INFO("[DMR] 直播复判翻案：初始片单 {:.3f}s 但边缘在推进 → is_live=true"
                  "（进度条转直播形态）", live_recheck_dur0_);
    }
  }

  // TRANSITIONING 看门狗（不变量 5：15s 强制 STOPPED + ERROR）
  if (snap_.state == TransportState::Transitioning && transition_at_ > 0 &&
      now - transition_at_ > 15.0) {
    FR_LOG_ERROR("[DMR] [req#-] TRANSITIONING 超 15s，强制 STOPPED（防卡死）");
    // d273：强停前抓 mpv 诊断快照——流是否到达 mpv（filename/缓存）、轨是否建出
    //（track-list）、解码器是否认出编码（video-format/audio-codec）。黑屏无声排障关键。
    FR_LOG_ERROR("[DMR] 后端诊断快照: {}", backend_->diag_snapshot());
    enter_stopped("transition-timeout", -1);
  }

  // EOF 无 NextURI：R2 要求 PLAYING→TRANSITIONING→STOPPED 两条事件
  if (pending_stop_ && snap_.state == TransportState::Transitioning && now - transition_at_ > 0.05) {
    pending_stop_ = false;
    enter_stopped("eof-no-next", -1);
  }

  // 断流重连（R6：指数退避）
  if (snap_.state == TransportState::Transitioning && !reconnect_uri_.empty() &&
      reconnect_at_ > 0 && now >= reconnect_at_) {
    double delay = reconnect_at_;
    reconnect_at_ = 0;
    FR_LOG_INFO("[DMR] [req#-] 直播重连尝试（剩余 {} 次，退避 {}s）", reconnect_left_,
                (int)last_reconnect_delay_);
    (void)delay;
    backend_->load_uri(reconnect_uri_);
  }

  // R5：进度保持期到期 → 清零回 Idle
  if (snap_.state == TransportState::Stopped && snap_.has_session && stop_at_ > 0 &&
      now - stop_at_ > cfg_.dlna_progress_retention_sec) {
    clear_session("retention-expired");
  }

  // ★d281/d425：镜像自适应填充 —— 现为 FitMode::Auto 在**回环镜像流**下的内部判据
  // （Auto + 非镜像会话恒 contain，会话初值见 handle_set_uri；其余模式 tick 不介入）。
  // 实测背景：
  //   iPhone 横屏镜像 = 1920x884（19.5:9），舞台 = 1920x1146（1.675）。
  //   contain ⇒ 按宽填满 + 上下 131px letterbox（用皮肤底色画）；而源视频左右
  //   还自带手机播放器烧录的纯黑边（截图实测 RGB(0,0,0)，左右各 175px）
  //   ⇒ 观感"四边皆不满"。改 cover ⇒ 裁掉两侧，最先裁掉的就是那些烧录黑边，
  //   16:9 真内容铺满整个舞台。
  //   竖屏镜像（498x1080 = 0.461）反过来：contain 恰好上下满、整屏不丢；cover 会把
  //   手机屏幕裁掉大半 —— 所以判决取"谁宽听谁"，不是无脑 cover。
  // 只在**判决变化**时下发 panscan，避免反复 reconfigure 抖动。
  if (fit_mode_ == (int)FitMode::Auto && fit_auto_ && geo_.stage_aspect > 0.01 &&
      now >= fit_probe_next_) {
    fit_probe_next_ = now + 0.5;
    const double va = backend_->caps().aspect;
    if (va > 0.0) {
      // 阈值 0.5%：近平局时取 cover —— 此时两侧裁切量极小，且优先消灭源内黑边。
      const int want = (va >= geo_.stage_aspect * 0.995) ? (int)FitMode::Cover
                                                        : (int)FitMode::Contain;
      if (want != (int)fit_applied_) {
        fit_applied_ = (double)want;
        geo_.fit_mode = want;
        FR_LOG_INFO("[GST] 镜像填充自适应: 视频比例={:.3f} 舞台比例={:.3f} → {}", va,
                    geo_.stage_aspect,
                    want == (int)FitMode::Cover ? "cover（铺满，裁两侧）"
                                                : "contain（保整屏，上下满）");
      }
    }
  }

  // 位置真值：GStreamer 后端不推属性事件，tick 直接查询（发布仍 1s 节流）。
  // R3：seek 期间不刷缓存位置，等落点确认（±0.6s）后一次刷新并强制发布。
  if (snap_.has_session && snap_.state != TransportState::Stopped) {
    const double p = backend_->position();
    if (seek_pending_ >= 0.0) {
      if (p >= 0.0 && std::fabs(p - seek_pending_) <= 0.6) {
        snap_.position = p;
        if (seek_t0_ > 0.0) {
          FR_LOG_INFO("[GST] Seek 定位耗时 {:.0f}ms（目标 {}）", (mono_now() - seek_t0_) * 1000.0,
                      format_hms_seconds(seek_pending_));
          seek_t0_ = -1.0;
        }
        FR_LOG_INFO("[DMR] [req#-] Seek 完成确认 pos={}", format_hms_seconds(seek_pending_));
        seek_pending_ = -1.0;
        publish_position(true);
      } else if (seek_t0_ > 0.0 && now - seek_t0_ > 10.0) {
        // 兜底：10s 未落到目标（源不支持精确 seek）也要解锁位置发布
        FR_LOG_WARN("[GST] Seek 10s 未确认，按当前位置解锁（p={:.2f}）", p);
        if (p >= 0.0) snap_.position = p;
        seek_pending_ = -1.0;
        publish_position(true);
      }
    } else if (p >= 0.0) {
      snap_.position = p;
    }
  }

  publish_position(false);  // 1s 节流的位置事件
}

// ★d281：镜像自适应填充判据 —— 舞台宽高比由主循环推送（窗口逻辑尺寸；顶栏可见时排除）。
// GStreamer 时代它只是几何输入：不触发后端任何重配（§5.3）。
void PlayerController::set_stage_aspect(double aspect) {
  if (aspect <= 0.01) return;
  if (std::fabs(aspect - geo_.stage_aspect) > 0.001) {
    geo_.stage_aspect = aspect;
    fit_probe_next_ = 0.0;  // 舞台变了（缩放/全屏）→ 下一轮 tick 立即重判
  }
}

bool PlayerController::attach_gl() {
  if (!backend_) return false;
  return backend_->attach_gl();
}

bool PlayerController::take_frame(VideoFrame* out) {
  return backend_ && backend_->take_frame(out);
}

bool PlayerController::frame_pending() const { return backend_ && backend_->frame_pending(); }

void PlayerController::release_frame() {
  if (backend_) backend_->release_frame();
}

void PlayerController::report_gl_error() {
  if (backend_) backend_->report_gl_error();
}

// —— MediaSink：cast 数据面直通后端（lib 回调线程调用；后端自身负责线程安全）——
void PlayerController::push_video(const uint8_t* data, size_t len, int64_t pts_ns,
                                  bool keyframe) {
  if (backend_) backend_->push_video(data, len, pts_ns, keyframe);
}

void PlayerController::push_audio(const uint8_t* data, size_t len, int codec, int64_t pts_ns) {
  if (backend_) backend_->push_audio(data, len, codec, pts_ns);
}

void PlayerController::live_flush(bool flush_video, bool flush_audio) {
  if (backend_) backend_->live_flush(flush_video, flush_audio);
}

void PlayerController::set_live_video_codec(bool hevc) {
  if (backend_) backend_->set_live_video_codec(hevc);
}

// d581：直播音频编码转发（ALAC/AAC-LC/AAC-ELD/PCM 各一套 appsrc caps）。
void PlayerController::set_live_audio_codec(int ct) {
  if (backend_) backend_->set_live_audio_codec(ct);
}

VideoStats PlayerController::video_stats() {
  return backend_ ? backend_->video_stats() : VideoStats{};
}

// v0.6.1 d343：视频显示尺寸转发（数字键缩放档位）。
// d574：窗口尺寸只看**视频分辨率**（SAR 修正后的帧尺寸），不做任何像素/黑边判定。
bool PlayerController::video_display_size(int* w, int* h) {
  return backend_ && backend_->video_display_size(w, h);
}

// v0.6.1 d350：缩放/平移 —— 现在只是合成几何量（fit_math），后端零感知。
void PlayerController::set_video_zoom(double z) { geo_.zoom = z; }

void PlayerController::set_video_pan(double x, double y) {
  geo_.pan_x = x;
  geo_.pan_y = y;
}

// v0.6.1 d353 / ★d432：解码方式选择。AirPlay 会话仍只挂起到下次会话
// （镜像每会话仅 1 个 IDR，重载必冻结 —— 这条与后端无关，是流特性）。
bool PlayerController::set_hwdec_mode(int mode) {
  if (mode < 0 || mode > 3) return true;
  if (!backend_) return true;

  if (snap_.has_session && snap_.source == CastSource::AirPlay) {
    if (mode == active_hwdec_mode_.load(std::memory_order_relaxed)) {
      pending_hwdec_mode_.store(-1, std::memory_order_relaxed);
      FR_LOG_INFO("[DMR] AirPlay 会话中选当前解码档 {}，无需挂起", hwdec_mode_name(mode));
      return true;
    }
    pending_hwdec_mode_.store(mode, std::memory_order_release);
    FR_LOG_WARN("[DMR] AirPlay 会话中：解码方式 → {} 挂起，下次会话生效（本次不重载）",
                hwdec_mode_name(mode));
    return false;
  }

  pending_hwdec_mode_.store(-1, std::memory_order_release);
  backend_->set_hwdec_mode(mode);  // 有会话=重建解码链；无会话=仅记档
  active_hwdec_mode_.store(mode, std::memory_order_release);
  return true;
}

int PlayerController::active_hwdec_mode() const {
  return active_hwdec_mode_.load(std::memory_order_relaxed);
}

int PlayerController::pending_hwdec_mode() const {
  return pending_hwdec_mode_.load(std::memory_order_relaxed);
}

int PlayerController::take_hwdec_applied_notice() {
  return hwdec_applied_notice_.exchange(-1, std::memory_order_acq_rel);
}

// ★d425：画面填充模式（FIT_MODE_PLAN.md）。GStreamer 时代不再下发任何后端属性，
// 只改合成几何；Stretch 的「非等比」由 fit_math 的分支实现（替代 keepaspect=no）。
void PlayerController::set_fit_mode(int mode) {
  if (mode < (int)FitMode::Auto || mode > (int)FitMode::Stretch) return;
  fit_mode_ = mode;
  geo_.fit_mode = mode;
  if (mode == (int)FitMode::Auto) {
    fit_applied_ = -1.0;  // 复位 → 下一轮 tick 重判（仅镜像会话轮询）
    fit_probe_next_ = 0.0;
  }
  FR_LOG_INFO("[GST] 画面填充模式 → {}", mode == 0   ? "自动"
                                              : mode == 1 ? "铺满"
                                              : mode == 2 ? "完整画面"
                                                          : "拉伸");
}

void PlayerController::set_background_color(const std::string& rgb_hex) { geo_.bg = rgb_hex; }

// ---------------- 指令处理 ----------------

void PlayerController::on_command(const DmrCommand& cmd) {
  double now = mono_now();
  now_ = now;
  if (!backend_) return;
  switch (cmd.type) {
    case DmrCommand::Type::SetUri: handle_set_uri(cmd, now); break;
    case DmrCommand::Type::SetNextUri: handle_set_next_uri(cmd, now); break;
    case DmrCommand::Type::Play: handle_play(cmd, now); break;
    case DmrCommand::Type::Pause: handle_pause(cmd, now); break;
    case DmrCommand::Type::Stop: handle_stop(cmd, now); break;
    case DmrCommand::Type::Seek: handle_seek(cmd, now); break;
    case DmrCommand::Type::SetVolume: handle_volume(cmd, now); break;
    case DmrCommand::Type::SetMute: handle_mute(cmd, now); break;
    case DmrCommand::Type::SetSpeed: handle_speed(cmd, now); break;
    case DmrCommand::Type::SelectPreset: handle_preset(cmd, now); break;
    case DmrCommand::Type::AddAudioTrack:
      // d267 引入的镜像外挂配音轨指令；v0.6.3 退回后当前无人投递（枚举保留占位）。
      // 显式接住以满足 -Wswitch，未来恢复音轨并入时在此接线。
      FR_LOG_WARN("[GST] 忽略 AddAudioTrack（音轨并入当前未接线）");
      break;
  }
}

void PlayerController::apply_state(TransportState next, const char* why, int req_id) {
  if (snap_.state == next) return;
  FR_LOG_INFO("[DMR] [req#{}] 状态转移 {} -> {}（{}）", req_id, transport_state_name(snap_.state),
              transport_state_name(next), why);
  snap_.state = next;
  publish_state(why);
}

void PlayerController::enter_stopped(const char* why, int req_id, bool hang_pipeline) {
  // R5：Stop 先把当前 RelTime/Duration/URI 固化为会话快照，再进 STOPPED
  stop_at_ = now_;
  snap_.has_session = true;
  snap_.picture_ready = false;
  snap_.next_uri.clear();
  snap_.next_metadata.clear();
  pending_.clear();
  seek_pending_ = -1;
  reconnect_left_ = 0;
  reconnect_uri_.clear();
  fit_auto_ = false;   // d281：会话结束，填充策略回到皮肤 fit
  fit_applied_ = -1.0;
  // R5：停止后后端静默挂起，保持最后画面 2s。后端错误路径（hang_pipeline=false）不得
  // 重挂管线：音频端点缺失等设备级故障下，set_state(PAUSED) 会让 sink 再次激活失败
  // 再 post 一条 ERROR，与 drain_bus 的排空循环形成「错误→STOPPED→set_pause→再错误」
  // 的主线程死循环（2026-12-02 真机：CPU 烧满一核、菜单弹不出、退出消息无响应）。
  if (hang_pipeline) backend_->set_pause(true);  // 停止后后端静默挂起，保持最后画面 2s（R5）
  apply_state(TransportState::Stopped, why, req_id);
  publish_media();
  FR_LOG_INFO("[DMR] [req#{}] 进度快照固化 pos={} dur={} 保持期 {}s", req_id,
              format_hms_seconds(snap_.position), format_hms_seconds(snap_.duration),
              cfg_.dlna_progress_retention_sec);
}

void PlayerController::clear_session(const char* why) {
  snap_ = PlaybackSnapshot{};  // 全部清零回 Idle（新 SetURI 或超时，R5）
  stop_at_ = 0;
  pending_.clear();
  backend_->set_pause(true);
  publish_media();
  publish_state(why);
  FR_LOG_INFO("[DMR] [req#-] 会话清零（{}）", why);
}

double PlayerController::calibrate_target(const DmrCommand& c) const {
  // R1：重复 URI 的进度载体 —— #t= fragment；metadata 里的 res@duration 是总时长，
  // 不能当目标位置，这里只认 fragment（显式 Seek 走 handle_seek 的正常通道）。
  double t = uri_start_fragment(c.uri);
  if (t > 0) return t;
  return -1.0;
}

void PlayerController::handle_set_uri(const DmrCommand& c, double now) {
  const std::string base = uri_without_fragment(c.uri);
  bool playing_like = snap_.state == TransportState::Playing ||
                      snap_.state == TransportState::PausedPlayback ||
                      (snap_.state == TransportState::Ready && snap_.has_session);
  if (playing_like && snap_.has_session && base == uri_without_fragment(snap_.uri)) {
    // R1：重复 URI（== 当前且在播）→ 进度校准，绝不重载
    // d146：DuplicateURI 分支同样发 cast 信号（"用户在投屏"的第二次确认；
    // 上层 2s 同 URI 防抖自行去重，呈现管线对它幂等）
    bus_.publish_cast({c.uri, true});
    double target = calibrate_target(c);
    if (target >= 0) {
      FR_LOG_INFO("[DMR] [req#{}] DuplicateURI calibrate pos={}", c.req_id,
                  format_hms_seconds(target));
      DmrCommand seek = c;
      seek.type = DmrCommand::Type::Seek;
      seek.seek_to = target;
      handle_seek(seek, now);
    } else {
      FR_LOG_WARN("[DMR] [req#{}] DuplicateURI ignored（无进度载体，幂等成功）", c.req_id);
    }
    return;
  }

  // 任何状态无条件接受新 URI（R1），保持会话存活
  stop_at_ = 0;
  snap_.uri = c.uri;
  snap_.metadata = c.metadata;
  // d310：来源徽章真值 —— 此前漏拷 c.source，snap_.source 恒为默认 Dlna，
  // AirPlay 会话在 UI 侧永远显示不出「AirPlay 投屏」（AIRPLAY_EMBED_PLAN.md:172 M2 接线）。
  snap_.source = c.source;
  // d310：会话名 —— event_bus.h 设计口径：AirPlay 会话名走 c.title（客户端名 /"AirPlay 镜像"），
  // DIDL 提取只归 DLNA 路径；此前无条件 extract_dc_title ⇒ AirPlay 标题恒为空。
  snap_.title = c.title.empty() ? extract_dc_title(c.metadata) : c.title;
  snap_.next_uri.clear();
  snap_.next_metadata.clear();
  snap_.position = 0;
  snap_.duration = 0;
  snap_.is_live = false;
  snap_.seekable = true;
  snap_.picture_ready = false;
  snap_.has_session = true;
  pending_.clear();
  seek_pending_ = -1;
  reconnect_uri_.clear();
  publish_media();

  // metadata 里的 #t 也可能藏在 URI 本身；统一交给 load_uri 处理
  // d146：接受新 URI = 标准投屏信号（呈现管线 P1–P5 在主循环执行）
  bus_.publish_cast({c.uri, false});
  apply_state(TransportState::Transitioning, "set-uri", c.req_id);
  transition_at_ = now;
  // d548：直播会话（AirPlay 镜像/音频）由 cast 侧以 "airplay://live" + hint="live"
  //   投递 —— 播放侧建 appsrc 管线，不再有回环 URI / demuxer 提示 / 探测门。
  std::string live_fmt = c.load_format;
  if (live_fmt.empty() && c.uri.rfind(cast::kLiveUriPrefix, 0) == 0) live_fmt = "live";
  // ★d425：画面填充模式会话初值。GStreamer 时代不再向后端下发属性 ——
  //   几何由合成器按 geo_ 计算（fit_math），只需把模式写进本会话的几何真值。
  switch ((FitMode)fit_mode_) {
    case FitMode::Cover: geo_.fit_mode = (int)FitMode::Cover; break;
    case FitMode::Stretch: geo_.fit_mode = (int)FitMode::Stretch; break;
    case FitMode::Contain:
    case FitMode::Auto:
    default: geo_.fit_mode = (int)FitMode::Contain; break;
  }
  // ★d432：上一次 AirPlay 会话挂起的解码档，在本会话 loadfile **之前**生效。
  {
    const int pm = pending_hwdec_mode_.exchange(-1, std::memory_order_acq_rel);
    if (pm >= 0) {
      const int prev = active_hwdec_mode_.exchange(pm, std::memory_order_acq_rel);
      if (pm != prev) {
        backend_->set_hwdec_mode(pm);
        hwdec_applied_notice_.store(pm, std::memory_order_release);
        FR_LOG_INFO("[DMR] [req#{}] 应用挂起解码方式 {}（随本次 loadfile 生效）", c.req_id,
                    hwdec_mode_name(pm));
      }
    }
  }
  backend_->load_uri(c.uri, -1.0, live_fmt);
  live_format_ = live_fmt;  // ★d312：暂存回环加载格式，暂停恢复跳前沿时复用
  // 新会话恢复**用户倍速**（d169 档位）。直播管线不走倍速（§5.5：追赶由时基解决）。
  backend_->set_speed(snap_.speed);
  // ★d279 端到端延迟探针锚点：load_format 非空 = AirPlay 回流（DLNA 点播不设，
  //   与 backend_bridge.cpp 的 P1 低延迟选项门控同一判据）。用 mono_now() 取值，
  //   与 on_property 里的采样点**同一时钟**，不依赖 tick 参数来源。
  if (!live_fmt.empty()) {
    live_start_wall_ = mono_now();
    live_probe_next_ = live_start_wall_;  // ★d283：立刻起测（旧值 +3.0 会把起播过程整段糊掉）
    live_loaded_wall_ = -1.0;
    live_firstpos_wall_ = -1.0;
  } else {
    live_start_wall_ = -1.0;  // DLNA：关掉探针
    live_loaded_wall_ = -1.0;
    live_firstpos_wall_ = -1.0;
  }
  // ★d281/d425：填充策略分流。回环 URI（tcp://127.0.0.1:）= AirPlay 镜像/音频回流 →
  //   FitMode::Auto 下走「按比例自适应」（判据见 tick）：这类流的形状 = **手机屏幕形状**，
  //   源内还可能自带播放器烧录的黑边，不能只死办 contain。DLNA 直链与 AirPlay 的 HLS
  //   直载（location 直给 mpv）在 Auto 下恒 contain —— 电影 2.39:1 被 cover 会裁掉约
  //   三成画面；用户可经右键「画面填充」显式选铺满/拉伸。前缀常量与 backend_bridge
  //   （回流 URI 不进 last_uri_）同源，见 cast_contract.h。
  fit_auto_ = base.rfind(cast::kLiveUriPrefix, 0) == 0;
  if (fit_mode_ == (int)FitMode::Auto) {
    fit_applied_ = -1.0;   // 本会话尚未判定 → 下一轮 tick 首次取样
    fit_probe_next_ = 0.0;
  }
  FR_LOG_INFO("[DMR] [req#{}] SetURI {} title=\"{}\"", c.req_id, uri_without_fragment(c.uri),
              snap_.title);
  // ★d143：DIDL 原文落盘（受 log.trace_http_body 控制）。起始进度的候选载体之一就藏在
  // <res> 的扩展属性里（如 sec:InitialPosition），而此前全项目只保留了 extract_dc_title()
  // 的产物 ⇒ **metadata 原文从未落过盘**，这条线索一直不可见。
  if (cfg_.log_trace_http_body && !c.metadata.empty())
    FR_LOG_INFO("[DMR] [req#{}] SetURI metadata[{}B] = {}", c.req_id, c.metadata.size(),
                c.metadata);
}

void PlayerController::handle_set_next_uri(const DmrCommand& c, double now) {
  (void)now;
  snap_.next_uri = c.uri;
  snap_.next_metadata = c.metadata;
  FR_LOG_INFO("[DMR] [req#{}] SetNextURI {}", c.req_id, uri_without_fragment(c.uri));
  publish_media();
}

void PlayerController::handle_play(const DmrCommand& c, double now) {
  using S = TransportState;
  if (snap_.state == S::Transitioning) {
    pending_.push_back(c);  // 不变量 6：排队暂存，file-loaded 后按序执行
    FR_LOG_DEBUG("[DMR] [req#{}] Play 在 TRANSITIONING 期入队", c.req_id);
    return;
  }
  if (snap_.state == S::Ready || snap_.state == S::PausedPlayback) {
    // ★d312：AirPlay 直播回流的暂停恢复必须**跳直播前沿**——重载回环 URI = 新建连接
    //   从当前数据解复用，天然落在直播前沿。原地 set_pause(false) 只会从暂停时刻的
    //   旧画面播起：暂停期内容已流逝，用户实测延迟可达分钟级（「手机上几分钟前播过
    //   的画面，投屏上几分钟后才显示」）。DLNA URL 播放流保持原地继续（点播语义，
    //   用户明确要求区分两者）。跳转走 TRANSITIONING，file-loaded(auto-play) 自动续播。
    if (snap_.uri.rfind(cast::kLiveUriPrefix, 0) == 0) {
      backend_->load_uri(snap_.uri, -1.0, live_format_);
      apply_state(S::Transitioning, "play-live-edge", c.req_id);
      transition_at_ = now;
    } else {
      backend_->set_pause(false);
      apply_state(S::Playing, "play", c.req_id);
    }
  } else if (snap_.state == S::Playing) {
    backend_->set_pause(false);  // 幂等
  } else if (snap_.state == S::Stopped && snap_.has_session) {
    // R5 保持期内 Play：重推当前 URI 继续（部分 App 行为）
    // ★d312：直播回流同样跳直播前沿（旧位置对直播无意义——seekable=no、内容已流逝，
    //   按冻结 position 重推 = 从过去起播）；DLNA 点播仍按 snap_.position 续播。
    if (snap_.uri.rfind(cast::kLiveUriPrefix, 0) == 0) {
      backend_->load_uri(snap_.uri, -1.0, live_format_);
    } else {
      backend_->load_uri(snap_.uri, snap_.position);
    }
    apply_state(S::Transitioning, "play-after-stop", c.req_id);
    transition_at_ = now;
  } else {
    FR_LOG_WARN("[DMR] [req#{}] Play 在 {} 非法（SOAP 层回 701）", c.req_id,
                transport_state_name(snap_.state));
  }
}

void PlayerController::handle_pause(const DmrCommand& c, double now) {
  using S = TransportState;
  if (snap_.state == S::Transitioning) {
    pending_.push_back(c);
    FR_LOG_DEBUG("[DMR] [req#{}] Pause 在 TRANSITIONING 期入队", c.req_id);
    return;
  }
  // ★d318：AirPlay 镜像为直播流（中途不发关键帧，ts_dump 65.3s 仅首帧 1 个
  //   IDR）⇒ 不支持暂停——UI 按钮已禁用，此处兜底键盘/媒体键等其它路径。
  //   DLNA URL 播放流不受影响（点播语义，真暂停）。
  if (snap_.source == CastSource::AirPlay && snap_.state == S::Playing) {
    FR_LOG_INFO("[DMR] [req#{}] Pause 忽略（AirPlay 直播流不支持暂停）", c.req_id);
    return;
  }
  if (snap_.state == S::Playing) {
    backend_->set_pause(true);
    apply_state(S::PausedPlayback, "pause", c.req_id);
  } else if (snap_.state == S::PausedPlayback) {
    // 幂等
  } else {
    FR_LOG_WARN("[DMR] [req#{}] Pause 在 {} 非法（SOAP 层回 701）", c.req_id,
                transport_state_name(snap_.state));
  }
  (void)now;
}

void PlayerController::handle_stop(const DmrCommand& c, double now) {
  if (snap_.state == TransportState::Transitioning) {
    pending_.push_back(c);  // R1：刚推完 URI 就 Stop —— file-loaded 后执行
    FR_LOG_DEBUG("[DMR] [req#{}] Stop 在 TRANSITIONING 期入队", c.req_id);
    return;
  }
  if (snap_.state == TransportState::Idle) {
    FR_LOG_DEBUG("[DMR] [req#{}] Stop 在 Idle，幂等", c.req_id);
    return;
  }
  backend_->set_pause(true);
  apply_state(TransportState::Stopped, "stop", c.req_id);
  enter_stopped("stop", c.req_id);
  (void)now;
}

void PlayerController::handle_seek(const DmrCommand& c, double now) {
  using S = TransportState;
  if (snap_.state == S::Transitioning) {
    pending_.push_back(c);
    FR_LOG_DEBUG("[DMR] [req#{}] Seek 在 TRANSITIONING 期入队", c.req_id);
    return;
  }
  if (snap_.is_live && !snap_.seekable) {
    // R6：非 DVR 直播禁止 seek（强 seek 断流），SOAP 层负责回 710
    FR_LOG_WARN("[DMR] [req#{}] 直播流不可 seek，忽略（710）", c.req_id);
    return;
  }
  double target = c.seek_to;
  double dur = snap_.duration;
  if (dur > 0 && target > dur) target = dur;
  if (target < 0) target = 0;
  if (snap_.state == S::Stopped && snap_.has_session && !snap_.uri.empty()) {
    // R5 保持期内 Seek（EOF/Stop 后快照固化，mpv 已无文件）：按 handle_play 的
    // play-after-stop 同语义重载 URI 定位到目标。直接 seek_abs 会打在空后端上
    // 回 MPV_ERROR_COMMAND(-12)（实测：86.92s 短片播完后连按方向键 → -12 风暴）。
    if (dur > 0 && target >= dur) {
      FR_LOG_WARN("[DMR] [req#{}] 保持期内 Seek 目标已达片尾 {}，忽略", c.req_id,
                  format_hms_seconds(target));
      return;
    }
    FR_LOG_INFO("[DMR] [req#{}] 保持期内 Seek：重载 URI 定位 pos={}", c.req_id,
                format_hms_seconds(target));
    backend_->load_uri(snap_.uri, target);
    apply_state(S::Transitioning, "seek-after-stop", c.req_id);
    transition_at_ = now;
    return;
  }
  if (snap_.state == S::Idle || !snap_.has_session) {
    FR_LOG_WARN("[DMR] [req#{}] Seek 在 {} 态无会话文件，忽略", c.req_id,
                transport_state_name(snap_.state));
    return;
  }
  seek_pending_ = target;
  seek_t0_ = now;  // ★d505：Seek 遥测锚点（seeking=false 打定位耗时，首个 time-pos 打恢复耗时）
  (void)now;
  backend_->seek_abs(target);
  // R3：位置以 seeking=false 确认为准（见 on_property），发起时不刷新缓存
}

void PlayerController::handle_volume(const DmrCommand& c, double now) {
  int v = c.volume;
  if (v < 0) v = 0;
  if (v > 100) v = 100;
  snap_.volume = v;
  backend_->set_volume(v);
  publish_volume();
  (void)now;
  FR_LOG_INFO("[DMR] [req#{}] SetVolume {} ({}dB)", c.req_id, v, -6000 + 60 * v / 100);
}

void PlayerController::handle_mute(const DmrCommand& c, double now) {
  snap_.muted = c.mute;
  backend_->set_mute(c.mute);
  publish_volume();
  (void)now;
  FR_LOG_INFO("[DMR] [req#{}] SetMute {}", c.req_id, c.mute ? "1" : "0");
}

void PlayerController::handle_speed(const DmrCommand& c, double now) {
  // ★d322：AirPlay 会话的用户倍速由追赶控制器接管（UI 按钮已禁用，此处兜底
  //   DLNA 控制器命令等路径）。DLNA 会话不受影响。
  if (snap_.source == CastSource::AirPlay &&
      snap_.uri.rfind(cast::kLiveUriPrefix, 0) == 0) {
    FR_LOG_INFO("[DMR] [req#{}] SetSpeed {:.2f}x 忽略（AirPlay 倍速由追赶控制器接管）",
                c.req_id, c.speed);
    return;
  }
  // d169：本地倍速（控制栏选择）。夹到 [0.25, 4.0]；倍速是全局属性（时间线速率），
  // 跨 loadfile / 后端重载保持，无需在文件加载后重设。
  double s = c.speed;
  if (s < 0.25) s = 0.25;
  if (s > 4.0) s = 4.0;
  snap_.speed = s;
  backend_->set_speed(s);
  publish_speed();
  (void)now;
  FR_LOG_INFO("[DMR] [req#{}] SetSpeed {:.2f}x", c.req_id, s);
}

void PlayerController::handle_preset(const DmrCommand& c, double now) {
  // RC：FactoryDefaults → 音量回默认、解除静音（DMR_SOAP_SPEC §1.2）
  // ★d134：官方预置名是**复数** `FactoryDefaults`（RCS:1 表 2-17），SCPD 的
  // A_ARG_TYPE_PresetName 也只列了复数 ⇒ 按 SCPD 发名的控制点原先会被静默忽略
  // （只打一条"未知预设"警告，没有任何反馈）。两个拼写都收（单数是历史兼容）。
  if (c.preset == "FactoryDefaults" || c.preset == "FactoryDefault") {
    snap_.volume = 100;
    snap_.muted = false;
    backend_->set_volume(100);
    backend_->set_mute(false);
    publish_volume();
    FR_LOG_INFO("[DMR] [req#{}] SelectPreset {} → 音量回默认并解除静音", c.req_id, c.preset);
  } else {
    FR_LOG_WARN("[DMR] [req#{}] SelectPreset 未知预设 {}", c.req_id, c.preset);
  }
  (void)now;
}

// ---------------- 后端事件 ----------------

void PlayerController::run_pending_after_load() {
  while (!pending_.empty()) {
    DmrCommand c = pending_.front();
    pending_.pop_front();
    FR_LOG_INFO("[DMR] [req#{}] 消费 TRANSITIONING 期排队指令 {}", c.req_id,
                (int)c.type);
    on_command(c);  // 状态已非 TRANSITIONING，走正常分支
  }
}

void PlayerController::on_media_ready(double now) {
  // ★d283 判决 A 段：mpv 从 loadfile 到 file-loaded 花了多久（回环流才有值）。
  if (live_start_wall_ > 0.0 && live_loaded_wall_ < 0.0) {
    live_loaded_wall_ = mono_now();
    FR_LOG_INFO("[GST] 起播取证 A 段: loadfile→file-loaded={:.3f}s（demuxer 就绪）",
                live_loaded_wall_ - live_start_wall_);
  }
  // R6：isLive 判定 —— seekable=no 或 duration<=0
  double dur = backend_->duration();
  bool seekable = backend_->seekable();
  snap_.is_live = (!seekable || dur <= 0);
  snap_.seekable = seekable;
  snap_.duration = snap_.is_live ? 0.0 : dur;  // R6：TrackDuration 恒 0
  // ★d514：直播复判挂起（仅语义，见 tick 复判块）—— WeChat HLS 初始片单可能
  //   极短（0.3~0.8s 且 seekable）⇒ 首判误 VOD。仅 DLNA 且 0 < dur ≤ 5s 才挂。
  live_recheck_at_ = -1.0;
  if (snap_.source == CastSource::Dlna && !snap_.is_live && dur > 0.0 && dur <= 5.0) {
    live_recheck_dur0_ = dur;
    live_recheck_at_ = mono_now() + 5.0;
    FR_LOG_INFO("[DMR] 直播复判挂起: dur={:.3f}s ≤5s 且 seekable，宽限 5s 后重查", dur);
  }
  snap_.picture_ready = true;
  snap_.position = 0;
  bool auto_play = cfg_.dlna_auto_play_on_set_uri;  // R1：默认自动开播

  // 直播重连成功：回到 PLAYING，App 无感（R6）
  TransportState next =
      (auto_play || !reconnect_uri_.empty()) ? TransportState::Playing : TransportState::Ready;
  if (!reconnect_uri_.empty()) {
    reconnect_uri_.clear();
    reconnect_left_ = 0;
  }
  // ★d301 修「只显示第一帧然后卡死」：开播时把 **mpv 实际状态与状态机对齐**。
  //   病灶（本条是真机首现，v0.1.0 起就存在）：`loadfile` **不重置 mpv 的 pause 属性**
  //   （backend_bridge.cpp:458 的注释已写明这一点），而 `stop()` / `clear_session()` 会
  //   `set_pause(true)`（保持最后画面，见 R5）。⇒ **同一进程内第二次投屏**时，
  //   新会话带着上一会话遗留的 `pause=true` 开播：状态机已是 PLAYING、mpv 却仍暂停
  //   ⇒ 不读回环 ⇒ 只显示首帧后卡死 + 数据面 `mux消费+0 / TS输出+0包 / 队列丢v/a` 暴涨。
  //   触发条件：**App 复用会话**（先发 Stop 再 SetURI）。此前用 iPhone17,1 每次都是
  //   全新会话，故从未踩到；换 iPhone15,4 后 App 复用了会话，立刻暴露。
  //   ⇒ 判据：`next == Playing` 时必须显式解除暂停。
  if (next == TransportState::Playing) backend_->set_pause(false);
  apply_state(next, auto_play ? "file-loaded(auto-play)" : "file-loaded", -1);
  publish_media();
  FR_LOG_INFO("[DMR] [req#-] file-loaded：isLive={} dur={} title=\"{}\"", snap_.is_live, dur,
              snap_.title);
  // d273：file-loaded 即抓一次轨/编码快照——回流裸流「加载成功但没建出视频轨」
  //（TS 里视频 PES 缺失/坏）在这条日志一眼可辨。
  FR_LOG_INFO("[DMR] GStreamer 轨信息: {}", backend_->diag_snapshot());
  run_pending_after_load();
  (void)now;
}

void PlayerController::on_end(int reason, double now) {
  // 已在 STOPPED 后到达的任何 Ended（错误风暴残留 / 迟到的 EOS）一律忽略：
  // 若放行会再次走进错误分支重挂管线，与 drain_bus 排空循环叠成死循环。
  if (snap_.state == TransportState::Stopped) return;
  if (reason == 2) return;  // 显式 stop（后端 Stop 后仍会回一条 Ended）

  if (reason == 1) {
    // R6：直播断流 → 指数退避重连
    if (snap_.is_live && reconnect_left_ > 0) {
      reconnect_left_--;
      last_reconnect_delay_ = std::pow(2.0, 3 - reconnect_left_);  // 1,2,4s 级退避
      FR_LOG_ERROR("[DMR] [req#-] 直播断流，{}s 后重连（剩余 {} 次）",
                   (int)last_reconnect_delay_, reconnect_left_);
      if (reconnect_uri_.empty()) reconnect_uri_ = snap_.uri;
      apply_state(TransportState::Transitioning, "live-reconnect", -1);
      transition_at_ = now;
      reconnect_at_ = now + last_reconnect_delay_;
      return;
    }
    FR_LOG_ERROR("[DMR] [req#-] 播放错误 → STOPPED（不再重连）");
    enter_stopped("backend-error", -1, /*hang_pipeline=*/false);
    return;
  }

  // R2：EOF 双路径连播
  if (!snap_.next_uri.empty()) {
    std::string next_uri = snap_.next_uri;
    std::string next_meta = snap_.next_metadata;
    snap_.next_uri.clear();
    snap_.next_metadata.clear();
    snap_.uri = next_uri;
    snap_.metadata = next_meta;
    snap_.title = extract_dc_title(next_meta);
    snap_.position = 0;
    snap_.duration = 0;
    snap_.picture_ready = false;
    apply_state(TransportState::Transitioning, "eof-next", -1);
    transition_at_ = now;
    publish_media();
    backend_->load_uri(next_uri);
    FR_LOG_INFO("[DMR] [req#-] EOF → 连播 {}", uri_without_fragment(next_uri));
    return;
  }

  // 无 NextURI：PLAYING → TRANSITIONING → STOPPED（保持会话存活等 App 重推）
  apply_state(TransportState::Transitioning, "eof-drain", -1);
  transition_at_ = now;
  pending_stop_ = true;
}

// 位置/时长不再靠后端推属性事件：GStreamer 侧统一由 tick 查询（见 tick 末尾）。
// 保留入口是为了事件枚举完整，未来接 QoS/丢帧事件时可在这里扩展。
void PlayerController::on_property(const BackendEvent& e, double now) {
  (void)e;
  (void)now;
}

void PlayerController::on_backend_event(const BackendEvent& e, double now) {
  now_ = now;
  switch (e.kind) {
    case BackendEvent::Kind::MediaReady: on_media_ready(now); break;
    case BackendEvent::Kind::Ended: on_end(e.end_reason, now); break;
    case BackendEvent::Kind::Error: on_end(1, now); break;
    case BackendEvent::Kind::PropertyChanged: on_property(e, now); break;
    case BackendEvent::Kind::Spectrum: {
      // d610：只保存最新一帧（30Hz，渲染侧取最新即可，不排队）
      std::lock_guard<std::mutex> lk(spec_mu_);
      spec_ = e.spec;
      break;
    }
    default: break;
  }
}

// d610：渲染线程读取最新可视化特征（拷贝一份，持锁极短）
AudioSpectrum PlayerController::audio_spectrum() const {
  std::lock_guard<std::mutex> lk(spec_mu_);
  return spec_;
}

// ---------------- 发布 ----------------

void PlayerController::publish_player(PlayerEvent::Kind kind) {
  PlayerEvent e;
  e.kind = kind;
  e.snap = snap_;
  bus_.publish_player(std::move(e));
}

void PlayerController::publish_state(const char* why) {
  publish_player(PlayerEvent::Kind::StateChanged);
  (void)why;
}

void PlayerController::publish_position(bool force) {
  if (!force && last_pos_pub_ > 0 && now_ - last_pos_pub_ < 1.0) return;
  last_pos_pub_ = now_;
  publish_player(PlayerEvent::Kind::Position);
}

void PlayerController::publish_media() { publish_player(PlayerEvent::Kind::MediaInfo); }

void PlayerController::publish_volume() { publish_player(PlayerEvent::Kind::Volume); }

void PlayerController::publish_speed() { publish_player(PlayerEvent::Kind::Speed); }

}  // namespace fr
