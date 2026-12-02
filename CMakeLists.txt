cmake_minimum_required(VERSION 3.24)

# 版本号是打包的唯一来源（deb 文件名 / CPack 元数据 / .desktop）；改版本先改这里，
# 且必须与 ledger/INDEX.md 中状态为「进行中」的版本一致。
project(FlashRec VERSION 0.7.3 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

if (NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# 控制台子系统开关（仅开发期用：强制常驻控制台窗口）。
# 默认 OFF = Windows 子系统（双击不弹控制台），运行时用 `flashrec --console` 显示控制台；
# UTF-8 代码页由 src/platform/console.cpp 在控制台存在时统一设置（消除中文乱码）。
option(FLASHREC_CONSOLE "控制台子系统（开发期常驻控制台；默认关闭，运行时 --console）" OFF)

list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake)
include(deps)
include(gstreamer)

set(FR_SOURCES
  src/main.cpp
  src/app/config.cpp
  src/app/theme_loader.cpp   # d180：JSON 驱动皮肤加载（M1）
  src/app/event_bus.cpp
  src/app/i18n.cpp             # v0.6.2 d362：UI 文案多语言（zh-CN/en-US 内置表）
  src/app/log.cpp
  src/app/str_util.cpp
src/app/color.cpp            # d562：全库唯一颜色解析（皮肤/主题共用）
  src/dmr/dmr_device.cpp
  src/dmr/gena.cpp
  src/dmr/soap_util.cpp
  src/app/render_loop.cpp
  src/player/player_controller.cpp
  src/player/gst/gst_player.cpp      # GStreamer 后端（唯一播放实现，零 mpv）
  src/platform/gst_gl_context.cpp    # 平台 GL 上下文接管（GstGL 共享上下文）
  src/player/thumb_preview.cpp
  src/player/url_probe.cpp
  # v0.6.4 自动更新核心（纯逻辑，便于单测；HTTP/服务线程后续里程碑接入）
  src/update/http_client.cpp
  src/app/json.cpp        # d562：全库唯一 JSON 解析器（更新报文 + 皮肤共用）
  src/update/release_info.cpp
  src/update/version.cpp
  src/update/endpoint_policy.cpp   # d457：直连/代理候选、吞吐排名、粘滞、健康冷却
  src/update/detector.cpp          # d457：API → 清单 → Atom 检测链
  src/update/downloader.cpp        # d458：.part/.ready 续传下载与哈希校验
  src/update/verify.cpp            # d458：SHA-256（自包含）
  src/update/update_service.cpp    # d459：唯一工作线程 + 启动/4h 调度 + 快照
  src/platform/update_install.cpp  # d459：安装形态识别（Win 注册表 / AppImage / deb）
  src/ui/framebuffer.cpp
  src/ui/nanovg_gl_impl.cpp
  src/ui/regions.cpp
  src/ui/theme.cpp
  src/ui/widgets.cpp
  src/ui/views/chrome.cpp
  src/ui/views/empty_state.cpp
  src/ui/views/player_view.cpp
src/ui/views/visualizer.cpp  # d610：音频波纹六型绘制
  src/ui/views/update_dialog.cpp  # d460：自动更新弹窗（模态卡片）
  src/platform/gl_lock.cpp
  src/platform/console.cpp     # d163：运行时可申请控制台（--console）+ UTF-8 代码页
  src/platform/seh_guard.cpp   # d125：SEH 兜底（渲染链接住显卡驱动异常 → 自动降级 SW）
  src/platform/crash_dump.cpp
  src/platform/interaction.cpp
  src/platform/keep_awake.cpp
  src/platform/paths.cpp
  src/platform/clipboard.cpp
  src/platform/single_instance.cpp
  src/platform/autostart.cpp  # 开机启动（d437）：Win Run 键 / Linux XDG autostart
  src/platform/window_glfw.cpp
  src/platform/file_io.cpp   # d569：整文件读取唯一实现（config/皮肤/autostart/main 共用）
  src/platform/net_if.c   # 多网卡（d109）：接口枚举 / 按对端选本机 IP（也被 upnp_static 编译一份）
  src/platform/net_watch.cpp  # ★d510：网络变化被动监听（Win NotifyIpInterfaceChange / Linux netlink）
  third_party/nanovg/src/nanovg.c
)
if (WIN32)
  list(APPEND FR_SOURCES src/platform/tray_win32.cpp)  # 托盘（d81）：Shell_NotifyIcon + 原生菜单
  list(APPEND FR_SOURCES src/platform/app.rc)          # d193：exe 内嵌图标（快捷方式/任务栏取它）
  # ★d665：版本资源（FileDescription/CompanyName/FileVersion…）。任务管理器「启动应用」列表
  # 的名称列取 FileDescription、发布者列取 CompanyName，缺失就退化成文件名 + 空白。
  # 版本号由 project(VERSION) 单向下发，模板不重复版本真值。
  set(FR_VERSION_RC "${CMAKE_CURRENT_BINARY_DIR}/fr_version.rc")
  configure_file("${CMAKE_CURRENT_SOURCE_DIR}/src/platform/version.rc.in" "${FR_VERSION_RC}" @ONLY)
  list(APPEND FR_SOURCES ${FR_VERSION_RC})
else()
  list(APPEND FR_SOURCES src/platform/tray_linux.cpp)    # 托盘入口（d84）：SNI 优先 + XEmbed 兜底
  list(APPEND FR_SOURCES src/platform/tray_xembed_linux.cpp)
  # SNI 后端（d84，sd-bus/libsystemd）：缺 libsystemd-dev 时自动裁剪，仅剩 XEmbed
  find_path(SYSTEMD_INCLUDE_DIR systemd/sd-bus.h)
  find_library(SYSTEMD_LIBRARY NAMES systemd)
  if (SYSTEMD_INCLUDE_DIR AND SYSTEMD_LIBRARY)
    list(APPEND FR_SOURCES src/platform/tray_sni_linux.cpp)
    set(FR_HAVE_SNI ON)
  endif()
endif()

# ★d652：AirPlay 恒编入（见 cmake/deps.cmake 的 FORCE 定义），此处不再有开关分支。
# ★v0.6.1 d359：源码列表为空 = 依赖链某环静默失效（UxPlay 未 clone / 导出失败），
# 会编出「无 AirPlay 的发布包」且零告警（d358 真机「AirPlay 搜不到」即此坑）。
# 钉死：恒编入的前提下，源码必须真的存在，否则拒绝配置。
if ("${FR_AIRPLAY_SOURCES}" STREQUAL "")
  message(FATAL_ERROR
    "AirPlay 恒编入（d652）但 FR_AIRPLAY_SOURCES 为空 —— UxPlay 适配器导出失败或未执行 "
    "tools/fetch_deps.sh（third_party/uxplay 缺失）。本项目不允许产出无 AirPlay 的产物。")
endif()
list(APPEND FR_SOURCES ${FR_AIRPLAY_SOURCES})

if (FLASHREC_CONSOLE)
  add_executable(flashrec ${FR_SOURCES})
else()
  add_executable(flashrec WIN32 ${FR_SOURCES})
endif()

target_include_directories(flashrec PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${NANOVG_INCLUDE_DIR}
  ${GLAD_INCLUDE_DIR}
)

if (FR_HAVE_WL_MOVE)
  # d90：Wayland 原生窗口移动桥接已编入 glfw 目标，flashrec 侧启用调用
  # （见 src/platform/glfw_wayland_move.c 与 window_glfw.cpp::begin_system_move）
  target_compile_definitions(flashrec PRIVATE FLASHREC_HAVE_WL_MOVE)
endif()

# 版本号下发（d99）：main.cpp 的启动横幅与 UI 元信息都取它，避免再出现
# "project(VERSION) 是 0.4.0、启动日志却写死 v0.3.1" 这种双真值。
target_compile_definitions(flashrec PRIVATE FLASHREC_VERSION="${PROJECT_VERSION}")

# ★d652：FR_AIRPLAY 宏**无条件**定义 —— main.cpp 的 AirPlay 装配/主循环/退出序列
# 包在 #ifdef FR_AIRPLAY 内，宏恒定义即恒编入（不存在无 AirPlay 的构建）。
target_compile_definitions(flashrec PRIVATE FR_AIRPLAY)

if (MSVC)
  target_compile_options(flashrec PRIVATE /utf-8 /W3 /permissive- /Zi
      # /wd4068：第三方 pupnp 头（upnpapi.h）里有 #pragma GCC ...（GCC 专属），
      # MSVC 逐 TU 报 C4068"未知的杂注"。third_party 只读（工程规则 8），不能改
      # 源头；定向屏蔽此一条，不影响我们自己代码的真实警告。
      /wd4068)
  target_compile_definitions(flashrec PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
  if (NOT FLASHREC_CONSOLE)
    # 发布版在 MSVC 上必须显式指定入口点，否则链接失败。
    # add_executable(... WIN32 ...) 给的是 /SUBSYSTEM:WINDOWS，此时 CRT 的 exe_winmain.obj
    # 会去找 WinMain；而本项目的入口一直是普通 main()（src/main.cpp），于是：
    #   MSVCRT.lib(exe_winmain.obj) : error LNK2019: 无法解析的外部符号 WinMain
    #   bin\flashrec.exe : fatal error LNK1120: 1 个无法解析的外部符号
    # 关键区分：**子系统**决定"要不要分配控制台"，**入口点**决定"走哪条 CRT 启动路径"，
    # 两者可以解耦 —— 指定 mainCRTStartup 后仍是 GUI 子系统（用户双击不会先弹黑窗口），
    # 但 CRT 会去调 main()。MinGW 的 -mwindows 天然支持配 main()，所以这个坑只在 MSVC 上出现，
    # 而开发构建一直是 FLASHREC_CONSOLE=ON（控制台子系统），因此长期没被暴露。
    target_link_options(flashrec PRIVATE /ENTRY:mainCRTStartup)
  endif()
else()
  target_compile_options(flashrec PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()

# ---- 第三方源码降噪（MSVC /w，gcc -w）----
set_source_files_properties(third_party/nanovg/src/nanovg.c PROPERTIES COMPILE_OPTIONS
  "$<$<C_COMPILER_ID:MSVC>:/w>$<$<NOT:$<C_COMPILER_ID:MSVC>>:-w>")

target_link_libraries(flashrec PRIVATE
  glad
  glfw
  spdlog::spdlog_header_only
  CURL::libcurl
  ${UPNP_LIBS}
  fr_gst
)
# GStreamer 运行期部署（Windows：DLL + 插件白名单复制到产物旁；Linux 用系统包）
fr_gst_deploy(flashrec)
if (FR_AIRPLAY)
  # 链接顺序：flashrec ← cast/*.cpp ← uxplay_airplay ← OpenSSL::Crypto plist pthread
  target_link_libraries(flashrec PRIVATE uxplay_airplay)
endif()
if (WIN32)
  target_link_libraries(flashrec PRIVATE
    opengl32 gdi32 shell32 comctl32 dwmapi user32 ws2_32 iphlpapi winmm dbghelp
    dxva2 advapi32)  # d186：DDC/CI 读屏电源模式（VCP 0xD6）；d459：更新形态读注册表
else()
  find_package(Threads REQUIRED)
  find_package(X11 REQUIRED)                     # global_cursor 用 XQueryPointer（d39）
  target_include_directories(flashrec PRIVATE ${X11_INCLUDE_DIR})
  target_link_libraries(flashrec PRIVATE Threads::Threads ${CMAKE_DL_LIBS} ${X11_X11_LIB}
                                          ${X11_Xext_LIB})  # Xext：托盘图标形状掩码（d81）
  # d660：Wayland 后端的 GL 上下文只能从 EGL 取（glfwGetEGLContext 恒 NULL），
  #   平台层直接调 eglGetCurrentContext/eglGetCurrentDisplay。
  find_library(FR_EGL_LIB NAMES EGL)
  if (NOT FR_EGL_LIB)
    message(FATAL_ERROR "找不到 libEGL —— Wayland 下 GL 上下文必须走 EGL（装 libegl-dev）")
  endif()
  target_link_libraries(flashrec PRIVATE ${FR_EGL_LIB})
  if (FR_HAVE_SNI)
    target_include_directories(flashrec PRIVATE ${SYSTEMD_INCLUDE_DIR})
    target_link_libraries(flashrec PRIVATE ${SYSTEMD_LIBRARY})
    target_compile_definitions(flashrec PRIVATE FLASHREC_HAVE_SNI)  # 托盘入口启用 SNI 探测（d84）
  endif()
endif()

if (WIN32)
  if (FR_AIRPLAY)
    # OpenSSL/libplist DLL 清单由 cmake/uxplay.cmake 导出 —— 打包侧同一份清单。
    foreach (FR_DLL IN LISTS FR_AIRPLAY_DLLS)
      add_custom_command(TARGET flashrec POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${FR_DLL} $<TARGET_FILE_DIR:flashrec>
        COMMENT "copy ${FR_DLL}"
      )
    endforeach()
  endif()
endif()

# assets 跟随 exe（便携布局）
add_custom_command(TARGET flashrec POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_CURRENT_SOURCE_DIR}/assets $<TARGET_FILE_DIR:flashrec>/assets
  COMMENT "copy assets"
)

# ---- ★d495：便携版自动换装助手（独立进程，d474 决议落地）----
# 纯 Win32 C、零第三方依赖；解压用系统 tar.exe。Windows 文件锁语义（运行中 exe
# 不可删/覆盖）决定便携换装只能由第三方进程在主进程死后完成；Linux 无此锁，
# 不需要对等物（AppImage=d461 shell 助手 / deb=d473 pkexec）—— 平台分治。
if (WIN32)
  add_executable(flashrec_swap WIN32 src/platform/portable_swap_helper.c)
  target_compile_definitions(flashrec_swap PRIVATE
    _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
  target_compile_options(flashrec_swap PRIVATE /utf-8 /W3)
  target_link_options(flashrec_swap PRIVATE /ENTRY:wmainCRTStartup)
  target_link_libraries(flashrec_swap PRIVATE shell32)
  install(TARGETS flashrec_swap RUNTIME DESTINATION .)
endif()

# ---- 安装布局（d95）----
# Windows：便携布局 —— exe + dll + assets 同目录，解压即用（install 前缀根）。
# Linux  ：FHS 布局 —— exe 进 <prefix>/bin，assets 进 <prefix>/share/flashrec/assets。
#   这是 deb / AppImage 的前提（打包根必须是 /usr），路径靠 src/platform/paths.cpp 里
#   新增的 "<exe>/../share/flashrec/assets" 搜索位配对，dev 便携布局不受影响。
if (WIN32)
  install(TARGETS flashrec RUNTIME DESTINATION .)
  # pupnp 在 Windows 上用 pthreads4w，运行期要 pthreadVC3.dll（exe 的 import 表里有它，
  # 漏了症状是双击无反应 / 0xC0000135）。开发树靠 build/ 里已有的副本，发布包必须显式装。
  if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/pthreads4w/install/bin/pthreadVC3.dll")
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/third_party/pthreads4w/install/bin/pthreadVC3.dll"
            DESTINATION .)
  elseif (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/pthreads4w/install/lib/pthreadVC3.dll")
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/third_party/pthreads4w/install/lib/pthreadVC3.dll"
            DESTINATION .)
  endif()
  if (FR_AIRPLAY)
    install(FILES ${FR_AIRPLAY_DLLS} DESTINATION .)  # libcrypto-3-x64.dll / plist-2.0.dll
  endif()
  # 便携布局：exe + assets/ + GStreamer 运行期（依赖 dll 同目录、插件进
  # lib/gstreamer-1.0/）同目录，解压即用（tools/package_windows.sh 直接用这条规则
  # 出 ZIP，不手工罗列文件 —— 手工列表迟早和这里漂移）。
  # 与 UNIX 分支同样排除两样「不该进包」的东西：
  #   .gitkeep  —— 占位文件，只是噪音
  #   linux/    —— .desktop 模板，是 Linux 构建期的输入，Windows 包里无意义
  install(DIRECTORY assets/ DESTINATION assets
          PATTERN ".gitkeep" EXCLUDE
          PATTERN "linux" EXCLUDE)
  fr_gst_install()
elseif (UNIX AND NOT APPLE)
  install(TARGETS flashrec RUNTIME DESTINATION bin)
  # assets 路径与 src/platform/paths.cpp 的 "<exe>/../share/flashrec/assets" 搜索位配对。
  # 排除两样「源码树专用、不该进包」的东西：
  #   .gitkeep        —— 占位文件，装进包只是噪音
  #   linux/          —— .desktop 模板，构建期输入，已由 linux_desktop.cmake 消费
  install(DIRECTORY assets/ DESTINATION share/flashrec/assets
          PATTERN ".gitkeep" EXCLUDE
          PATTERN "linux" EXCLUDE)
  # d93：桌面集成项（.desktop + hicolor 图标）—— Wayland 任务栏图标唯一来源
  include(linux_desktop)
  # d96：CPack DEB（deb 元数据 + 依赖推导），只为 .deb 服务
  include(packaging)
else()
  install(TARGETS flashrec RUNTIME DESTINATION .)
  install(DIRECTORY assets/ DESTINATION assets)
endif()

# ---- 开发期 C++ 单元测试（默认关，发布构建不产出测试二进制）----
option(FLASHREC_BUILD_TESTS "构建 C++ 单元测试（开发期）" OFF)
if (FLASHREC_BUILD_TESTS)
  enable_testing()
  add_executable(update_tests
    tests/update_tests.cpp
    src/app/config.cpp
    src/update/http_client.cpp
    src/app/json.cpp        # d562：全库唯一 JSON 解析器（更新报文 + 皮肤共用）
    src/update/release_info.cpp
    src/update/version.cpp
    src/update/endpoint_policy.cpp
    src/update/detector.cpp
    src/update/downloader.cpp
    src/update/verify.cpp
    src/update/update_service.cpp
    src/platform/update_install.cpp
    src/platform/paths.cpp
    src/platform/file_io.cpp   # d569：config.cpp 的整文件读取依赖
  )
  target_include_directories(update_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(update_tests PRIVATE spdlog::spdlog_header_only CURL::libcurl)
  if (WIN32)
    target_link_libraries(update_tests PRIVATE advapi32)
  endif()
  if (MSVC)
    target_compile_options(update_tests PRIVATE /utf-8 /W3)
    target_compile_definitions(update_tests PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
  endif()
  add_test(NAME update_tests COMMAND update_tests)
endif()
