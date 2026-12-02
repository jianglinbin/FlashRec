# 依赖解析：优先用 tools/fetch_deps.sh 预取到 third_party/ 的源码；
# 缺失时回退 FetchContent 在线拉取（国内网络建议先跑预取脚本）。
include(FetchContent)

set(FR_ROOT ${CMAKE_CURRENT_SOURCE_DIR})

# ---- 内嵌 AirPlay（v0.6.0，AIRPLAY_EMBED_PLAN.md）----
# ★d652（用户 2026-12-02 定）：AirPlay **恒编入**，本项目不存在「不编译 AirPlay」的版本。
#   历史教训：原先 option 默认 OFF，开发构建静默产出无 AirPlay 的二进制 —— 真机表现为
#   iPhone 永远搜不到设备、日志里连一行 [AIR] 都没有（d358/d359 同源坑，2026-12-02 再踩）。
#   这里用 FORCE 覆盖任何传入的 -DFR_AIRPLAY=OFF，从根上杜绝再产出无 AirPlay 的产物。
#   → 该变量仅作下游 if() 分支的读取标记，不再是用户可关的开关。
set(FR_AIRPLAY ON CACHE BOOL "【恒为 ON，不可关闭】内嵌 AirPlay 接收端（UxPlay lib）" FORCE)

# pthreads4w 预编译前缀：pupnp 在 Windows 上 find_package(PTHREADS4W) 找它。
# ★与 FR_AIRPLAY 无关（DMR 侧一直需要）：新开的构建目录若不带上这个前缀，
#   配置会在 third_party/pupnp/CMakeLists.txt 直接失败。之前只存在于某个 build/
#   的缓存里，等于"换台机器/清目录就配不起来"——这里显式注入，让配置可复现。
if (WIN32 AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/third_party/pthreads4w/install)
  list(APPEND CMAKE_PREFIX_PATH ${CMAKE_CURRENT_SOURCE_DIR}/third_party/pthreads4w/install)
endif()

# ---- glfw ----
set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
if (EXISTS ${FR_ROOT}/third_party/glfw/CMakeLists.txt)
  set(GLFW_DIR ${FR_ROOT}/third_party/glfw)
  add_subdirectory(${GLFW_DIR} build-glfw EXCLUDE_FROM_ALL)
else()
  FetchContent_Declare(glfw GIT_REPOSITORY https://github.com/glfw/glfw.git GIT_TAG 3.4)
  FetchContent_MakeAvailable(glfw)
endif()

# ---- glfw 补丁源（d90：Wayland 原生窗口移动）----
# 规则 8：third_party/ 只读 —— 不改 GLFW 源码，改为向 glfw 目标追加我方一个 .c。
# 编进 glfw 目标（而非 flashrec）是刻意的：只有这样才继承 GLFW 的内部包含目录、
# 平台宏与 wayland-scanner 生成的协议头，从而能直接用 _glfw 全局状态。
# 仅 Wayland 后端构建时需要；X11 / Win32 有真正的 glfwSetWindowPos，用不上。
if (UNIX AND NOT APPLE AND GLFW_BUILD_WAYLAND)
  target_sources(glfw PRIVATE ${FR_ROOT}/src/platform/glfw_wayland_move.c)
  set(FR_HAVE_WL_MOVE ON)
endif()

# ---- spdlog ----
set(SPDLOG_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_BENCH OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_WARNINGS OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_SHARED OFF CACHE BOOL "" FORCE)
if (EXISTS ${FR_ROOT}/third_party/spdlog/CMakeLists.txt)
  add_subdirectory(${FR_ROOT}/third_party/spdlog build-spdlog EXCLUDE_FROM_ALL)
else()
  FetchContent_Declare(spdlog GIT_REPOSITORY https://github.com/gabime/spdlog.git GIT_TAG v1.14.1)
  FetchContent_MakeAvailable(spdlog)
endif()

# ---- libcurl（v0.6.4 d449：自动更新 HTTP，双平台源码构建）----
# Windows 走 Schannel（系统证书库，不新增运行库依赖）；Linux 走 OpenSSL（系统 CA）。
# 只保留 HTTP(S)：其余协议、HTTP/2、压缩、文档与测试全部关闭，控制体积与配置依赖。
# 钉 git tag 而非预编译滚动资产（d445 教训：上游会清理旧 release asset）。
set(BUILD_CURL_EXE OFF CACHE BOOL "" FORCE)
set(BUILD_LIBCURL_DOCS OFF CACHE BOOL "" FORCE)
set(ENABLE_CURL_MANUAL OFF CACHE BOOL "" FORCE)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(CURL_DISABLE_INSTALL ON CACHE BOOL "" FORCE)
set(CURL_ENABLE_SSL ON CACHE BOOL "" FORCE)
set(CURL_ZLIB OFF CACHE BOOL "" FORCE)
set(CURL_BROTLI OFF CACHE BOOL "" FORCE)
set(CURL_ZSTD OFF CACHE BOOL "" FORCE)
set(USE_NGHTTP2 OFF CACHE BOOL "" FORCE)
set(CURL_USE_LIBPSL OFF CACHE BOOL "" FORCE)
set(CURL_USE_LIBSSH2 OFF CACHE BOOL "" FORCE)
set(CURL_USE_LIBSSH OFF CACHE BOOL "" FORCE)
set(USE_LIBIDN2 OFF CACHE BOOL "" FORCE)
set(CURL_DISABLE_ALTSVC ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_AWS ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_COOKIES ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_DICT ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_DOH ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_FILE ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_FTP ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_GOPHER ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_HSTS ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_HTTP_AUTH ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_IMAP ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_IPFS ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_LDAP ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_LDAPS ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_MIME ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_MQTT ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_NETRC ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_POP3 ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_PROGRESS_METER ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_RTSP ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_SMTP ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_TELNET ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_TFTP ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_WEBSOCKETS ON CACHE BOOL "" FORCE)
if (WIN32)
  set(CURL_USE_SCHANNEL ON CACHE BOOL "" FORCE)
  set(CURL_USE_OPENSSL OFF CACHE BOOL "" FORCE)
else()
  set(CURL_USE_OPENSSL ON CACHE BOOL "" FORCE)
  set(CURL_USE_SCHANNEL OFF CACHE BOOL "" FORCE)
endif()
if (EXISTS ${FR_ROOT}/third_party/curl/CMakeLists.txt)
  add_subdirectory(${FR_ROOT}/third_party/curl build-curl EXCLUDE_FROM_ALL)
else()
  FetchContent_Declare(curl GIT_REPOSITORY https://github.com/curl/curl.git
                            GIT_TAG curl-8_23_0)
  FetchContent_MakeAvailable(curl)
endif()

# ---- pupnp (libupnp) ----
set(UPNP_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(UPNP_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)

# 多网卡补丁（v0.5.0，见 MULTI_NIC_PLAN.md）：必须在 add_subdirectory **之前**应用，
# 否则首次编译拿到的还是未打补丁的源码。开关 -DFR_MULTI_IF=OFF 可整体关闭。
# 双向/幂等/唯一性判定统一在 cmake/pupnp_patch_util.cmake；可先用
# python tools/pupnp_patch_check.py 做不开构建系统的锚点校验。
include(${CMAKE_CURRENT_LIST_DIR}/pupnp_multi_if.cmake)
fr_apply_pupnp_multi_if()

# HTTP 入口日志（原 d22 的手工补丁，本版纳入机制）：独立模块、独立开关
# FR_HTTP_TRACE，与 FR_MULTI_IF 解耦 —— 目的是消灭"重拉依赖后补丁静默丢失、
# log_http_entry 变哑开关"这一类问题。
include(${CMAKE_CURRENT_LIST_DIR}/pupnp_http_trace.cmake)
fr_apply_pupnp_http_trace()

# 请求原文「收件箱」（d144）：独立模块、独立开关 FR_SOAP_INBOX。与 FR_HTTP_TRACE 的分工是
# 一行摘要 vs 整段原文 —— 前者体积小可长开，后者用于取证。挂点在 dispatch_request 的
# **第一条语句**，比任何内部逻辑都早，因此不可能被下游分支吞掉。
include(${CMAKE_CURRENT_LIST_DIR}/pupnp_soap_inbox.cmake)
fr_apply_pupnp_soap_inbox()

if (EXISTS ${FR_ROOT}/third_party/pupnp/CMakeLists.txt)
  add_subdirectory(${FR_ROOT}/third_party/pupnp build-pupnp EXCLUDE_FROM_ALL)
  set(UPNP_LIBS upnp_static ixml_static)
  if (FR_MULTI_IF)
    # 我方多网卡模块编进 pupnp 静态库（与 d90 对 glfw 的做法同理：规则 8 只允许追加
    # 我方源文件，不就地改第三方）；include 目录让第三方源码能 #include "platform/net_if.h"
    target_sources(upnp_static PRIVATE ${FR_ROOT}/src/platform/net_if.c)
    target_include_directories(upnp_static PRIVATE ${FR_ROOT}/src)
    # ⚠️ 必须补 /utf-8：根 CMakeLists 只给 flashrec 目标设了它，而 net_if.c 带中文注释，
    # 在 MSVC 默认代码页(936)下会被误解析（C4819 → 后续代码被吞 → 一堆莫名其妙的
    # C2071/C2065/C1004）。pupnp 自身是纯 ASCII，加此项无副作用。
    target_compile_options(upnp_static PRIVATE $<$<C_COMPILER_ID:MSVC>:/utf-8>)
  endif()
  # d420 精神的延续（GCC 侧）：pupnp 1.14.x 在 gcc -O2 下有三处 -Wformat-truncation
  # （miniserver.c:217/227、urlconfig.c:201，均为 snprintf 截断启发式误报）。第三方
  # 只读（规则 8），警告在构建层压掉；MSVC 无此诊断，无需处理。
  target_compile_options(upnp_static PRIVATE
      $<$<C_COMPILER_ID:GNU,Clang>:-Wno-format-truncation>)
else()
  FetchContent_Declare(pupnp GIT_REPOSITORY https://github.com/pupnp/pupnp.git GIT_TAG branch-1.14.x)
  FetchContent_MakeAvailable(pupnp)
  set(UPNP_LIBS upnp_static ixml_static)
endif()

# ---- glad（GL 3.3 loader，tools/fetch_deps.sh 离线生成）----
if (EXISTS ${FR_ROOT}/third_party/glad/src/gl.c)
  set(GLAD_INCLUDE_DIR ${FR_ROOT}/third_party/glad/include)
  add_library(glad STATIC ${FR_ROOT}/third_party/glad/src/gl.c)
  target_include_directories(glad PUBLIC ${GLAD_INCLUDE_DIR})
else()
  message(FATAL_ERROR "缺 third_party/glad —— 先执行: bash tools/fetch_deps.sh")
endif()

# ---- nanovg（无 CMakeLists，源码直接编进目标）----
if (EXISTS ${FR_ROOT}/third_party/nanovg/src/nanovg.c)
  set(NANOVG_INCLUDE_DIR ${FR_ROOT}/third_party/nanovg/src)
else()
  FetchContent_Declare(nanovg GIT_REPOSITORY https://github.com/memononen/nanovg.git GIT_TAG master)
  FetchContent_MakeAvailable(nanovg)
  set(NANOVG_INCLUDE_DIR ${nanovg_SOURCE_DIR}/src)
endif()

# ---- libmpv 已整体退场（d54x：GStreamer 全量替换，零 mpv 依赖）----
# 播放/缩略图/可播性探测三处 mpv 实例全部改由 GStreamer 承担，见 cmake/gstreamer.cmake。

# ---- UxPlay lib（内嵌 AirPlay，d237）----
# 必须在最后：它依赖上面已经定好的 FR_ROOT，且它导出的 FR_AIRPLAY_SOURCES /
# uxplay_airplay 目标由根 CMakeLists 消费。
include(${CMAKE_CURRENT_LIST_DIR}/uxplay.cmake)

# 请求原文收件箱（d242，M1 诊断设施）：构建期锚点补丁，必须在 uxplay.cmake 之后
# （它需要 FR_AIRPLAY 的判定），也必须在 add_subdirectory 编译之前（本项目静态库
# 是直接 add_library 加源文件，Configure 阶段就会读盘 ⇒ 顺序天然正确）。
include(${CMAKE_CURRENT_LIST_DIR}/airplay_inbox.cmake)
fr_apply_airplay_inbox()

# —— UxPlay 镜像补丁（d315）：空 type-0x01 包不再判死 ——
# 真机实证（2026-10-05，iPhone17,1）：即便已广播 features bit42（h265=true），
# iPhone 仍会间歇发出 payload_size==0 的 type-0x01 包；UxPlay 原判词（日志里
# 的「非 h264 且未置 bit42」）只是作者猜测，按致命处理 ⇒ unsupported_codec ⇒
# conn_reset ⇒ 整条镜像秒死（21:13/21:28/22:08/22:18 四次「投屏全灭」都是它，
# 与 h265 开关无关）。处置：记日志、丢本包、继续收流 —— 后续 type-0x00 视频
# 包正常到达即恢复；若真是不可解的流，既有的「500ms 无视频帧 → 纯音频回退」
# 照常兜底，不比现在更差。
option(FR_AIRPLAY_MIRROR_EMPTY01_PATCH "UxPlay 镜像补丁：空 type-0x01 包不判死" ON)
set(_mirror01_enable ${FR_AIRPLAY_MIRROR_EMPTY01_PATCH})
if (NOT FR_AIRPLAY)
  set(_mirror01_enable OFF)  # AirPlay 整体关掉时强制还原，源码树不留半补丁状态
endif()
fr_patch_toggle_file(${_mirror01_enable}
  "${FR_ROOT}/third_party/uxplay/lib/raop_rtp_mirror.c"
  "uxplay 镜像补丁"
  "lib/raop_rtp_mirror.c 空 type-0x01 包"
  [=[
                if (payload_size == 0) {
                    logger_log(raop_rtp_mirror->logger, LOGGER_ERR, "raop_rtp_mirror: received type 0x01 packet with no payload:\n"
                               "this indicates non-h264 video but Airplay features bit 42 (SupportsScreenMultiCodec) is not set\n"
                               "use startup option \"-h265\" to set this bit and support h265 (4K) video");
                    unsupported_codec = true;
                    break;
                }]=]
  [=[
                if (payload_size == 0) {
                    /* FLASHREC-PATCH d315 (cmake/deps.cmake): an empty type-0x01
                     * packet is NOT fatal. Field evidence (2026-10-05, iPhone17,1):
                     * it arrives intermittently even with features bit 42
                     * advertised, so the original guess logged below
                     * ("non-h264 without bit42") does not hold. Killing the
                     * mirror tears down the whole session while the phone keeps
                     * streaming. Log and carry on. */
                    logger_log(raop_rtp_mirror->logger, LOGGER_WARNING,
                               "raop_rtp_mirror: empty type-0x01 packet ignored (FLASHREC d315), keep stream");
                    break;
                }]=]
  "AIRPLAY_EMBED_PLAN.md")

# —— UxPlay 音频补丁（d581，取代 d578）：头部断档改为「有时限的跳过」 ——
# d578 只按**帧数**判断（连续缺 30 帧才跳），且跳过去的那格不保证已填充。真机二次实证
# （2026-11-30 12:05:17.594，iPhone17,1）：只发生 1 次跳，随后整整 2.78s 无声，然后
# ~300 帧在 11ms 内一次排空（「音频时线修正：偏离 -3242ms」）。
# 256 帧 × 10.9ms = 2.79s —— 卡住的是 `entry_count < RAOP_BUFFER_LENGTH` 这条"等 resend"
# 分支：跳完之后头部仍留着一段 1..29 帧的**永久空洞**（切内容时旧 seqnum 的包在发送端已
# 不存在，resend 永远无人应答），帧数阈值够不到、跳也跳不过去，于是一直等到缓冲区写满，
# 再把积压一次性吐出来（听感 = 静音几秒 + 一段挤在一起的怪音）。
# 新策略（任何大小的永久空洞都能在 ~100ms 内恢复）：
#   1) 向前扫描找到**第一个已填充**条目；
#   2) 距离 > fr_gap_skip 帧，或头部连续未填充超过 fr_wait_us（resend 无人应答）→ 跳过去；
#   3) 绝不跳到未填充条目 —— 跳一次必须前进；
#   4) 前方一个填充条目都没有 → 头部直接对齐 last_seqnum，否则永远卡住；
#   5) 其余情况仍按原逻辑等 resend（真实抖动只有 1–3 帧，iPhone 三重发送 ~30ms 内补齐）。
option(FR_AIRPLAY_RAOP_GAP_PATCH "UxPlay 音频补丁：seqnum 头部断档有时限跳过" ON)
set(_raop_gap_enable ${FR_AIRPLAY_RAOP_GAP_PATCH})
if (NOT FR_AIRPLAY)
  set(_raop_gap_enable OFF)  # AirPlay 整体关掉时强制还原，源码树不留半补丁状态
endif()
# (a) 声明头部缺失计时器（函数级 static：dequeue 只被单条 RTP 音频线程驱动）
fr_patch_toggle_file(${_raop_gap_enable}
  "${FR_ROOT}/third_party/uxplay/lib/raop_buffer.c"
  "uxplay 音频补丁"
  "lib/raop_buffer.c dequeue 头部缺失计时器"
  [=[
    assert(raop_buffer);

    /* Calculate number of entries in the current buffer */]=]
  [=[
    assert(raop_buffer);

    /* FLASHREC-PATCH d581 (cmake/deps.cmake): monotonic clock for the head-missing
     * wait in the gap-jump block below. A function-level static is enough here: the
     * dequeue path is driven by one RTP audio thread, and it is cleared whenever the
     * head is present again (see the end of the resend branch). */
    static uint64_t fr_head_since_us = 0;

    /* Calculate number of entries in the current buffer */]=]
  "AIRPLAY_EMBED_PLAN.md")
# (b) dequeue 的头部断档判定
fr_patch_toggle_file(${_raop_gap_enable}
  "${FR_ROOT}/third_party/uxplay/lib/raop_buffer.c"
  "uxplay 音频补丁"
  "lib/raop_buffer.c dequeue 头部断档跳过"
  [=[
    if (no_resend) {
        /* If we do no resends, always return the first entry */
    } else if (!entry->filled) {
        /* Check how much we have space left in the buffer */
        if (entry_count < RAOP_BUFFER_LENGTH) {
            /* Return nothing and hope resend gets on time */
            return NULL;
        }
        /* Risk of buffer overrun, return empty buffer */
    }]=]
  [=[
    if (no_resend) {
        /* If we do no resends, always return the first entry */
    } else if (!entry->filled) {
        /* FLASHREC-PATCH d581 (cmake/deps.cmake): time-bounded head-gap jump.
         *
         * d578 jumped only after 30 consecutive missing frames, and the landing
         * entry was not checked for being filled. Field evidence (2026-11-30
         * 12:05:17.594, iPhone17,1): exactly one jump, then 2.78 s of silence,
         * then ~300 queued frames drained in 11 ms ("audio timeline drift
         * -3242 ms"). 256 entries x 10.9 ms = 2.79 s, i.e. the stall was the
         * "wait for resend until the buffer is full" branch: after the jump a
         * 1..29 frame permanent hole remained at the head (the sender no longer
         * has those seqnums, so no resend can ever answer), which is below the
         * frame threshold and therefore waited until the whole buffer filled up.
         *
         * This version bounds the wait by TIME, so a permanent hole of any size
         * recovers within ~100 ms instead of seconds. */
        const int fr_gap_skip = 8;          /* ~87 ms of AAC-ELD frames */
        const uint64_t fr_wait_us = 80000;  /* 80 ms: one resend round-trip */
#if defined(_WIN32) || defined(WIN32)
        const uint64_t fr_now_us = (uint64_t) GetTickCount64() * 1000ULL;
#else
        struct timeval fr_tv;
        gettimeofday(&fr_tv, NULL);  /* wall clock is fine for an 80 ms window */
        const uint64_t fr_now_us =
            (uint64_t) fr_tv.tv_sec * 1000000ULL + (uint64_t) fr_tv.tv_usec;
#endif
        unsigned short fr_scan = raop_buffer->first_seqnum;
        int fr_gap = 0;
        int fr_found;
        while (seqnum_cmp(fr_scan, raop_buffer->last_seqnum) <= 0) {
            if (raop_buffer->entries[fr_scan % RAOP_BUFFER_LENGTH].filled) {
                break;
            }
            fr_scan++;
            fr_gap++;
        }
        fr_found = (seqnum_cmp(fr_scan, raop_buffer->last_seqnum) <= 0);
        if (fr_head_since_us == 0) {
            fr_head_since_us = fr_now_us;
        }
        if (fr_found && (fr_gap > fr_gap_skip ||
                         fr_now_us - fr_head_since_us >= fr_wait_us)) {
            const unsigned int fr_waited_ms =
                (unsigned int) ((fr_now_us - fr_head_since_us) / 1000ULL);
            raop_buffer->first_seqnum = fr_scan;
            entry = &raop_buffer->entries[fr_scan % RAOP_BUFFER_LENGTH];
            fr_head_since_us = 0;
            logger_log(raop_buffer->logger, LOGGER_INFO,
                       "raop_buffer: head gap of %d frames (%u ms wait), jump to seqnum %u, buffer %d entries (FLASHREC d581)",
                       fr_gap, fr_waited_ms, (unsigned) fr_scan, (int) entry_count);
        } else if (!fr_found) {
            /* Nothing filled ahead: slip the head to the newest point, otherwise the
             * stream would stall until the buffer overruns (the d578 behaviour). */
            raop_buffer->first_seqnum = raop_buffer->last_seqnum;
            fr_head_since_us = 0;
            logger_log(raop_buffer->logger, LOGGER_INFO,
                       "raop_buffer: no filled entry ahead, resync head to seqnum %u (FLASHREC d581)",
                       (unsigned) raop_buffer->last_seqnum);
            return NULL;
        } else if (entry_count < RAOP_BUFFER_LENGTH) {
            /* Small, young gap: return nothing and hope resend gets on time */
            return NULL;
        } else {
            /* Risk of buffer overrun while the wait clock is still young: drop the
             * head so the next call re-scans (never spin on the same entry). */
            raop_buffer->first_seqnum += 1;
            return NULL;
        }
    }

    /* Head is present again: clear the head-missing clock (FLASHREC d581). */
    if (entry->filled) {
        fr_head_since_us = 0;
    }]=]
  "AIRPLAY_EMBED_PLAN.md")
