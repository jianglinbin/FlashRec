# 生成 M0 spike 测试素材（1080p/4K MP4 + TS + HLS）
# 用法：pwsh -File tools/gst_spike/gen_media.ps1 [-GstRoot <路径>] [-OutDir <目录>]
#
# 注意：所有 location 一律用正斜杠 —— 反斜杠经 PowerShell→cmd 传递会被吞，
# 表现为「编码成功、EOS 正常，但文件不存在且无 ERROR」。
param(
  [string]$GstRoot = 'D:\dev\FlashRec\build\gst_spike\gst\PFiles64\gstreamer\1.0\msvc_x86_64',
  [string]$OutDir  = 'D:/dev/FlashRec/build/gst_spike/media'
)

$ErrorActionPreference = 'Stop'
$env:PATH = "$GstRoot\bin;$env:PATH"
$env:GST_PLUGIN_SYSTEM_PATH_1_0 = "$GstRoot\lib\gstreamer-1.0"
$env:GST_PLUGIN_PATH_1_0 = "$GstRoot\lib\gstreamer-1.0"
$env:GST_REGISTRY = (Join-Path (Split-Path $GstRoot -Parent) 'registry.bin')
$gst = "$GstRoot\bin\gst-launch-1.0.exe"
if (-not (Test-Path $gst)) { throw "gst-launch not found: $gst (先按 README 管理式安装 GStreamer)" }

New-Item -ItemType Directory -Force -Path $OutDir, "$OutDir/hls" | Out-Null

# 1080p30 20s（H.264 High 4:2:0 + AAC 128k）—— 点播/音画基线
& $gst -e videotestsrc num-buffers=600 pattern=ball ! video/x-raw,width=1920,height=1080,framerate=30/1 `
  ! videoconvert ! video/x-raw,format=I420 `
  ! x264enc tune=zerolatency speed-preset=veryfast bitrate=6000 key-int-max=60 ! h264parse ! queue ! mux. `
  audiotestsrc num-buffers=600 wave=sine ! audio/x-raw,rate=48000,channels=2 ! audioconvert `
  ! voaacenc bitrate=128000 ! aacparse ! queue ! mux. `
  mp4mux name=mux ! filesink "location=$OutDir/v1080.mp4"

# 4K30 8s（纯视频）—— 4K 解码/上传路线对比
& $gst -e videotestsrc num-buffers=240 pattern=ball ! video/x-raw,width=3840,height=2160,framerate=30/1 `
  ! videoconvert ! video/x-raw,format=I420 `
  ! x264enc tune=zerolatency speed-preset=superfast bitrate=12000 key-int-max=60 `
  ! h264parse ! mp4mux ! filesink "location=$OutDir/v2160.mp4"

# 1080p30 30s / 5Mbps MPEG-TS —— live 积压测量（appsrc 实时喂）
& $gst -e videotestsrc num-buffers=900 pattern=ball ! video/x-raw,width=1920,height=1080,framerate=30/1 `
  ! videoconvert ! video/x-raw,format=I420 `
  ! x264enc tune=zerolatency speed-preset=veryfast bitrate=5000 key-int-max=30 ! h264parse ! queue ! mux. `
  audiotestsrc num-buffers=900 wave=sine ! audio/x-raw,rate=48000,channels=2 ! audioconvert `
  ! voaacenc bitrate=128000 ! aacparse ! queue ! mux. `
  mpegtsmux name=mux ! filesink "location=$OutDir/live.ts"

# 720p30 10s HLS —— 冷启与起播对照（需要 HTTP 承载：python -m http.server）
& $gst -e videotestsrc num-buffers=300 pattern=ball ! video/x-raw,width=1280,height=720,framerate=30/1 `
  ! videoconvert ! video/x-raw,format=I420 `
  ! x264enc tune=zerolatency speed-preset=veryfast bitrate=2500 key-int-max=30 `
  ! h264parse ! mpegtsmux ! hlssink "location=$OutDir/hls/seg%05d.ts" `
  "playlist-location=$OutDir/hls/index.m3u8" target-duration=2

Get-ChildItem -Path $OutDir -Recurse -File | ForEach-Object { "{0}  {1}" -f $_.Name, $_.Length }
