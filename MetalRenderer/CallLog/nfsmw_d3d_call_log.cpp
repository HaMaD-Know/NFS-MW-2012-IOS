// Metal renderer, Tool 2: Direct3D call logger (runtime part). See nfsmw_d3d_call_log.h.
#include "nfsmw_d3d_call_log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>

namespace {

constexpr uint32_t kMaxFuncs = 2048;
constexpr uint32_t kSamples = 4;  // argument samples per function per report window

struct Slot {
  std::atomic<uint32_t> window_calls{0};
  std::atomic<uint32_t> frame_calls{0};
  std::atomic<uint32_t> max_per_frame{0};
  std::atomic<uint64_t> total_calls{0};
  std::atomic<uint32_t> sample_next{0};
  uint32_t samples[kSamples][4] = {};
};

const NfsmwD3DFunc* g_table = nullptr;
uint32_t g_count = 0;
int32_t g_present = -1;
std::unique_ptr<Slot[]> g_slots;
std::atomic<uint32_t> g_window_frames{0};
std::atomic<uint64_t> g_total_frames{0};
uint32_t g_report_frames = 300;
std::mutex g_report_mutex;
std::chrono::steady_clock::time_point g_window_start;
std::string g_path;
uint32_t g_reports = 0;

bool EnvOn() {
  const char* v = std::getenv("NFSMW_D3D_LOG");
  return v && (std::strcmp(v, "1") == 0 || std::strcmp(v, "on") == 0 || std::strcmp(v, "yes") == 0);
}

std::string ReportPath() {
  if (const char* p = std::getenv("NFSMW_D3D_LOG_PATH"); p && *p) return p;
  const char* home = std::getenv("HOME");
  return std::string(home ? home : ".") + "/Documents/rexglue/logs/d3d-calls.log";
}

// Decided once, at the first hooked call (during Play, after the shell has set the variables);
// the game module is loaded at app start, before the shell knows which Play was chosen.
int DecideEnabled() {
  static std::once_flag once;
  std::call_once(once, [] {
    int on = EnvOn() ? 1 : 0;
    if (on) {
      if (const char* f = std::getenv("NFSMW_D3D_LOG_FRAMES")) {
        long n = std::strtol(f, nullptr, 10);
        if (n > 0 && n < 100000) g_report_frames = static_cast<uint32_t>(n);
      }
      g_path = ReportPath();
      g_window_start = std::chrono::steady_clock::now();
    }
    nfsmw_d3dlog_enabled = on;
  });
  return nfsmw_d3dlog_enabled;
}

// Ends a frame: folds each function's frame count into its maximum.
void EndFrame() {
  for (uint32_t i = 0; i < g_count; ++i) {
    Slot& s = g_slots[i];
    const uint32_t n = s.frame_calls.exchange(0, std::memory_order_relaxed);
    uint32_t m = s.max_per_frame.load(std::memory_order_relaxed);
    while (n > m && !s.max_per_frame.compare_exchange_weak(m, n, std::memory_order_relaxed)) {
    }
  }
  g_total_frames.fetch_add(1, std::memory_order_relaxed);
  if (g_window_frames.fetch_add(1, std::memory_order_relaxed) + 1 >= g_report_frames) {
    nfsmw_d3dlog_flush();
  }
}

}  // namespace

extern "C" {

volatile int nfsmw_d3dlog_enabled = -1;  // -1 = not decided yet

int nfsmw_d3dlog_register(const NfsmwD3DFunc* table, uint32_t count, int32_t present_index) {
  if (g_table) return 0;  // one table per process
  g_count = std::min(count, kMaxFuncs);
  g_slots = std::make_unique<Slot[]>(g_count);
  g_present = present_index >= 0 && static_cast<uint32_t>(present_index) < g_count ? present_index : -1;
  g_table = table;
  return static_cast<int>(g_count);
}

void nfsmw_d3dlog_enter(uint32_t index, uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6) {
  if (nfsmw_d3dlog_enabled < 0 && !DecideEnabled()) return;
  if (nfsmw_d3dlog_enabled == 0 || !g_table || index >= g_count) return;
  Slot& s = g_slots[index];
  s.window_calls.fetch_add(1, std::memory_order_relaxed);
  s.frame_calls.fetch_add(1, std::memory_order_relaxed);
  s.total_calls.fetch_add(1, std::memory_order_relaxed);
  const uint32_t k = s.sample_next.fetch_add(1, std::memory_order_relaxed);
  if (k < kSamples) {
    s.samples[k][0] = r3;
    s.samples[k][1] = r4;
    s.samples[k][2] = r5;
    s.samples[k][3] = r6;
  }
  if (static_cast<int32_t>(index) == g_present) EndFrame();
}

void nfsmw_d3dlog_flush(void) {
  if (nfsmw_d3dlog_enabled != 1 || !g_table) return;
  std::lock_guard<std::mutex> lock(g_report_mutex);
  const uint32_t frames = g_window_frames.exchange(0, std::memory_order_relaxed);
  const auto now = std::chrono::steady_clock::now();
  const double seconds = std::chrono::duration<double>(now - g_window_start).count();
  g_window_start = now;
  FILE* f = std::fopen(g_path.c_str(), "a");
  if (!f) f = stderr;
  ++g_reports;
  std::fprintf(f, "== D3D call report %u: %u frames in %.1f s (%.1f fps), %llu frames in all\n",
               g_reports, frames, seconds, seconds > 0 ? frames / seconds : 0.0,
               static_cast<unsigned long long>(g_total_frames.load()));
  std::fprintf(f, "address  role     depth sites    calls  per-frame  max/frame  args r3 r4 r5 r6 (first calls)\n");
  uint64_t all = 0;
  for (uint32_t i = 0; i < g_count; ++i) {
    Slot& s = g_slots[i];
    const uint32_t calls = s.window_calls.exchange(0, std::memory_order_relaxed);
    const uint32_t maxf = s.max_per_frame.exchange(0, std::memory_order_relaxed);
    const uint32_t taken = std::min(s.sample_next.exchange(0, std::memory_order_relaxed), kSamples);
    if (!calls) continue;
    all += calls;
    const NfsmwD3DFunc& fn = g_table[i];
    std::fprintf(f, "%08X %-8s %5u %5u %8u %10.1f %10u ", fn.address, fn.role ? fn.role : "-",
                 fn.depth, fn.call_sites, calls, frames ? double(calls) / frames : 0.0, maxf);
    for (uint32_t k = 0; k < taken; ++k) {
      std::fprintf(f, " [%08X %08X %08X %08X]", s.samples[k][0], s.samples[k][1], s.samples[k][2],
                   s.samples[k][3]);
    }
    std::fputc('\n', f);
  }
  std::fprintf(f, "-- %llu calls to hooked functions, %.1f per frame\n",
               static_cast<unsigned long long>(all), frames ? double(all) / frames : 0.0);
  if (f != stderr) std::fclose(f);
}

}  // extern "C"
