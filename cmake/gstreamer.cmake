# GStreamer 依赖（规格 GSTREAMER_PLAYER_PLAN.md §四）
#
# 目标：给 flashrec 提供 gstreamer/app/video/gl/audio 五个库的头文件与链接，
# 并（Windows）把运行期 DLL + 插件目录复制到产物旁边，做到解压即用。
#
# 发现顺序：
#   1) 显式 `-DGST_ROOT=<...>/1.0/msvc_x86_64`
#   2) 环境变量 GST_ROOT
#   3) 仓库内管理式解包 third_party/gstreamer/1.0/msvc_x86_64
#   4) pkg-config（Linux 发行版包）
#
# 注意：GStreamer 的 gl 头文件依赖 `${GST_ROOT}/lib/gstreamer-1.0/include`
# （gstglconfig.h 是构建期生成物），少了会 fatal error C1083。

set(GST_ROOT "" CACHE PATH "GStreamer SDK 根（.../1.0/msvc_x86_64 或 /usr）")

set(_gst_candidates "")
if (GST_ROOT)
  list(APPEND _gst_candidates "${GST_ROOT}")
endif()
if (DEFINED ENV{GST_ROOT})
  list(APPEND _gst_candidates "$ENV{GST_ROOT}")
endif()
list(APPEND _gst_candidates
  "${FR_ROOT}/third_party/gstreamer/1.0/msvc_x86_64"
  "${FR_ROOT}/third_party/gstreamer/1.0/mingw_x86_64")

set(_gst_found "")
foreach (_cand IN LISTS _gst_candidates)
  if (EXISTS "${_cand}/include/gstreamer-1.0/gst/gst.h")
    set(_gst_found "${_cand}")
    break()
  endif()
endforeach()

if (_gst_found)
  set(GST_ROOT "${_gst_found}")
  message(STATUS "GStreamer SDK: ${GST_ROOT}")
  add_library(fr_gst INTERFACE)
  target_include_directories(fr_gst INTERFACE
    "${GST_ROOT}/include/gstreamer-1.0"
    "${GST_ROOT}/include/glib-2.0"
    "${GST_ROOT}/lib/glib-2.0/include"
    "${GST_ROOT}/lib/gstreamer-1.0/include")
  if (WIN32)
    target_link_directories(fr_gst INTERFACE "${GST_ROOT}/lib")
    target_link_libraries(fr_gst INTERFACE
      gstreamer-1.0 gstapp-1.0 gstvideo-1.0 gstgl-1.0 gstaudio-1.0 gstbase-1.0
      gobject-2.0 glib-2.0 gio-2.0)
  else()
    target_link_directories(fr_gst INTERFACE "${GST_ROOT}/lib")
    target_link_libraries(fr_gst INTERFACE
      gstreamer-1.0 gstapp-1.0 gstvideo-1.0 gstgl-1.0 gstaudio-1.0 gstbase-1.0
      gobject-2.0 glib-2.0 gio-2.0)
  endif()
  set(FR_GST_SDK ON)
else()
  find_package(PkgConfig REQUIRED)
  # d633：gio-2.0 必须显式列出 —— gst_player 用 GLib 的 GTlsBackend 打 TLS 探针，
  #   gstreamer 的 pkg-config Requires 不带 gio，Linux 链接会 undefined reference
  #   （g_tls_backend_get_default / g_tls_backend_supports_tls）。
  pkg_check_modules(GST REQUIRED IMPORTED_TARGET
    gstreamer-1.0 gstreamer-app-1.0 gstreamer-video-1.0 gstreamer-gl-1.0
    gstreamer-audio-1.0 gio-2.0)
  message(STATUS "GStreamer: pkg-config ${GST_VERSION}")
  add_library(fr_gst INTERFACE)
  target_link_libraries(fr_gst INTERFACE PkgConfig::GST)
  # d660：Wayland 后端下要 gst_gl_display_egl_new_with_egl_handle() 才能拿到
  #   产品窗口的 EGLDisplay（否则 fill_info 报 EGL_NOT_INITIALIZED）。
  #   该 .pc 由 Linux 发行版 gstreamer 包提供；缺失时自动退回 gst_gl_display_new()。
  pkg_check_modules(GST_GL_EGL QUIET gstreamer-gl-egl-1.0)
  if (GST_GL_EGL_FOUND)
    target_compile_definitions(fr_gst INTERFACE FLASHREC_GST_HAVE_EGL=1)
    message(STATUS "GStreamer: EGL display 构造器可用（Wayland）")
  endif()
  set(FR_GST_SDK OFF)
endif()

# ---- 运行期部署（Windows 便携布局）----
# exe 旁边的布局：
#   flashrec.exe
#   gstreamer-1.0.dll / gstapp-1.0.dll / glib-2.0.dll ...
#   lib/gstreamer-1.0/*.dll          ← 插件
# 插件目录由 src/platform/paths.cpp 的 gst_plugin_dir() 在 gst_init 前注入
# GST_PLUGIN_PATH_1_0，避免依赖注册表。
# 本函数必须在 add_executable(flashrec ...) 之后调用。
# 插件白名单：只带产品真正用到的（全量 1.26 插件 ~400MB，没必要）。
# 新增元素时把对应插件加进来，否则运行期会报 "no element"（日志里有
# "[GST] 缺少元素 <name>（打包白名单必查）"）。开发树 bin/ 的部署与
# 发布包 install 规则共用这一份清单，避免两处漂移。
set(FR_GST_PLUGINS
  gstcoreelements gstapp gstplayback gsttypefindfunctions
  gstvideoconvertscale gstaudioconvert gstaudioresample gstvolume gstautodetect
  gstwasapi gstwasapi2 gstisomp4 gstmatroska gstmpegtsdemux gstflv gstwavparse gstogg
  gstsoup gstcurl gstvideoparsersbad gstaudioparsers gstlibav gstgl
  gstd3d11 gstd3d12 gstnvcodec gstopengl)

function(fr_gst_deploy target)
  if (NOT WIN32 OR NOT FR_GST_SDK)
    return()
  endif()
  file(GLOB _gst_bin_dlls "${GST_ROOT}/bin/*.dll")
  foreach (_dll IN LISTS _gst_bin_dlls)
    get_filename_component(_name "${_dll}" NAME)
    add_custom_command(TARGET ${target} POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_dll}" "$<TARGET_FILE_DIR:${target}>/${_name}"
      COMMENT "copy ${_name}")
  endforeach()
  if (EXISTS "${GST_ROOT}/lib/gstreamer-1.0")
    foreach (_p IN LISTS FR_GST_PLUGINS)
      if (EXISTS "${GST_ROOT}/lib/gstreamer-1.0/${_p}.dll")
        add_custom_command(TARGET ${target} POST_BUILD
          COMMAND ${CMAKE_COMMAND} -E copy_if_different
                  "${GST_ROOT}/lib/gstreamer-1.0/${_p}.dll"
                  "$<TARGET_FILE_DIR:${target}>/lib/gstreamer-1.0/${_p}.dll"
          COMMENT "copy plugin ${_p}")
      else()
        message(STATUS "GStreamer 插件缺失（按需补）: ${_p}.dll")
      endif()
    endforeach()
  endif()
  # GIO 模块（TLS 后端）：lib/gio/modules/gioopenssl.dll。少了它 souphttpsrc
  # 无法处理 https（手机端 DLNA/AirPlay 源基本都是 https）。main 在 gst_init
  # 前把 GIO_MODULE_DIR 指向这里。
  if (EXISTS "${GST_ROOT}/lib/gio/modules")
    file(GLOB _gio_modules "${GST_ROOT}/lib/gio/modules/*.dll")
    if (_gio_modules)
      add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
                "$<TARGET_FILE_DIR:${target}>/lib/gio/modules"
        COMMENT "mkdir lib/gio/modules")
    endif()
    foreach (_m IN LISTS _gio_modules)
      add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_m}"
                "$<TARGET_FILE_DIR:${target}>/lib/gio/modules/"
        COMMENT "copy gio module ${_m}")
    endforeach()
  endif()
endfunction()

# 发布包安装布局（Windows 便携）：cmake --install 暂存目录里必须有运行期
# GStreamer —— exe + 依赖 dll 同目录、插件进 lib/gstreamer-1.0/。
# 开发树由 fr_gst_deploy 的 POST_BUILD 复制，这里补 install 规则给打包脚本用；
# 两者共用 FR_GST_PLUGINS，避免"开发能跑、打出来的包起不来"。
function(fr_gst_install)
  if (NOT WIN32 OR NOT FR_GST_SDK)
    return()
  endif()
  file(GLOB _gst_install_dlls "${GST_ROOT}/bin/*.dll")
  if (_gst_install_dlls)
    install(FILES ${_gst_install_dlls} DESTINATION .)
  endif()
  foreach (_p IN LISTS FR_GST_PLUGINS)
    if (EXISTS "${GST_ROOT}/lib/gstreamer-1.0/${_p}.dll")
      install(FILES "${GST_ROOT}/lib/gstreamer-1.0/${_p}.dll"
              DESTINATION lib/gstreamer-1.0)
    endif()
  endforeach()
  if (EXISTS "${GST_ROOT}/lib/gio/modules")
    file(GLOB _gio_install_modules "${GST_ROOT}/lib/gio/modules/*.dll")
    if (_gio_install_modules)
      install(FILES ${_gio_install_modules} DESTINATION lib/gio/modules)
    endif()
  endif()
endfunction()
