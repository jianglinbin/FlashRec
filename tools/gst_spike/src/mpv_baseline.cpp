// mpv_baseline —— 用 libmpv 量「同机同文件」的 mpv 起播基线（供 GSTREAMER_PLAYER_PLAN.md §5.1 G-3 对照）
//
// 手法与产品里 thumb_preview 一致：vo=image 把帧写成 jpg，**首个 jpg 出现**即视为「首帧已出」。
// 不走 GPU、不建窗口，只量「加载 + 解首帧 + 出帧」的纯软件耗时。
// 用法：mpv_baseline <file|uri> <outdir> [--timeout 8]
// 输出：`[MPVBASE] startup_ms=... frames_seen=... status=ok|timeout`
#include <windows.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

typedef void mpv_handle;
typedef int (*fn_create)(void);
typedef mpv_handle* (*fn_mpv_create)(void);
typedef int (*fn_mpv_initialize)(mpv_handle*);
typedef int (*fn_mpv_set_option_string)(mpv_handle*, const char*, const char*);
typedef int (*fn_mpv_command)(mpv_handle*, const char**);
typedef void (*fn_mpv_terminate_destroy)(mpv_handle*);

static double now_ms() {
  using namespace std::chrono;
  return (double)duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count() / 1000.0;
}

static int count_jpg(const std::string& dir) {
  WIN32_FIND_DATAA fd;
  std::string pat = dir + "\\*.jpg";
  HANDLE h = FindFirstFileA(pat.c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return 0;
  int n = 0;
  do { ++n; } while (FindNextFileA(h, &fd));
  FindClose(h);
  return n;
}

int main(int argc, char** argv) {
  if (argc < 3) {
    printf("usage: mpv_baseline <file|uri> <outdir> [--timeout 8]\n");
    return 1;
  }
  std::string target = argv[1], outdir = argv[2];
  double timeout_s = 8.0;
  for (int i = 3; i < argc; ++i)
    if (std::string(argv[i]) == "--timeout" && i + 1 < argc) timeout_s = atof(argv[++i]);

  HMODULE lib = LoadLibraryA("libmpv-2.dll");
  if (!lib) {
    printf("[MPVBASE] status=no-libmpv\n");
    return 2;
  }
  auto create = (fn_mpv_create)GetProcAddress(lib, "mpv_create");
  auto init = (fn_mpv_initialize)GetProcAddress(lib, "mpv_initialize");
  auto opt = (fn_mpv_set_option_string)GetProcAddress(lib, "mpv_set_option_string");
  auto cmd = (fn_mpv_command)GetProcAddress(lib, "mpv_command");
  auto destroy = (fn_mpv_terminate_destroy)GetProcAddress(lib, "mpv_terminate_destroy");
  if (!create || !init || !opt || !cmd || !destroy) {
    printf("[MPVBASE] status=no-symbols\n");
    return 2;
  }

  // 清空输出目录里已有的 jpg，避免误判
  {
    WIN32_FIND_DATAA fd;
    std::string pat = outdir + "\\*.jpg";
    HANDLE h = FindFirstFileA(pat.c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        std::string f = outdir + "\\" + fd.cFileName;
        DeleteFileA(f.c_str());
      } while (FindNextFileA(h, &fd));
      FindClose(h);
    }
  }

  mpv_handle* ctx = create();
  opt(ctx, "vo", "image");
  opt(ctx, "vo-image-format", "jpg");
  opt(ctx, "vo-image-outdir", outdir.c_str());
  opt(ctx, "ao", "null");
  opt(ctx, "hwdec", "no");      // 纯软件解码，与 spike 的 avdec_h264 对齐
  opt(ctx, "config", "no");
  opt(ctx, "terminal", "no");
  opt(ctx, "idle", "yes");
  if (init(ctx) < 0) {
    printf("[MPVBASE] status=init-fail\n");
    return 2;
  }

  double t0 = now_ms();
  const char* args[] = {"loadfile", target.c_str(), nullptr};
  cmd(ctx, args);

  double deadline = t0 + timeout_s * 1000.0;
  int seen = 0;
  double first_ms = -1;
  while (now_ms() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
    int n = count_jpg(outdir);
    if (n > 0 && first_ms < 0) first_ms = now_ms() - t0;
    seen = n;
    if (first_ms > 0 && now_ms() - t0 > first_ms + 1000.0) break;  // 首帧后多观察 1s 取帧率
  }
  double end_ms = now_ms() - t0;
  destroy(ctx);
  FreeLibrary(lib);

  printf("[MPVBASE] status=%s startup_ms=%.2f frames_seen=%d window_ms=%.0f fps=%.2f target=%s\n",
         first_ms > 0 ? "ok" : "timeout", first_ms, seen, end_ms,
         first_ms > 0 ? (double)seen / ((end_ms - first_ms) / 1000.0) : -1.0, target.c_str());
  return first_ms > 0 ? 0 : 3;
}
