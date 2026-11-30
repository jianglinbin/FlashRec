cmake_minimum_required(VERSION 3.24)
project(gst_spike LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# M0 spike：只为验证 GSTREAMER_PLAYER_PLAN.md §5.1 的 4 条红线。
# 不接入产品构建，产物落在 build/gst_spike（build/ 已 gitignore）。
if(NOT DEFINED GST_ROOT)
  if(DEFINED ENV{GSTREAMER_1_0_ROOT_MSVC_X86_64})
    set(GST_ROOT "$ENV{GSTREAMER_1_0_ROOT_MSVC_X86_64}")
  else()
    set(GST_ROOT "C:/gstreamer/1.0/msvc_x86_64")
  endif()
endif()
message(STATUS "GST_ROOT = ${GST_ROOT}")

set(GST_INCLUDE_DIRS
  ${GST_ROOT}/include
  ${GST_ROOT}/include/gstreamer-1.0
  ${GST_ROOT}/include/glib-2.0
  ${GST_ROOT}/lib/glib-2.0/include
  # gstglconfig.h 由构建期生成，落在 lib/gstreamer-1.0/include（不在 include/ 下）
  ${GST_ROOT}/lib/gstreamer-1.0/include)
set(GST_LIB_DIRS ${GST_ROOT}/lib ${GST_ROOT}/lib/gstreamer-1.0)

add_executable(gst_spike src/spike.cpp)
target_include_directories(gst_spike PRIVATE ${GST_INCLUDE_DIRS})
target_link_directories(gst_spike PRIVATE ${GST_LIB_DIRS})
target_link_libraries(gst_spike PRIVATE
  gstreamer-1.0 gstapp-1.0 gstbase-1.0 gstvideo-1.0 gstaudio-1.0 gstpbutils-1.0
  gobject-2.0 glib-2.0)
if(MSVC)
  target_compile_options(gst_spike PRIVATE /utf-8 /W3 /wd4068)
  target_compile_definitions(gst_spike PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
endif()

# ---- M1a 硬门禁探针：GstGL 复用应用已有 WGL 上下文（GLFW/HGLRC）----
# 复用产品同一套 GLFW（third_party 只读）+ 同一版 GStreamer，结论才能外推到产品。
set(FR_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")
set(GLFW_DIR "${FR_ROOT}/third_party/glfw")
# glfw 静态库取产品构建树里的那份（third_party 只读，不在此重编）
set(GLFW_LIB "${FR_ROOT}/build/build-glfw/src/glfw3.lib")
add_executable(glshare src/glshare.cpp)
target_include_directories(glshare PRIVATE ${GST_INCLUDE_DIRS}
  "${GLFW_DIR}/include" "${FR_ROOT}/third_party/glad/include")
target_link_directories(glshare PRIVATE ${GST_LIB_DIRS})
target_link_libraries(glshare PRIVATE
  gstreamer-1.0 gstapp-1.0 gstvideo-1.0 gstgl-1.0 gobject-2.0 glib-2.0
  opengl32 gdi32 "${GLFW_LIB}")
if(MSVC)
  target_compile_options(glshare PRIVATE /utf-8 /W3 /wd4068)
  target_compile_definitions(glshare PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
endif()
