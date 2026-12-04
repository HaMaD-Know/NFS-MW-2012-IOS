// N1-b step B7: starts the real ReXGlue app framework on the iPad with no game, then stops it.
//
// The shell dlopens this library (libnfsmwhost.dylib, built by
// .github/workflows/ipad-runtime-app.yml with the same compiler flags as ReXGlue's own app
// library) and calls one of two entry points. Neither loads game code or data.
//
//  nfsmw_rexhost_headless  Part 1. ReXGlue's normal startup with no window, audio, input or
//                          graphics driver: settings, log file, crash reporter, and the eight
//                          system modules loaded, connected and initialized. Any thread.
//  nfsmw_rexhost_window    Part 2. The same, plus the Vulkan graphics driver (MoltenVK on
//                          Metal), an SDL3 window and SDL3 controller input, run for a few
//                          seconds. Must run on the main thread, which UIKit requires for windows.
//
// One ReXGlue start per app launch: a second start in the same process is refused.
#include <rex/app/app.h>
#include <rex/app_info.h>
#include <rex/apu/audio_driver.h>
#include <rex/apu/audio_system.h>
#include <rex/cli.h>
#include <rex/gpu/graphics_system.h>
#include <rex/hid/input_system.h>
#include <rex/kernel/guest_memory.h>
#include <rex/platform/thread.h>
#include <rex/kernel/title_paths.h>
#include <rex/kernel/title_exit.h>
#include <rex/kernel/title_runtime.h>
#include <rex/ppc/image.h>
#include <rex/setting.h>
#include <rex/result.h>
#include <rex/ui/ui_system.h>

#include <dlfcn.h>
#include <mach/mach.h>
#include <os/proc.h>
#include <pthread.h>

// The project's own Xbox 360 test program (Tools/make_test_xex.py), recompiled by ReXGlue in CI.
// Its generated code is compiled into this library only by ipad-runtime-app.yml.
// The game itself (private build only): the code ReXGlue generated from the player's own
// default.xex is compiled in only by the private repository's build, never by the public one.
#include <rex/filesystem/file_system.h>
#include <rex/filesystem/mount.h>
#if __has_include("nfsmw_init.h")
#include "nfsmw_init.h"
#define NFSMW_HAVE_GAME 1
#elif __has_include("testgame_init.h")
#include "testgame_init.h"
#define NFSMW_HAVE_TEST_GAME 1
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <thread>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <cstdlib>  // shell 0.1.32: getenv
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using LogFn = void (*)(const char *line);

LogFn g_log = nullptr;
void *g_sdl = nullptr;  // libSDL3, the same copy ReXGlue's SDL3 drivers use

void Say(std::string_view text) {
  if (g_log) {
    const std::string line(text);
    g_log(line.c_str());
  }
}

// Shell 0.1.39: an fps counter at the top of the screen. The app registers a function that shows
// the text (a UIKit label over the game); Play calls it twice a second from its main loop.
using OverlayFn = void (*)(const char *text);
OverlayFn g_overlay = nullptr;

// One line per checked item for the app's results list: RESULT|PASS or FAIL or SKIP|name|detail.
void ReportResult(const char *status, const std::string &name, const std::string &detail) {
  Say(std::string("RESULT|") + status + "|" + name + "|" + detail);
}

const char *PhaseName(rex::app::AppPhase phase) {
  switch (phase) {
    case rex::app::AppPhase::kStart: return "start";
    case rex::app::AppPhase::kProviders: return "modules";
    case rex::app::AppPhase::kRunning: return "running";
    case rex::app::AppPhase::kTitleLaunch: return "title launch";
    case rex::app::AppPhase::kTitleRunning: return "title running";
    case rex::app::AppPhase::kTitleStop: return "title stop";
    case rex::app::AppPhase::kShutdown: return "shutdown";
  }
  return "unknown";
}

// A plain rex::app::App (not a TitleApp). Headless it requires nothing; with a window it
// requires a Xenos graphics driver and a UI window, as a game would, but not audio or input.
class Host final : public rex::app::App {
 public:
  explicit Host(bool window) : App("nfsmw-ipad-host"), window_(window) {}

  bool HasUISystem() { return FindUI() != nullptr; }

 protected:
  rex::AppSysRequirements GetRequirements() const override {
    rex::AppSysRequirements needs;
    if (window_) {
      needs.graphics_family = rex::GraphicsFamily::kXenos;
      needs.ui = true;
    }
    return needs;
  }

  void OnModules(std::vector<std::string> &modules) override {
    std::string list;
    for (const std::string &module : modules) {
      list += list.empty() ? module : ", " + module;
    }
    Say("  System modules to load: " + list);
  }

  rex::Result<void> OnInit() override {
    Say("  OnInit reached: every module loaded, connected and initialized");
    return rex::Ok();
  }

  void ReportError(std::string_view message) override {
    Say(std::string("  ReXGlue reported: ").append(message));
    App::ReportError(message);
  }

 private:
  bool window_;
};

// Copies the end of ReXGlue's own log file into the shell log.
void ShowRexLog(const std::filesystem::path &folder, size_t keep) {
  std::error_code error;
  std::filesystem::path newest;
  std::filesystem::file_time_type newest_time{};
  for (const auto &entry : std::filesystem::directory_iterator(folder, error)) {
    if (!entry.is_regular_file(error)) continue;
    const auto time = entry.last_write_time(error);
    if (newest.empty() || time > newest_time) {
      newest = entry.path();
      newest_time = time;
    }
  }
  if (newest.empty()) {
    Say("  No ReXGlue log file in " + folder.string());
    return;
  }
  std::ifstream file(newest);
  std::deque<std::string> tail;
  size_t total = 0;
  for (std::string line; std::getline(file, line);) {
    total++;
    tail.push_back(std::move(line));
    if (tail.size() > keep) tail.pop_front();
  }
  Say("  ReXGlue log " + newest.filename().string() + ": " + std::to_string(total) +
      " lines, last " + std::to_string(tail.size()) + " follow");
  for (const std::string &line : tail) {
    Say("  log| " + line.substr(0, 400));
  }
}

// Folder this library was loaded from: the app's Frameworks folder.
std::filesystem::path OwnFolder() {
  Dl_info info{};
  if (dladdr(reinterpret_cast<const void *>(&OwnFolder), &info) && info.dli_fname) {
    return std::filesystem::path(info.dli_fname).parent_path();
  }
  return {};
}

// SDL on iOS refuses to start unless the program says its main function is ready (normally
// SDL's own main does this). The shell has its own UIKit main, so tell SDL directly.
void TellSDLMainIsReady() {
  // libSDL3d.0.dylib in a Debug build of ReXGlue, libSDL3.0.dylib in Release.
  std::filesystem::path sdl;
  std::error_code list_error;
  for (const auto &entry : std::filesystem::directory_iterator(OwnFolder(), list_error)) {
    const std::string name = entry.path().filename().string();
    if (name.rfind("libSDL3", 0) == 0 && entry.path().extension() == ".dylib") sdl = entry.path();
  }
  void *handle = dlopen(sdl.c_str(), RTLD_NOW | RTLD_GLOBAL);
  g_sdl = handle;
  if (!handle) {
    const char *error = dlerror();
    Say(std::string("  Could not load SDL: ") + (error ? error : "unknown error"));
    return;
  }
  using ReadyFn = void (*)();
  if (auto ready = reinterpret_cast<ReadyFn>(dlsym(handle, "SDL_SetMainReady"))) {
    ready();
    Say("  Told SDL that main is ready");
  } else {
    Say("  SDL_SetMainReady not found");
  }
}

std::string PadText(const rex::hid::PadState &pad) {
  char text[160];
  std::snprintf(text, sizeof text, "buttons %04x, triggers %u/%u, left stick %d,%d, right stick %d,%d",
                static_cast<unsigned>(pad.buttons), static_cast<unsigned>(pad.left_trigger),
                static_cast<unsigned>(pad.right_trigger), static_cast<int>(pad.thumb_lx),
                static_cast<int>(pad.thumb_ly), static_cast<int>(pad.thumb_rx),
                static_cast<int>(pad.thumb_ry));
  return text;
}

// What SDL itself sees, to tell "no controller found" from "ReXGlue hides its input".
std::string SDLGamepads() {
  if (!g_sdl) return "SDL not loaded";
  using GetGamepadsFn = std::uint32_t *(*)(int *count);
  using NameFn = const char *(*)(std::uint32_t id);
  using FreeFn = void (*)(void *memory);
  auto get = reinterpret_cast<GetGamepadsFn>(dlsym(g_sdl, "SDL_GetGamepads"));
  auto name = reinterpret_cast<NameFn>(dlsym(g_sdl, "SDL_GetGamepadNameForID"));
  auto release = reinterpret_cast<FreeFn>(dlsym(g_sdl, "SDL_free"));
  if (!get || !name || !release) return "SDL gamepad functions not found";
  int count = 0;
  std::uint32_t *ids = get(&count);
  std::string text = std::to_string(count) + " gamepad" + (count == 1 ? "" : "s");
  for (int i = 0; ids && i < count; i++) {
    const char *pad_name = name(ids[i]);
    text += std::string(i ? ", " : ": ") + (pad_name ? pad_name : "unnamed");
  }
  if (ids) release(ids);
  return text;
}

const char *PadTypeName(rex::hid::PadType type) {
  switch (type) {
    case rex::hid::PadType::kUnknown: return "unknown";
    case rex::hid::PadType::kStandard: return "standard";
    case rex::hid::PadType::kX360: return "Xbox 360";
    case rex::hid::PadType::kXOne: return "Xbox One/Series";
    case rex::hid::PadType::kPS3: return "PS3";
    case rex::hid::PadType::kPS4: return "PS4";
    case rex::hid::PadType::kPS5: return "PS5";
    case rex::hid::PadType::kSwitchPro: return "Switch Pro";
    case rex::hid::PadType::kSwitchJoyCon: return "Joy-Con";
  }
  return "other";
}

// Runs the window for `seconds`, reporting frames and the first controller once a second.
// Plays a quiet 440 Hz tone for about two seconds through ReXGlue's audio system (front left and
// right), the way a title's audio reaches the device: one planar 6-channel frame of 256 samples
// at 48 kHz per Submit. Returns a report line.
std::string PlayTestTone(rex::apu::IAudioSystem &audio, bool *ok) {
  *ok = false;
  using rex::apu::kAudioChannelSamples;
  using rex::apu::kAudioFrameSamples;
  using rex::apu::kAudioSampleRate;
  auto stream = audio.OpenStream([] {});
  if (!stream) return "Audio: could not open a stream: " + stream.error().GetDescription();
  constexpr int kFrames = 2 * static_cast<int>(kAudioSampleRate / kAudioChannelSamples);  // ~2 s
  std::array<float, kAudioFrameSamples> frame{};
  double phase = 0.0;
  const double step = 2.0 * 3.14159265358979 * 440.0 / kAudioSampleRate;
  int submitted = 0, waits = 0;
  for (int f = 0; f < kFrames; f++) {
    for (std::uint32_t i = 0; i < kAudioChannelSamples; i++) {
      const float sample = static_cast<float>(0.15 * std::sin(phase));
      phase += step;
      frame[i] = sample;                         // front left
      frame[kAudioChannelSamples + i] = sample;  // front right
    }
    for (int tries = 0; tries < 2000; tries++) {
      if (audio.Submit(*stream, rex::apu::AudioFrame(frame))) {
        submitted++;
        break;
      }
      waits++;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(150));  // let the queue drain
  const rex::apu::AudioStats stats = audio.GetStats();
  audio.CloseStream(*stream);
  *ok = submitted == kFrames;
  return "Audio: tone played, " + std::to_string(submitted) + " of " + std::to_string(kFrames) +
         " frames accepted (" + std::to_string(waits) + " waits for a full queue); device " +
         std::to_string(audio.GetOutputChannels()) + " channels; latency " +
         std::to_string(stats.latency_us / 1000) + " ms; underruns " + std::to_string(stats.underruns);
}

void RunWindow(Host &app, int seconds) {
  rex::gpu::IGraphicsSystem &graphics = app.GetGraphics();
  rex::ui::IUISystem &ui = app.GetUI();
  rex::hid::IInputSystem &input = app.GetInput();
  Say(std::string("  Graphics driver: ") + (graphics.HasDriver() ? graphics.GetDriverName() : "none") +
      "; window: " + (ui.HasWindow() ? "open" : "none") + (ui.IsHeadless() ? " (headless)" : ""));
  rex::apu::IAudioSystem &audio = app.GetAudio();
  Say("  Audio driver: " + audio.GetSettings().driver.Get() + ", " +
      std::to_string(audio.GetOutputChannels()) + " output channels. Playing a 2-second test tone.");
  std::string tone_report;
  bool tone_ok = false;
  std::thread tone([&audio, &tone_report, &tone_ok] { tone_report = PlayTestTone(audio, &tone_ok); });
  Say("  Running the window for " + std::to_string(seconds) +
      " seconds. Press buttons on the controller now.");

  using Clock = std::chrono::steady_clock;
  const auto start = Clock::now();
  auto next_report = start + std::chrono::seconds(1);
  std::uint64_t loops = 0;
  std::uint32_t last_packet = 0;
  std::string last_pad_error;
  std::string last_devices;
  bool ended = false;
  bool pad_seen = false;
  int input_changes = 0;
  std::string pad_name;
  while (Clock::now() - start < std::chrono::seconds(seconds)) {
    if (!app.RunFrame()) {
      ended = true;
      break;
    }
    loops++;
    if (Clock::now() >= next_report) {
      next_report += std::chrono::seconds(1);
      const auto stats = graphics.GetFrameStats();
      std::string line = "  t=" +
                         std::to_string(std::chrono::duration_cast<std::chrono::seconds>(
                                            Clock::now() - start)
                                            .count()) +
                         "s UI loops " + std::to_string(loops) + ", frames " +
                         std::to_string(stats.frame_count);
      std::string devices = "SDL sees " + SDLGamepads();
      if (const auto info = input.GetPadInfo(0)) {
        char ids[48];
        std::snprintf(ids, sizeof ids, " %04x:%04x", static_cast<unsigned>(info->vendor),
                      static_cast<unsigned>(info->product));
        devices += std::string("; ReXGlue pad 1: ") + PadTypeName(info->type) + ids;
        pad_seen = true;
        pad_name = std::string(PadTypeName(info->type)) + ids;
      } else {
        devices += "; ReXGlue pad 1: " + info.error().GetDescription();
      }
      devices += ui.IsFocused() ? "; window focused" : "; window NOT focused";
      if (devices != last_devices) {
        Say("  " + devices);
        last_devices = devices;
      }
      const auto pad = input.GetState(0);
      if (pad) {
        line += "; controller 1: " + PadText(pad->state);
        if (pad->packet != last_packet) {
          line += " (changed)";
          if (last_packet != 0 || pad->state.buttons || pad->state.left_trigger ||
              pad->state.right_trigger || pad->state.thumb_lx || pad->state.thumb_ly ||
              pad->state.thumb_rx || pad->state.thumb_ry)
            input_changes++;
        }
        last_packet = pad->packet;
      } else if (pad.error().GetDescription() != last_pad_error) {
        last_pad_error = pad.error().GetDescription();
        line += "; controller 1: " + last_pad_error;
      }
      Say(line);
    }
  }
  Say(ended ? "  The UI loop ended early (window closed or shutdown requested)"
            : "  Window time is up");
  tone.join();
  Say("  " + tone_report);

  const bool drawing = graphics.HasDriver() && ui.HasWindow() && loops > 0;
  ReportResult(drawing ? "PASS" : "FAIL", "Graphics: Vulkan on Metal in a ReXGlue window",
         std::string(graphics.HasDriver() ? graphics.GetDriverName() : "no driver") + ", window " +
             (ui.HasWindow() ? "open" : "missing") + ", " + std::to_string(loops) + " frame-loop passes");
  if (!pad_seen) {
    ReportResult("SKIP", "Controller input", "no controller connected");
  } else if (input_changes == 0) {
    ReportResult("SKIP", "Controller input", pad_name + " connected, but no buttons were pressed");
  } else {
    ReportResult("PASS", "Controller input", pad_name + ", " + std::to_string(input_changes) + " input changes read");
  }
  ReportResult(tone_ok ? "PASS" : "FAIL", "Audio: test tone through ReXGlue", tone_report);
}

// Step after B7: ReXGlue's own guest memory on the iPad. TitleRuntime::Load with an image that
// has no recompiled code ("tool mode") and an empty title.entry maps the full guest address space
// (patch 0004's Mach memory entry and its nine views) and creates the kernel, loading no
// executable. The test then allocates guest memory, writes and reads it, checks that physical
// memory is visible through its mirror views, and unloads.
// ReXGlue's own fibers (rex::platform::Fiber, the arm64 switch of patch 0005), the mechanism
// guest threads use for guest fibers. Runs on a fresh thread: convert it, ping-pong through two
// fibers, check a floating-point value kept across switches, run a deep call stack in a fiber,
// time the switches, and destroy everything.
struct FiberRun {
  rex::platform::Fiber *main = nullptr, *a = nullptr, *b = nullptr, *deep = nullptr;
  std::uint64_t count = 0;
  double kept = 0.0;
  int deep_result = -1;
};
FiberRun g_fibers;

int DeepSum(int n) {
  volatile char pad[1024];
  pad[0] = static_cast<char>(n);
  return n == 0 ? 0 : n + DeepSum(n - 1) + (pad[0] - static_cast<char>(n));
}

void FiberA(void *) {
  double value = 1.5;
  for (;;) {
    g_fibers.count++;
    rex::platform::Fiber::SwitchTo(g_fibers.b);
    value += 1.0;
    g_fibers.kept = value;
    value = 1.5;
  }
}

void FiberB(void *) {
  for (;;) {
    g_fibers.count++;
    rex::platform::Fiber::SwitchTo(g_fibers.main);
  }
}

void FiberDeep(void *) {
  g_fibers.deep_result = DeepSum(200);
  for (;;) rex::platform::Fiber::SwitchTo(g_fibers.main);
}

bool RunFibers() {
  bool ok = false;
  std::string report;
  std::thread worker([&ok, &report] {
    using rex::platform::Fiber;
    g_fibers = FiberRun{};
    g_fibers.main = Fiber::ConvertCurrentThread();
    g_fibers.a = Fiber::Create(256 << 10, FiberA, nullptr);
    g_fibers.b = Fiber::Create(256 << 10, FiberB, nullptr);
    g_fibers.deep = Fiber::Create(1 << 20, FiberDeep, nullptr);
    if (!g_fibers.main || !g_fibers.a || !g_fibers.b || !g_fibers.deep) {
      report = "Fibers: could not create the fibers";
      return;
    }
    const bool current_ok = Fiber::GetCurrent() == g_fibers.main;
    constexpr int kRounds = 100000;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < kRounds; i++) Fiber::SwitchTo(g_fibers.a);  // main -> a -> b -> main
    const auto elapsed = std::chrono::steady_clock::now() - start;
    Fiber::SwitchTo(g_fibers.deep);
    const double ns = std::chrono::duration<double, std::nano>(elapsed).count() / (3.0 * kRounds);
    const bool count_ok = g_fibers.count == 2ull * kRounds;
    const bool kept_ok = g_fibers.kept == 2.5;
    const bool deep_ok = g_fibers.deep_result == 20100;
    g_fibers.a->Destroy();
    g_fibers.b->Destroy();
    g_fibers.deep->Destroy();
    g_fibers.main->Destroy();
    char text[300];
    std::snprintf(text, sizeof text,
                  "Fibers (ReXGlue rex::platform::Fiber): %d rounds of 3 switches, count %llu "
                  "(expected %d) %s, float kept %.1f %s, deep stack sum %d %s, current fiber %s, "
                  "%.1f ns per switch",
                  kRounds, static_cast<unsigned long long>(g_fibers.count), 2 * kRounds,
                  count_ok ? "ok" : "WRONG", g_fibers.kept, kept_ok ? "ok" : "WRONG",
                  g_fibers.deep_result, deep_ok ? "ok" : "WRONG", current_ok ? "ok" : "WRONG", ns);
    report = text;
    ok = count_ok && kept_ok && deep_ok && current_ok;
  });
  worker.join();
  Say("  " + report);
  return ok;
}

// Runs the recompiled test program through ReXGlue's real title path: TitleRuntime::Load mounts
// the app's TestGame folder as game: and loads default.xex (our own, unencrypted), Launch starts
// its main thread on the recompiled ARM64 code, and the title ends when the code returns. The
// program sums 1..50,000,000 and stores the result and a marker in guest memory.
bool RunTestGame(Host &app) {
#ifndef NFSMW_HAVE_TEST_GAME
  (void)app;
  ReportResult("SKIP", "Test game (our own Xbox 360 program)", "not built into this app");
  return true;
#else
  const std::filesystem::path game = OwnFolder().parent_path() / "TestGame";
  rex::kernel::TitleRuntime title(kPPCImageConfig);
  // The title paths are process-wide: the guest-memory test before this one cleared title.entry
  // (shell 0.1.4 then loaded no executable: "PrepareModuleLaunch: No executable module loaded").
  if (auto set = title.GetTitlePaths().entry.SetText(rex::SettingLayer::kTitle, "default.xex"); !set) {
    ReportResult("FAIL", "Test game (our own Xbox 360 program)", "entry: " + set.error().GetDescription());
    return false;
  }
  if (auto set = title.GetTitlePaths().game_root.SetText(rex::SettingLayer::kTitle, game.string()); !set) {
    ReportResult("FAIL", "Test game (our own Xbox 360 program)", "game_root: " + set.error().GetDescription());
    return false;
  }
  Say("  Test game: TitleRuntime::Load of TestGame/default.xex");
  if (auto loaded = title.Load(); !loaded) {
    ReportResult("FAIL", "Test game (our own Xbox 360 program)", "Load: " + loaded.error().GetDescription());
    return false;
  }
  std::atomic<int> exit_reason{-1};
  auto guard = title.OnTitleExit([&exit_reason](rex::kernel::TitleExitReason reason) {
    exit_reason.store(static_cast<int>(reason));
  });
  Say("  Test game: Launch (recompiled code runs on the title's main thread)");
  const auto start = std::chrono::steady_clock::now();
  if (auto launched = title.Launch(); !launched) {
    ReportResult("FAIL", "Test game (our own Xbox 360 program)", "Launch: " + launched.error().GetDescription());
    title.Unload();
    return false;
  }
  while (exit_reason.load() < 0 && std::chrono::steady_clock::now() - start < std::chrono::seconds(20)) {
    if (!app.RunFrame()) break;
  }
  const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  std::uint8_t *base = title.GetMembase().GetBase();
  // The guest stores big-endian words; read them raw and swap.
  const auto word = [base](std::uint32_t address) -> std::uint32_t {
    std::uint32_t raw = 0;
    if (base) std::memcpy(&raw, base + address, 4);
    return __builtin_bswap32(raw);
  };
  const std::uint32_t sum = word(0x82004000u), marker = word(0x82004004u);
  const std::uint32_t frequency = word(0x82004010u);
  const std::uint64_t system_time = (std::uint64_t(word(0x82004018u)) << 32) | word(0x8200401Cu);
  const std::uint32_t create_status = word(0x82004024u), wait_status = word(0x82004028u);
  const std::uint32_t thread_value = word(0x82004030u), thread_marker = word(0x82004034u);
  constexpr std::uint64_t kN = 50000000ull;
  const std::uint32_t expected = static_cast<std::uint32_t>(kN * (kN + 1) / 2);
  const int reason = exit_reason.load();
  title.Unload();

  // The same loop written natively, for comparison (volatile bound so it is not folded away).
  volatile std::uint32_t native_n = static_cast<std::uint32_t>(kN);
  const auto native_start = std::chrono::steady_clock::now();
  std::uint32_t native_sum = 0;
  for (std::uint32_t i = 1; i <= native_n; i++) native_sum += i;
  const double native_seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - native_start).count();

  const bool code_ok = reason == static_cast<int>(rex::kernel::TitleExitReason::kNormalExit) &&
                       sum == expected && marker == 0x600DF00Du;
  char text[400];
  std::snprintf(text, sizeof text,
                "exit %s, sum %08X (expected %08X), marker %08X, %.3f s for the whole program "
                "(the loop is 200 million guest instructions, recompiled code built with -O2); the "
                "same loop native: %.3f s, sum %s",
                reason < 0 ? "never came" : reason == 0 ? "normal" : "abnormal", sum, expected, marker,
                seconds, native_seconds, native_sum == expected ? "same" : "DIFFERENT");
  Say(std::string("  Test game: ") + text);
  ReportResult(code_ok ? "PASS" : "FAIL", "Test game: recompiled code runs", text);

  // Unix seconds from the FILETIME (100 ns units since 1601).
  const long long unix_seconds = static_cast<long long>(system_time / 10000000ull) - 11644473600ll;
  const bool kernel_ok = code_ok && frequency != 0 && unix_seconds > 1700000000ll &&
                         create_status == 0 && wait_status == 0 && thread_value == 0x2468u &&
                         thread_marker == 0x7EADu;
  std::snprintf(text, sizeof text,
                "performance frequency %u Hz; system time %lld (Unix seconds); ExCreateThread status "
                "%08X; wait status %08X; second thread result %04X (expected 2468), marker %04X",
                frequency, unix_seconds, create_status, wait_status, thread_value, thread_marker);
  Say(std::string("  Test game: ") + text);
  ReportResult(kernel_ok ? "PASS" : "FAIL", "Test game: Xbox kernel calls (time, thread, wait)", text);
  const bool ok = code_ok && kernel_ok;
  return ok;
#endif
}

bool RunGuestMemory() {
  static const ::PPCFuncMapping kNoFunctions[] = {{0, nullptr}};
  rex::ppc::PPCImage image{};
  image.func_mappings = kNoFunctions;
  rex::kernel::TitleRuntime title(image);
  if (auto set = title.GetTitlePaths().entry.SetText(rex::SettingLayer::kTitle, ""); !set) {
    Say("  Could not clear title.entry: " + set.error().GetDescription());
    return false;
  }
  Say("  TitleRuntime::Load (tool mode, no executable): starting");
  if (auto loaded = title.Load(); !loaded) {
    Say("  Load FAILED: " + loaded.error().GetDescription());
    return false;
  }
  Say("  Load OK: guest memory mapped, kernel services created");
  rex::kernel::GuestMemory &memory = title.GetGuestMemory();
  std::uint8_t *base = title.GetMembase().GetBase();
  bool ok = base != nullptr;
  char text[200];
  std::snprintf(text, sizeof text, "  Guest memory base %p", static_cast<void *>(base));
  Say(text);

  // Title (virtual) memory: allocate 1 MiB, store and load through ReXGlue, then read the same
  // bytes directly through the host mapping.
  constexpr std::uint32_t kPattern = 0xC0FFEE01u;
  auto virt = memory.Allocate(1u << 20, 4096, rex::kernel::GuestProtect::kReadWrite);
  if (!virt) {
    Say("  Title memory allocate FAILED: " + virt.error().GetDescription());
    ok = false;
  } else {
    const bool stored = memory.Store<std::uint32_t>(*virt + 0x100, kPattern).has_value();
    const auto loaded = memory.Load<std::uint32_t>(*virt + 0x100);
    std::uint32_t raw = 0;
    if (base) std::memcpy(&raw, base + *virt + 0x100, sizeof raw);
    const bool host_sees = raw == kPattern;  // Store writes host byte order
    const bool good = stored && loaded && *loaded == kPattern && host_sees;
    std::snprintf(text, sizeof text,
                  "  Title memory: 1 MiB at guest 0x%08X, store/load %08X, host mapping %s -> %s",
                  *virt, loaded ? *loaded : 0u, host_sees ? "sees it" : "EMPTY",
                  good ? "ok" : "FAIL");
    Say(text);
    ok = ok && good;
    (void)memory.Free(*virt);
  }

  // Physical memory: allocate 64 KiB, write through the 0xA0000000 view, read through the
  // 0xC0000000 view, which maps the same physical pages.
  auto phys = memory.Allocate(64u << 10, 4096, rex::kernel::GuestProtect::kReadWrite,
                              rex::kernel::GuestHeap::kPhysical);
  if (!phys) {
    Say("  Physical memory allocate FAILED: " + phys.error().GetDescription());
    ok = false;
  } else {
    const std::uint32_t address = *phys + 0x200;
    const bool stored = memory.Store<std::uint32_t>(address, 0x5EEDF00Du).has_value();
    // GuestMemory::Store copies the value in host byte order, so compare the raw bytes of the
    // 0xA0000000 view with those of the 0xC0000000 view (shell 0.1.1 wrongly assumed big-endian).
    std::uint32_t mirror_value = 0;
    bool mirror_ok = false;
    if (base && address >= 0xA0000000u && address < 0xC0000000u) {
      const std::uint8_t *primary = base + address;
      const std::uint8_t *mirror = base + (static_cast<std::uint64_t>(address) - 0xA0000000u + 0xC0000000u);
      std::memcpy(&mirror_value, mirror, sizeof mirror_value);
      mirror_ok = std::memcmp(primary, mirror, 4) == 0 && mirror_value == 0x5EEDF00Du;
    }
    std::snprintf(text, sizeof text,
                  "  Physical memory: 64 KiB at guest 0x%08X, mirror 0xC0000000 view reads %08X -> %s",
                  *phys, mirror_value, stored && mirror_ok ? "ok" : "FAIL");
    Say(text);
    ok = ok && stored && mirror_ok;
    (void)memory.Free(*phys);
  }

  Say("  TitleRuntime::Unload: starting");
  title.Unload();
  Say("  Unload done");
  return ok;
}

int Run(const std::filesystem::path &root, bool window, int seconds, bool guest_memory) {
  std::error_code error;
  std::filesystem::create_directories(root, error);
  Say("  App folder: " + root.string() + (error ? " (could not create: " + error.message() + ")" : ""));

  std::vector<std::string> args = {"--app.root=" + root.string()};
  if (window) {
    args.push_back("--gpu.driver=vulkan");  // MoltenVK on Metal; audio stays on its sdl3 default
    TellSDLMainIsReady();
  } else {
    args.push_back("--apu.driver=none");   // no audio
    args.push_back("--ui.driver=none");    // headless: no window
    args.push_back("--hid.drivers=none");  // no controller
  }
  std::string shown;
  for (const std::string &arg : args) shown += " " + arg;
  Say("  Settings:" + shown);

  bool init_ok = false;
  int exit_code = -1;
  {
    Host app(window);
    Say("  Init: starting");
    const rex::Result<void> init = app.Init(rex::CLIArgList::Parse(args));
    if (!init) {
      Say("  Init FAILED: " + init.error().GetDescription());
      ReportResult("FAIL", "ReXGlue starts", init.error().GetDescription());
    } else if (rex::app::IsShutdownRequested()) {
      Say("  Init ended early because a shutdown was requested");
    } else {
      init_ok = true;
      Say(std::string("  Init OK, phase: ") + PhaseName(app.GetPhase()) +
          (app.HasUISystem() ? "" : " (no UI system)"));
      ReportResult("PASS", "ReXGlue starts", "all 8 system modules loaded and initialized");
      if (window) RunWindow(app, seconds);
      if (guest_memory) {
        const bool memory_ok = RunGuestMemory();
        Say(std::string("  Guest memory test: ") + (memory_ok ? "ok" : "FAILED"));
        ReportResult(memory_ok ? "PASS" : "FAIL", "Guest memory inside ReXGlue",
               "title and physical memory, mirror view");
        const bool game_ok = RunTestGame(app);
        Say(std::string("  Test game: ") + (game_ok ? "ok" : "FAILED"));
        const bool fibers_ok = RunFibers();
        Say(std::string("  Fiber test: ") + (fibers_ok ? "ok" : "FAILED"));
        ReportResult(fibers_ok ? "PASS" : "FAIL", "Fibers inside ReXGlue", "switches, saved values, deep stack");
        init_ok = init_ok && memory_ok && fibers_ok && game_ok;
      }
    }
    Say("  Shutdown: starting");
    exit_code = app.Shutdown();
    Say("  Shutdown returned " + std::to_string(exit_code) + ", phase: " + PhaseName(app.GetPhase()));
    ReportResult(exit_code == 0 ? "PASS" : "FAIL", "ReXGlue shuts down cleanly",
           "exit code " + std::to_string(exit_code));
  }
  Say("  App object destroyed (modules unloaded)");
  ShowRexLog(root / "logs", window ? 200 : 150);
  return init_ok && exit_code == 0;
}

int Guarded(const char *root, LogFn log, bool window, int seconds, bool guest_memory = false) {
  g_log = log;
  static std::atomic<bool> ran{false};
  if (ran.exchange(true)) {
    Say("  ReXGlue already ran once in this launch; close and reopen the app to run it again");
    return 0;
  }
  try {
    return Run(root ? std::filesystem::path(root) : std::filesystem::path("."), window, seconds,
               guest_memory);
  } catch (const std::exception &failure) {
    Say(std::string("  FAIL: C++ exception: ") + failure.what());
  } catch (...) {
    Say("  FAIL: unknown C++ exception");
  }
  return 0;
}

}  // namespace

extern "C" __attribute__((visibility("default"))) int nfsmw_rexhost_headless(const char *root,
                                                                              LogFn log) {
  return Guarded(root, log, false, 0);
}

extern "C" __attribute__((visibility("default"))) int nfsmw_rexhost_window(const char *root,
                                                                            LogFn log,
                                                                            int seconds) {
  return Guarded(root, log, true, seconds);
}

extern "C" __attribute__((visibility("default"))) int nfsmw_rexhost_memory(const char *root,
                                                                            LogFn log) {
  return Guarded(root, log, false, 0, true);
}

// Everything in one ReXGlue start, on the main thread: window, Vulkan graphics, controller, audio
// tone, then guest memory and fibers, then shutdown.
extern "C" __attribute__((visibility("default"))) int nfsmw_rexhost_all(const char *root, LogFn log,
                                                                         int seconds) {
  return Guarded(root, log, true, seconds, true);
}

// --- Play the game ------------------------------------------------------------------------------

namespace {

// The game's launcher image. Built in (the private macOS build compiles the launcher code into
// this library), or else from libnfsmw_default.dylib next to this library (Option A: the game
// code compiled on Linux and added to the public app; it exports nfsmw_game_image()).
const rex::ppc::PPCImage *GameImage(bool quiet) {
#ifdef NFSMW_HAVE_GAME
  (void)quiet;
  return &kPPCImageConfig;
#else
  static const rex::ppc::PPCImage *image = nullptr;
  if (image) return image;
  Dl_info self{};
  if (!dladdr(reinterpret_cast<const void *>(&GameImage), &self) || !self.dli_fname) return nullptr;
  const std::filesystem::path library =
      std::filesystem::path(self.dli_fname).parent_path() / "libnfsmw_default.dylib";
  std::error_code error;
  if (!std::filesystem::exists(library, error)) {
    if (!quiet) Say("  Play: no game code in this app (" + library.filename().string() + " missing)");
    return nullptr;
  }
  void *handle = dlopen(library.c_str(), RTLD_NOW | RTLD_GLOBAL);
  if (!handle) {
    const char *why = dlerror();
    if (!quiet) Say(std::string("  Play: cannot load the game code: ") + (why ? why : "unknown"));
    return nullptr;
  }
  using ImageFn = const rex::ppc::PPCImage *(*)();
  auto get = reinterpret_cast<ImageFn>(dlsym(handle, "nfsmw_game_image"));
  if (!get) {
    if (!quiet) Say("  Play: the game code library has no nfsmw_game_image()");
    return nullptr;
  }
  image = get();
  if (!quiet) Say("  Play: game code loaded from " + library.filename().string());
  return image;
#endif
}

// Hang report (shell 0.1.16): shell 0.1.15 stopped drawing at the end of the opening cutscene
// (frames stuck, the last sound buffer looping), with no crash and nothing in the log. When no
// frame comes for a while, log the call stack of every other thread: which game function each
// one is in and what it waits for. Each thread is suspended only to copy its frame chain into
// fixed buffers (no allocation or locks while any thread is suspended); names are looked up and
// logged after all threads run again. A frame pointer is followed only inside its thread's stack.
void LogAllThreadStacks() {
  struct Snapshot {
    char name[64];
    unsigned count;
    uint64_t addresses[40];
  };
  static Snapshot snapshots[128];
  unsigned taken = 0;
  thread_act_array_t threads = nullptr;
  mach_msg_type_number_t thread_count = 0;
  if (task_threads(mach_task_self(), &threads, &thread_count) != KERN_SUCCESS) {
    Say("  Play: hang report: task_threads failed");
    return;
  }
  const thread_t self = mach_thread_self();
  for (mach_msg_type_number_t i = 0; i < thread_count && taken < 128; ++i) {
    if (threads[i] == self) continue;
    Snapshot &snap = snapshots[taken];
    snap.name[0] = '\0';
    snap.count = 0;
    uint64_t stack_low = 0;
    uint64_t stack_high = 0;
    if (pthread_t thread = pthread_from_mach_thread_np(threads[i])) {
      pthread_getname_np(thread, snap.name, sizeof snap.name);
      stack_high = reinterpret_cast<uint64_t>(pthread_get_stackaddr_np(thread));
      stack_low = stack_high - pthread_get_stacksize_np(thread);
    }
    if (thread_suspend(threads[i]) != KERN_SUCCESS) continue;
    arm_thread_state64_t state;
    mach_msg_type_number_t state_count = ARM_THREAD_STATE64_COUNT;
    if (thread_get_state(threads[i], ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&state),
                         &state_count) == KERN_SUCCESS) {
      snap.addresses[snap.count++] = arm_thread_state64_get_pc(state);
      snap.addresses[snap.count++] = arm_thread_state64_get_lr(state);
      uint64_t frame = arm_thread_state64_get_fp(state);
      while (snap.count < 40 && frame != 0 && (frame & 15) == 0 && frame >= stack_low &&
             frame + 16 <= stack_high) {
        const uint64_t *record = reinterpret_cast<const uint64_t *>(frame);
        const uint64_t next = record[0];
        const uint64_t ret = record[1];
        if (ret == 0) break;
        snap.addresses[snap.count++] = ret;
        if (next <= frame) break;
        frame = next;
      }
    }
    thread_resume(threads[i]);
    ++taken;
  }
  for (mach_msg_type_number_t i = 0; i < thread_count; ++i) {
    mach_port_deallocate(mach_task_self(), threads[i]);
  }
  vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads),
                thread_count * sizeof(thread_t));
  mach_port_deallocate(mach_task_self(), self);

  Say("  Play: hang report, " + std::to_string(taken) + " other threads:");
  for (unsigned t = 0; t < taken; ++t) {
    const Snapshot &snap = snapshots[t];
    Say("  thread " + std::to_string(t) + " '" + snap.name + "':");
    for (unsigned f = 0; f < snap.count; ++f) {
      Dl_info info{};
      char line[300];
      const uint64_t address = snap.addresses[f];
      if (dladdr(reinterpret_cast<const void *>(address), &info) && info.dli_sname) {
        const char *library = info.dli_fname ? std::strrchr(info.dli_fname, '/') : nullptr;
        std::snprintf(line, sizeof line, "    %s+%llu (%s)", info.dli_sname,
                      static_cast<unsigned long long>(
                          address - reinterpret_cast<uint64_t>(info.dli_saddr)),
                      library ? library + 1 : "?");
      } else {
        std::snprintf(line, sizeof line, "    0x%llx", static_cast<unsigned long long>(address));
      }
      Say(line);
    }
  }
}

// Loads the game's launcher from code_folder (default.xex, exported from the player's own disc
// image), then serves game: and d: from the disc image itself, so every data file, and the code
// module hawaii.xex.dll the launcher loads, comes straight from the ISO. Runs until the title
// exits; the window stays open while it runs.
bool PlayGame(Host &app, const std::filesystem::path &root, const std::filesystem::path &iso,
              const std::filesystem::path &code_folder, const rex::ppc::PPCImage &image) {
  rex::kernel::TitleRuntime title(image);
  auto &paths = title.GetTitlePaths();
  if (auto set = paths.entry.SetText(rex::SettingLayer::kTitle, "default.xex"); !set) {
    Say("  Play: entry: " + set.error().GetDescription());
    return false;
  }
  if (auto set = paths.game_root.SetText(rex::SettingLayer::kTitle, code_folder.string()); !set) {
    Say("  Play: game_root: " + set.error().GetDescription());
    return false;
  }
  Say("  Play: TitleRuntime::Load (launcher from " + code_folder.filename().string() + ")");
  if (auto loaded = title.Load(); !loaded) {
    Say("  Play: Load FAILED: " + loaded.error().GetDescription());
    return false;
  }
  // Swap the game partition from the code folder to the disc image.
  rex::filesystem::IFileSystem &files = title.GetFileSystem();
  const std::string partition = "\\Device\\Harddisk0\\Partition1";
  if (auto removed = files.Unmount(partition); !removed) {
    Say("  Play: unmount of the code folder failed: " + removed.error().GetDescription());
  }
  rex::filesystem::MountEntry disc;
  disc.path = partition;
  disc.type = rex::filesystem::ProviderType::kDiscImage;
  disc.source = iso;
  if (auto mounted = files.Mount(disc); !mounted) {
    Say("  Play: the disc image could not be mounted: " + mounted.error().GetDescription());
    title.Unload();
    return false;
  }
  // ReXGlue resolves a path with the FIRST mount (in mount order) whose path starts it. Load
  // mounted the game partition before \Device\Harddisk0 (a null mount with Partition0, Cache0,
  // Cache1); the disc image is now last, so \Device\Harddisk0 would answer for the game
  // partition's files (shell 0.1.9: "File \Device\Harddisk0\Partition1\HAWAII.XEX.DLL was not
  // found"). Mount every such broader mount again, so it comes after the disc image.
  auto covers = [](const std::string &outer, const std::string &inner) {
    if (outer.size() >= inner.size() || inner[outer.size()] != '\\') return false;
    for (size_t i = 0; i < outer.size(); ++i) {
      if (std::tolower(static_cast<unsigned char>(outer[i])) !=
          std::tolower(static_cast<unsigned char>(inner[i])))
        return false;
    }
    return true;
  };
  for (const rex::filesystem::MountEntry &entry : files.GetMounts()) {
    if (!covers(entry.path, partition)) continue;
    if (auto removed = files.Unmount(entry.path); !removed) {
      Say("  Play: could not move the mount " + entry.path + ": " + removed.error().GetDescription());
      continue;
    }
    if (auto again = files.Mount(entry); !again) {
      Say("  Play: could not mount " + entry.path + " again: " + again.error().GetDescription());
    } else {
      Say("  Play: moved the mount " + entry.path + " behind the disc image");
    }
  }
  // The game keeps a cache of disc data on the console's hard drive (cache:\DISC\..., and
  // cache:\PICS\...). ReXGlue mounts no cache: drive, so in shell 0.1.10 every cache access
  // failed (hundreds of "no mount covers 'cache:\DISC'") before the game crashed on a null
  // pointer. Give it a writable folder, as Xenia does (\CACHE, linked as cache:).
  const std::filesystem::path cache_drive = root / "cache_drive";
  std::error_code made;
  std::filesystem::create_directories(cache_drive, made);
  rex::filesystem::MountEntry cache;
  cache.path = "\\CACHE";
  cache.type = rex::filesystem::ProviderType::kHostDirectory;
  cache.source = cache_drive;
  cache.flags = rex::filesystem::MountFlags::kWritable;
  if (auto cache_mounted = files.Mount(cache); !cache_mounted) {
    Say("  Play: the cache: drive could not be mounted: " +
        cache_mounted.error().GetDescription());
  } else if (auto linked = files.Link("cache:", "\\CACHE"); !linked) {
    Say("  Play: cache: could not be linked: " + linked.error().GetDescription());
  } else {
    Say("  Play: cache: is the folder " + cache_drive.string());
  }
  std::string order;
  for (const rex::filesystem::MountEntry &entry : files.GetMounts()) {
    order += (order.empty() ? "" : ", ") + entry.path;
  }
  Say("  Play: mounts in order: " + order);
  Say("  Play: game: now reads the disc image " + iso.filename().string());
  std::atomic<int> exit_reason{-1};
  auto guard = title.OnTitleExit([&exit_reason](rex::kernel::TitleExitReason reason) {
    exit_reason.store(static_cast<int>(reason));
  });
  Say("  Play: Launch");
  if (auto launched = title.Launch(); !launched) {
    Say("  Play: Launch FAILED: " + launched.error().GetDescription());
    title.Unload();
    return false;
  }
  const auto start = std::chrono::steady_clock::now();
  auto next_report = start + std::chrono::seconds(10);
  rex::gpu::IGraphicsSystem &graphics = app.GetGraphics();
  unsigned long long last_frames = 0;
  auto last_frame_change = start;
  // Shell 0.1.39: on-screen fps counter, updated every 0.5 s.
  unsigned long long overlay_frames = 0;
  auto overlay_since = start;
  int hang_reports = 0;
  // Shell 0.1.28 diagnostics: the longest time without a new game frame in each 10-s window,
  // the app's memory (what iPadOS counts against it, and what is left), and a thread report when
  // the game stays slow (0.1.26 fell from 30 to 0 fps over 40 s before it froze).
  double longest_gap_ms = 0;
  // Patch 0022's counters (kernel waits and wake-ups, GPU export copies and waits), logged per
  // 10 s as differences. Looked up in the libraries that define them; absent counters are skipped.
  using CounterFn = void (*)(uint64_t *, int);
  auto find_counters = [](const char *library, const char *symbol) -> CounterFn {
    void *handle = dlopen(library, RTLD_NOW | RTLD_NOLOAD);
    return handle ? reinterpret_cast<CounterFn>(dlsym(handle, symbol)) : nullptr;
  };
  const CounterFn kernel_counters = find_counters("@rpath/librexkernel.dylib", "rex_diag_kernel_counters");
  const CounterFn gpu_counters =
      find_counters("@rpath/librexgpu-xenos-vulkan.dylib", "rex_diag_gpu_counters");
  if (!kernel_counters || !gpu_counters) {
    Say("  Play: diagnostics counters not found (kernel " + std::string(kernel_counters ? "yes" : "no") +
        ", GPU " + std::string(gpu_counters ? "yes" : "no") + ")");
  }
  uint64_t kernel_last[5] = {}, gpu_last[48] = {};
  if (kernel_counters) kernel_counters(kernel_last, 5);
  if (gpu_counters) gpu_counters(gpu_last, 48);
  // Shell 0.1.34/0.1.35 (patches 0029, 0030): the speed test. With NFSMW_SPEED_TEST=1, after 60 s
  // of play each 20 s leaves out a part of the GPU work, in turn: none, the pixels of draws, the
  // draw commands (everything around them kept), whole draws. 0.1.34 found the draws cost the
  // time (no draws: 1.2 s of 10 s waiting for the GPU and 30 fps, against 7.4 s and 6 fps).
  using SkipModeFn = void (*)(int);
  SkipModeFn set_skip_mode = nullptr;
  {
    const char *test = std::getenv("NFSMW_SPEED_TEST");
    if (test && test[0] == '1') {
      if (void *gpu_lib = dlopen("@rpath/librexgpu-xenos-vulkan.dylib", RTLD_NOW | RTLD_NOLOAD)) {
        set_skip_mode = reinterpret_cast<SkipModeFn>(dlsym(gpu_lib, "rex_diag_set_skip_mode"));
      }
      Say(std::string("  Play: speed test ") + (set_skip_mode ? "on" : "not available") +
          " (from 60 s: 20 s normal, then 20 s with the old waiting export copy, in turn)");
    }
  }
  int skip_mode_now = 0;
  // Shell 0.1.36: 0.1.35 split the draw cost (open world, ms of GPU per frame: normal ~115,
  // without pixels ~64, without draw commands but everything around them ~42, no draws ~35).
  // The speed test now compares patch 0031's upload batching on (mode 0) and off (mode 6).
  // Shell 0.1.37: batching is off; the speed test compares the export copy at a memory wait
  // after 2 ms (mode 0) and after 20 ms (mode 7, patch 0032).
  // Shell 0.1.38: the speed test compares the background export copy (mode 0, patch 0033) with
  // the old copy that waits for the GPU (mode 8).
  static const char *const kSkipModeNames[] = {"normal", "", "", "", "", "",
                                               "upload batching off", "export copy after 20 ms",
                                               "old waiting export copy"};
  int slow_windows = 0;
  int slow_reports = 0;
  auto next_slow_report = start;
  while (exit_reason.load() < 0) {
    if (!app.RunFrame()) break;
    // A hang report when no new game frame comes for 5 s, at most twice per run (the second, 5 s
    // later, shows whether the threads moved). 5 s so the player need not wait (shell 0.1.17).
    const unsigned long long frames = graphics.GetFrameStats().frame_count;
    const auto now = std::chrono::steady_clock::now();
    if (g_overlay && now - overlay_since >= std::chrono::milliseconds(500)) {
      const double seconds = std::chrono::duration<double>(now - overlay_since).count();
      char fps_text[32];
      std::snprintf(fps_text, sizeof fps_text, "%.0f fps",
                    (frames >= overlay_frames ? frames - overlay_frames : 0) / seconds);
      g_overlay(fps_text);
      overlay_frames = frames;
      overlay_since = now;
    }
    if (frames != last_frames) {
      if (last_frames > 0) {
        longest_gap_ms = std::max(
            longest_gap_ms, std::chrono::duration<double, std::milli>(now - last_frame_change).count());
      }
      last_frames = frames;
      last_frame_change = now;
    } else if (frames > 0 && hang_reports < 2 && now - last_frame_change > std::chrono::seconds(5)) {
      ++hang_reports;
      Say("  Play: no new game frame for 5 s (frame " + std::to_string(frames) + ")");
      LogAllThreadStacks();
      last_frame_change = now;
    }
    if (now >= next_report) {
      next_report += std::chrono::seconds(10);
      const auto stats = graphics.GetFrameStats();
      task_vm_info_data_t vm{};
      mach_msg_type_number_t vm_count = TASK_VM_INFO_COUNT;
      const bool vm_ok = task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vm),
                                   &vm_count) == KERN_SUCCESS;
      const double used_mb = vm_ok ? vm.phys_footprint / 1048576.0 : -1;
      const double left_mb = os_proc_available_memory() / 1048576.0;
      char text[400];  // the counters line is about 250 characters
      std::snprintf(text, sizeof text,
                    "  Play: %.0f s, game frames %llu, %.1f fps, longest frame gap %.0f ms, "
                    "memory %.0f MB used, %.0f MB available",
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(),
                    static_cast<unsigned long long>(stats.frame_count), stats.fps, longest_gap_ms,
                    used_mb, left_mb);
      Say(text);
      longest_gap_ms = 0;
      if (kernel_counters && gpu_counters) {
        uint64_t k[5] = {}, g[48] = {};
        kernel_counters(k, 5);
        gpu_counters(g, 48);
        std::snprintf(text, sizeof text,
                      "  Play: last 10 s: waits %llu (timeouts %llu, %.1f s waiting), events set %llu, "
                      "semaphores released %llu; GPU export copies %llu (%llu KB, %.0f ms), "
                      "memory waits %llu (%.0f ms), hang breaker %llu",
                      static_cast<unsigned long long>(k[0] - kernel_last[0]),
                      static_cast<unsigned long long>(k[1] - kernel_last[1]), (k[2] - kernel_last[2]) / 1e6,
                      static_cast<unsigned long long>(k[3] - kernel_last[3]),
                      static_cast<unsigned long long>(k[4] - kernel_last[4]),
                      static_cast<unsigned long long>(g[0] - gpu_last[0]),
                      static_cast<unsigned long long>((g[1] - gpu_last[1]) / 1024), (g[2] - gpu_last[2]) / 1e3,
                      static_cast<unsigned long long>(g[3] - gpu_last[3]), (g[4] - gpu_last[4]) / 1e3,
                      static_cast<unsigned long long>(g[5] - gpu_last[5]));
        Say(text);
        // Shell 0.1.30 (patch 0025): what the GPU spent the 10 s on.
        std::snprintf(text, sizeof text,
                      "  Play: last 10 s GPU: pipelines created %llu (%.0f ms), frames with "
                      "placeholders %llu, resolves %llu, render target updates %llu, full GPU waits %llu",
                      static_cast<unsigned long long>(g[6] - gpu_last[6]), (g[7] - gpu_last[7]) / 1e3,
                      static_cast<unsigned long long>(g[8] - gpu_last[8]),
                      static_cast<unsigned long long>(g[9] - gpu_last[9]),
                      static_cast<unsigned long long>(g[10] - gpu_last[10]),
                      static_cast<unsigned long long>(g[11] - gpu_last[11]));
        Say(text);
        // Shell 0.1.31 (patch 0026): where a frame's time goes (preparing and sending GPU work vs
        // waiting for the GPU) and which export copies a memory wait needed.
        const auto d = [&](int i) { return static_cast<unsigned long long>(g[i] - gpu_last[i]); };
        std::snprintf(text, sizeof text,
                      "  Play: last 10 s timers: draws %llu, render passes %llu, real render target "
                      "transfers %llu, preparing GPU work %.0f ms, sending %.0f ms (%llu submissions), "
                      "waiting for GPU %.0f ms; export copies at once %llu, started after 2 ms %llu, "
                      "ended the wait %llu; drawing: %s; render pass area %llu%% of full",
                      d(12), d(13), d(14), d(15) / 1e3, d(16) / 1e3, d(17), d(18) / 1e3, d(19), d(20),
                      d(21), g[22] ? "interlock" : "render targets",
                      d(23) ? d(24) * 100 / d(23) : 100ULL);
        Say(text);
        if (set_skip_mode) {
          Say(std::string("  Play: speed test, last 10 s: ") + kSkipModeNames[skip_mode_now] +
              ", waiting for GPU " + std::to_string(static_cast<long long>(d(18) / 1000)) +
              " ms, " + std::to_string(static_cast<int>(stats.fps)) + " fps, barriers " +
              std::to_string(d(25)) + ", buffer copies " + std::to_string(d(26)) +
              ", dispatches " + std::to_string(d(27)));
          const auto played = std::chrono::duration_cast<std::chrono::seconds>(now - start).count();
          skip_mode_now = played < 60 ? 0 : (((played - 60) / 20) % 2 ? 8 : 0);
          set_skip_mode(skip_mode_now);
        }
        // Shell 0.1.36 (patch 0031): uploads and what they cost in render passes. Pages are
        // 16 KB on iOS.
        std::snprintf(text, sizeof text,
                      "  Play: last 10 s uploads: %llu (%llu MB, %llu MB of it batched ahead), "
                      "render passes %llu, barriers %llu, dispatches %llu",
                      d(28), d(29) * 16 / 1024, d(30) * 16 / 1024, d(13), d(25), d(27));
        Say(text);
        // Shell 0.1.37 (patch 0032): export bytes the old copy-back would have written over the
        // game's newer data (the GPU's copy was older and the exports did not change them).
        Say("  Play: last 10 s export copy-back: " + std::to_string(d(31)) +
            " bytes kept that the old copy would have overwritten with older GPU data");
        // Shell 0.1.39 (patch 0034): how long the GPU really worked (timestamps around each
        // submission) and how much texture data it had to convert.
        std::snprintf(text, sizeof text,
                      "  Play: last 10 s GPU work: %.0f ms (%llu submissions timed), texture loads "
                      "%llu (%llu MB)",
                      d(32) / 1e3, d(33), d(34), d(35) / 1024);
        Say(text);
        // Shell 0.1.40 (patch 0035): why textures are loaded again.
        std::snprintf(text, sizeof text,
                      "  Play: last 10 s textures: created %llu, thrown out by the memory limit %llu, "
                      "changed by the CPU %llu, by the GPU %llu; texture cache %llu MB",
                      d(36), d(37), d(38), d(39), static_cast<unsigned long long>(g[40]));
        Say(text);
        std::memcpy(kernel_last, k, sizeof k);
        std::memcpy(gpu_last, g, sizeof g);
      }
      // Slow for 20 s in a row (after the first 30 s, which include loading): a thread report,
      // at most 3 per run and one per minute.
      const bool slow = stats.fps < 15 && now - start > std::chrono::seconds(30);
      slow_windows = slow ? slow_windows + 1 : 0;
      if (slow_windows >= 2 && slow_reports < 3 && now >= next_slow_report) {
        ++slow_reports;
        next_slow_report = now + std::chrono::seconds(60);
        Say("  Play: slow for 20 s (" + std::to_string(static_cast<int>(stats.fps)) + " fps): slow report");
        LogAllThreadStacks();
      }
    }
  }
  Say("  Play: the game ended (exit reason " + std::to_string(exit_reason.load()) + ")");
  title.Unload();
  return true;
}

// Shell 0.1.32 tried "fsi" (fragment shader interlock) by default: a broken picture and no
// faster (4-6 fps). Shell 0.1.33 uses "fbo" (host render targets) again unless
// NFSMW_RENDER_PATH=fsi.
const char *RenderPath() {
  const char *wanted = std::getenv("NFSMW_RENDER_PATH");
  return wanted && std::string(wanted) == "fsi" ? "fsi" : "fbo";
}

int PlayEntry(const char *root_text, LogFn log, const char *iso_text, const char *code_text) {
  g_log = log;
  const rex::ppc::PPCImage *image = GameImage(false);
  if (!image) {
    Say("  Play: this app has no game code (the public app never does; only your own build)");
    return 0;
  }
  static std::atomic<bool> ran{false};
  if (ran.exchange(true)) {
    Say("  ReXGlue already ran once in this launch; close and reopen the app");
    return 0;
  }
  try {
    const std::filesystem::path root = root_text ? root_text : ".";
    std::error_code error;
    std::filesystem::create_directories(root, error);
    TellSDLMainIsReady();
    // cache_root turns on ReXGlue's shader storage (gpu.xenos.store_shaders, on by default):
    // every shader and pipeline converted for Metal is saved there and built again at the next
    // start, so each one stutters only the first time it is ever seen.
    const std::filesystem::path cache = root / "cache";
    // Export copy-back timing (patch 0022). Shell 0.1.28 used "batch" (copy after each group of
    // export draws): 228-246 copies per 10 s while driving, 7.4-8.3 s of every 10 s spent
    // waiting for them, 1-7 fps. Shell 0.1.29 goes back to 0.1.26's once per frame (at the GPU
    // wait and the swap), now merging only the bytes the GPU changed (patch 0024).
    setenv("NFSMW_EXPORT_FLUSH", "frame", 1);
    std::filesystem::create_directories(cache, error);
    {
      const char *trim = std::getenv("NFSMW_RENDER_AREA_TRIM");
      Say(std::string("  Play: drawing requested: ") +
          (std::string(RenderPath()) == "fsi" ? "fragment shader interlock"
                                              : "host render targets") +
          ", render pass trimming " + (trim && trim[0] == '0' ? "off" : "on"));
    }
    // Settings named before their module registers them wait for it (SettingsRegistry::Register).
    const std::vector<std::string> args = {"--app.root=" + root.string(),
                                           "--app.cache_root=" + cache.string(),
                                           "--gpu.driver=vulkan",
                                           // Async shader compilation stays on (default): the hang
                                           // it was suspected in was the resolve flag (0.1.19), and
                                           // compiling at once froze the game for each new shader.
                                           // The hang at the cutscene -> driving switch is a GPU
                                           // WAIT_REG_MEM on guest 0x149570F4 == 0xFFFFFFFF that a
                                           // memory export writes (0.1.22's packet log). Shell
                                           // 0.1.23 read every export back at once and the game
                                           // ran to driving, but at 2-7 fps: each readback waits
                                           // for the GPU, many times a frame. Shell 0.1.24 keeps
                                           // the default (fast, a frame late) export readback and
                                           // no resolve readback; patches 0016/0018/0019 copy only
                                           // the word a WAIT_REG_MEM waits on, when it waits.
                                           // Normal logging again (info, warnings flushed): the
                                           // detailed logging of 0.1.13-0.1.20 wrote hundreds of
                                           // lines a second, each flushed, and made the game
                                           // stutter. Crash and hang reports stay.
                                           // Shell 0.1.26: no readback after each export draw (the
                                           // fast path's late, stale copy also overwrote GPU
                                           // results). Patch 0021 copies all exports since the last
                                           // copy in one batch when a WAIT_REG_MEM waits on memory
                                           // and once a frame at the swap.
                                           "--gpu.xenos.readback_memexport=false",
                                           // Shell 0.1.30: frames drawn while a new shader still
                                           // compiles are shown (some objects missing for a
                                           // moment) instead of held back: 0.1.29 froze the
                                           // picture for 1-34 s while the game kept running.
                                           "--gpu.vulkan.async_skip_incomplete_frames=false",
                                           // Shell 0.1.32/0.1.33: the render target path (see
                                           // RenderPath). 0.1.33 keeps host render targets and
                                           // trims each render pass to the rows its draws use
                                           // (patch 0028; NFSMW_RENDER_AREA_TRIM=0 turns it off).
                                           std::string("--gpu.vulkan.render_target_path=") +
                                               RenderPath(),
                                           };
    // Shell 0.1.40: a bigger texture cache (default soft 384 MB, hard 768 MB). 0.1.39 loaded
    // ~120 MB of textures a frame while driving; if the cache throws textures out at its limit,
    // they come back every frame. NFSMW_TEXTURE_CACHE_BIG=0 (Play (safe)) keeps the defaults.
    std::vector<std::string> args_all = args;
    if (const char *big = std::getenv("NFSMW_TEXTURE_CACHE_BIG"); !big || big[0] != '0') {
      args_all.push_back("--gpu.xenos.texture_cache_memory_limit_soft=1024");
      args_all.push_back("--gpu.xenos.texture_cache_memory_limit_hard=1536");
    }
    int ok = 0;
    {
      Host app(true);
      Say("  Play: Init (shader cache: " + cache.string() + ")");
      const rex::Result<void> init = app.Init(rex::CLIArgList::Parse(args_all));
      if (!init) {
        Say("  Play: Init FAILED: " + init.error().GetDescription());
      } else if (!rex::app::IsShutdownRequested()) {
        ok = PlayGame(app, root, iso_text ? iso_text : "", code_text ? code_text : "", *image) ? 1 : 0;
      }
      Say("  Play: Shutdown returned " + std::to_string(app.Shutdown()));
    }
    ShowRexLog(root / "logs", 300);
    return ok;
  } catch (const std::exception &failure) {
    Say(std::string("  Play: C++ exception: ") + failure.what());
  } catch (...) {
    Say("  Play: unknown C++ exception");
  }
  return 0;
}

}  // namespace

extern "C" __attribute__((visibility("default"))) int nfsmw_rexhost_has_game(void) {
#ifdef NFSMW_HAVE_GAME
  return 1;
#else
  // Only whether the game code library is there; it is loaded when Play starts.
  Dl_info self{};
  if (!dladdr(reinterpret_cast<const void *>(&nfsmw_rexhost_has_game), &self) || !self.dli_fname)
    return 0;
  std::error_code error;
  return std::filesystem::exists(
             std::filesystem::path(self.dli_fname).parent_path() / "libnfsmw_default.dylib", error)
             ? 1
             : 0;
#endif
}

extern "C" __attribute__((visibility("default"))) void nfsmw_rexhost_set_overlay(OverlayFn fn) {
  g_overlay = fn;  // shell 0.1.39
}

extern "C" __attribute__((visibility("default"))) int nfsmw_rexhost_play(const char *root, LogFn log,
                                                                          const char *iso,
                                                                          const char *code_folder) {
  return PlayEntry(root, log, iso, code_folder);
}
